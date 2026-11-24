// 假服务端测试：服务端实现现在在 fake_server/fake_server.hpp，
// 这个文件只保留直接状态机测试和 NewSch1122 端到端测试。
#include "fake_server/fake_server.hpp"

#include "net/public_client.hpp"
#include "paintboard/board.hpp"
#include "paintboard/config.hpp"
#include "paintboard/engine.hpp"
#include "paintboard/types.hpp"
#include "protocol/wire.hpp"

#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace paintboard;
using namespace paintboard::dev;

int failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    std::cerr << "FAIL: " << what << "\n";
    ++failures;
  }
}

void test_state_machine() {
  FakeServerConfig config;
  config.width = 16;
  config.height = 16;
  config.radius = 2;
  config.cooldown_base = 2000;
  config.cooldown_per_px = 100;
  FakeServer server(config);

  std::string error;
  TickEvent event;

  Token token{};
  token[0] = 0x11;
  token[15] = 0x5A;
  std::vector<Bind> binds{Bind{0, token}};
  std::vector<Paint> no_paints;
  auto batch = protocol::encode_batch(binds, no_paints);
  check(server.process_batch(batch, event, error),
        "direct bind BATCH accepted");
  check(event.results.size() == 1 &&
            event.results[0].status == PaintStatus::Ok,
        "direct bind returns OK");

  const std::uint32_t color = 0xFF112233u;
  std::vector<Paint> paints{Paint{0, 5, color}};
  batch = protocol::encode_batch(std::vector<Bind>{}, paints);
  check(server.process_batch(batch, event, error),
        "direct paint BATCH accepted");
  check(event.results.size() == 1 &&
            event.results[0].status == PaintStatus::Ok,
        "first paint is OK");
  check(event.brushes.size() == 1 && event.brushes[0].idx == 5,
        "first paint carries brush update");
  check(event.sonar.center.size() == 1 && event.sonar.center[0] == 5,
        "first paint carries sonar");
  check(event.sonar.color.size() == 13 && event.sonar.color[6] == color,
        "sonar center color matches canvas");
  check(server.canvas()[5] == color, "server canvas updated");

  std::vector<Paint> cooling_paint{Paint{0, 6, color}};
  batch = protocol::encode_batch(std::vector<Bind>{}, cooling_paint);
  check(server.process_batch(batch, event, error),
        "cooling BATCH accepted");
  check(event.results.size() == 1 &&
            event.results[0].status == PaintStatus::Cooling,
        "same uid immediate paint is COOLING");
  check(event.results[0].value > 0, "COOLING carries remaining microseconds");
  check(server.canvas()[6] == 0, "COOLING does not change canvas");

  const auto tick_payload = server.encode_tick(event);
  TickEvent parsed;
  protocol::parse_tick(tick_payload, parsed);
  check(parsed.results.size() == 1 &&
            parsed.results[0].status == PaintStatus::Cooling,
        "server TICK encodes/decodes with client parser");

  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  batch = protocol::encode_batch(std::vector<Bind>{}, cooling_paint);
  check(server.process_batch(batch, event, error),
        "retry after cooldown accepted");
  check(event.results.size() == 1 &&
            event.results[0].status == PaintStatus::Ok,
        "retry after cooldown is OK");
  check(server.canvas()[6] == color, "retry updates canvas");

  Token zero{};
  std::vector<Bind> unbind{Bind{0, zero}};
  batch = protocol::encode_batch(unbind, std::vector<Paint>{});
  check(server.process_batch(batch, event, error),
        "unbind BATCH accepted");
  check(event.results.size() == 1 &&
            event.results[0].status == PaintStatus::Ok,
        "unbind returns OK");

  std::vector<Paint> unbound_paint{Paint{0, 7, color}};
  batch = protocol::encode_batch(std::vector<Bind>{}, unbound_paint);
  check(server.process_batch(batch, event, error),
        "unbound paint BATCH accepted");
  check(event.results.size() == 1 &&
            event.results[0].status == PaintStatus::SlotInvalid,
        "paint on unbound slot is rejected");
  check(server.canvas()[7] == 0, "unbound paint does not change canvas");

  // 严格线格式：保留位非 0 必须拒绝，不能静默接受。
  std::vector<Paint> bad_paint{Paint{0, 8, 0xFF445566u}};
  auto bad_batch = protocol::encode_batch(std::vector<Bind>{}, bad_paint);
  bad_batch[2] = 1;
  std::string bad_error;
  TickEvent bad_event;
  check(!server.process_batch(bad_batch, bad_event, bad_error),
        "malformed BATCH reserved field is rejected");
  check(!bad_error.empty(), "malformed BATCH reports an error");
}

void wait_until(const std::function<bool()>& predicate, int timeout_ms) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate())
      return;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

void test_public_stream(const std::string& cert, const std::string& key) {
  FakeServerConfig server_config;
  server_config.width = 64;
  server_config.height = 64;
  server_config.radius = 2;
  server_config.cooldown_base = 2000;
  server_config.cooldown_per_px = 100;
  server_config.max_slots = 16;
  server_config.cert = cert;
  server_config.key = key;

  FakeServer server(server_config);
  std::string error;
  if (!server.start(error)) {
    std::cerr << "public server start failed: " << error << "\n";
    ++failures;
    return;
  }

  // 先让快照非空，再连公共流，验证 SNAPSHOT 的颜色列。
  Token token{};
  token[0] = 0x31;
  token[15] = 0x5A;
  TickEvent event;
  auto batch = protocol::encode_batch(
      std::vector<Bind>{Bind{0, token}},
      std::vector<Paint>{Paint{0, 5, 0xFF112233u}});
  check(server.process_batch(batch, event, error),
        "public fixture bind+paint accepted");
  check(server.canvas()[5] == 0xFF112233u, "public fixture canvas set");

  Config config;
  config.host = "127.0.0.1";
  config.port = std::to_string(server.port());
  config.proxy.clear();

  Board board;
  RuntimeStatus status;
  Logger log;
  PublicClient public_client(config, board, status, log);
  std::thread public_thread([&] { public_client.run(); });

  wait_until([&] { return board.view().has_public_canvas; }, 5000);
  check(board.view().has_public_canvas,
        "public client applied SNAPSHOT");
  check(board.view().rules.width == 64 && board.view().rules.height == 64,
        "public SNAPSHOT/RULES dimensions");
  check(board.canvas_snapshot()[5] == 0xFF112233u,
        "public SNAPSHOT carries existing pixel");
  check(board.since() == 1, "public SNAPSHOT version matches server");

  // 公共连接保持打开时继续画：应收到 PUBLIC 增量。
  Token token2{};
  token2[0] = 0x32;
  token2[15] = 0x5A;
  batch = protocol::encode_batch(
      std::vector<Bind>{Bind{0, token2}},
      std::vector<Paint>{Paint{0, 6, 0xFF445566u}});
  check(server.process_batch(batch, event, error),
        "public fixture live paint accepted");
  wait_until([&] { return board.canvas_snapshot()[6] == 0xFF445566u; }, 5000);
  check(board.canvas_snapshot()[6] == 0xFF445566u,
        "public PUBLIC carries live pixel");
  check(board.since() == 2, "public PUBLIC advances version");

  const Tick since_before = board.since();
  public_client.request_stop();
  public_thread.join();

  // 断开期间画一个远下标和一个近下标，重连时带 since；服务端应补
  // PUBLIC 而不是 SNAPSHOT，并覆盖排序 + 差值 >=255 走 dbig 的路径。
  Token token3{};
  token3[0] = 0x33;
  token3[15] = 0x5A;
  batch = protocol::encode_batch(
      std::vector<Bind>{Bind{0, token3}},
      std::vector<Paint>{Paint{0, 4000, 0xFF778899u}});
  check(server.process_batch(batch, event, error),
        "public fixture offline far paint accepted");

  Token token4{};
  token4[0] = 0x34;
  token4[15] = 0x5A;
  batch = protocol::encode_batch(
      std::vector<Bind>{Bind{0, token4}},
      std::vector<Paint>{Paint{0, 7, 0xFF99AABBu}});
  check(server.process_batch(batch, event, error),
        "public fixture offline near paint accepted");

  PublicClient public_client2(config, board, status, log);
  std::thread public_thread2([&] { public_client2.run(); });
  wait_until([&] { return board.canvas_snapshot()[4000] == 0xFF778899u; }, 5000);
  check(board.canvas_snapshot()[4000] == 0xFF778899u,
        "public reconnect catches up far pixel");
  check(board.canvas_snapshot()[7] == 0xFF99AABBu,
        "public reconnect catches up near pixel");
  check(board.since() == since_before + 2,
        "public catch-up advances version by segment ticks");

  // 补发后再来一笔，验证同一条重连上的实时推送仍然工作。
  Token token5{};
  token5[0] = 0x35;
  token5[15] = 0x5A;
  batch = protocol::encode_batch(
      std::vector<Bind>{Bind{0, token5}},
      std::vector<Paint>{Paint{0, 8, 0xFFAABBCCu}});
  check(server.process_batch(batch, event, error),
        "public fixture post-catchup paint accepted");
  wait_until([&] { return board.canvas_snapshot()[8] == 0xFFAABBCCu; }, 5000);
  check(board.canvas_snapshot()[8] == 0xFFAABBCCu,
        "public continues live after catch-up");

  public_client2.request_stop();
  public_thread2.join();
  server.stop();
}

void test_end_to_end(const std::string& cert, const std::string& key) {
  constexpr std::uint32_t W = 16;
  constexpr std::uint32_t H = 16;
  constexpr std::uint32_t kTokens = 4;

  FakeServerConfig server_config;
  server_config.width = W;
  server_config.height = H;
  server_config.radius = 2;
  server_config.cooldown_base = 2000;
  server_config.cooldown_per_px = 100;
  server_config.max_slots = 16;
  server_config.cert = cert;
  server_config.key = key;

  FakeServer server(server_config);
  std::string error;
  if (!server.start(error)) {
    std::cerr << "server start failed: " << error << "\n";
    ++failures;
    return;
  }

  Config config;
  config.host = "127.0.0.1";
  config.port = std::to_string(server.port());
  config.proxy.clear();
  config.scheduler = SchedulerKind::NewSch1122;
  config.paint_ms = 2;
  config.repair_ms = 2;
  config.sonar_ms = 2;
  config.exec_ms = 2;
  config.round_cap = 256;
  config.queue_cap = 2048;
  config.observe = false;

  std::vector<std::uint32_t> expected(static_cast<std::size_t>(W) * H, 0);
  for (std::uint32_t y = 0; y < H; ++y) {
    for (std::uint32_t x = 0; x < W; ++x) {
      const std::uint32_t color = 0xFF000000u | (y << 8) | x;
      expected[static_cast<std::size_t>(y) * W + x] = color;
      config.draws.push_back(Draw{x, y, color});
    }
  }

  for (std::uint32_t i = 0; i < kTokens; ++i) {
    Token token{};
    token[0] = static_cast<std::uint8_t>(i + 1);
    token[15] = 0x5A;
    config.tokens.push_back(TokenEntry{Group::Paint, token, false});
  }

  // 同时跑一条公共连接和一条工作连接，验证服务端不是“一次只能接一个”。
  Board public_board;
  RuntimeStatus public_status;
  Logger public_log;
  PublicClient public_client(config, public_board, public_status, public_log);
  std::thread public_thread([&] { public_client.run(); });
  wait_until([&] { return public_board.view().has_public_canvas; }, 5000);
  check(public_board.view().has_public_canvas,
        "end-to-end public client got SNAPSHOT");

  Engine engine(config);
  std::atomic<bool> finished{false};
  int rc = -1;
  std::thread engine_thread([&] {
    rc = engine.run();
    finished.store(true);
  });

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (!finished.load() && !server.has_error() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (!finished.load())
    engine.request_stop();
  engine_thread.join();
  wait_until([&] { return public_board.canvas_snapshot() == expected; }, 8000);
  const bool public_matches = public_board.canvas_snapshot() == expected;
  public_client.request_stop();
  public_thread.join();
  server.stop();

  const auto canvas = server.canvas();
  check(finished.load(), "engine finished without forced stop");
  check(rc == 0, "engine returned 0");
  check(server.error().empty(), "server reported no protocol/TLS error");
  check(server.bind_ok() == kTokens, "all tokens bind OK");
  check(server.invalid_paints() == 0, "no paint on unbound slots");
  check(server.batches() > 0 && server.ticks() > 0,
        "server processed BATCH and emitted TICK");
  check(server.ok_paints() == static_cast<std::uint64_t>(W) * H,
        "exactly one OK paint per target pixel");
  check(canvas == expected, "final server canvas equals target image");
  check(public_matches, "concurrent public stream equals target image");

  std::cout << "fake_server_test: bound=" << server.bind_ok()
            << " ok=" << server.ok_paints()
            << " cooling=" << server.cooling()
            << " invalid=" << server.invalid_paints()
            << " batches=" << server.batches()
            << " ticks=" << server.ticks() << "\n";
}

} // namespace

int main(int argc, char** argv) {
  ::signal(SIGPIPE, SIG_IGN);

  const std::string cert = argc > 1 ? argv[1] : "fake_server_cert.pem";
  const std::string key = argc > 2 ? argv[2] : "fake_server_key.pem";

  setenv("SSL_CERT_FILE", cert.c_str(), 1);
  // 代理变量保留：代理规则应让 127.0.0.0/8 走 DIRECT,no-resolve。
  unsetenv("IKAPB_HOST_IP");
  unsetenv("IKAPB_DNS_FAMILY");

  test_state_machine();
  test_public_stream(cert, key);
  test_end_to_end(cert, key);

  if (failures == 0) {
    std::cout << "fake_server_test OK (state machine + NewSch1122 end-to-end)\n";
    return 0;
  }
  std::cerr << failures << " failure(s)\n";
  return 1;
}
