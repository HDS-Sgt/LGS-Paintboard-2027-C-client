// 假服务端测试：服务端实现现在在 fake_server/fake_server.hpp，
// 这个文件只保留直接状态机测试和 NewSch1122 端到端测试。
#include "fake_server/fake_server.hpp"

#include "net/public_client.hpp"
#include "net/transport.hpp"
#include "paintboard/board.hpp"
#include "paintboard/config.hpp"
#include "paintboard/engine.hpp"
#include "paintboard/types.hpp"
#include "protocol/wire.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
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

bool http_get(std::uint16_t port, const std::string& path,
              std::string& response) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return false;
  timeval timeout{2, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return false;
  }
  const std::string request = "GET " + path +
      " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  std::size_t sent = 0;
  while (sent < request.size()) {
    const ssize_t n =
        ::send(fd, request.data() + sent, request.size() - sent, 0);
    if (n <= 0) {
      ::close(fd);
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  char buf[4096];
  response.clear();
  while (true) {
    const ssize_t got = ::recv(fd, buf, sizeof(buf), 0);
    if (got > 0) {
      response.append(buf, static_cast<std::size_t>(got));
      continue;
    }
    break;
  }
  ::close(fd);
  return !response.empty();
}

std::uint32_t bmp_u32(const std::string& bmp, std::size_t off) {
  return static_cast<std::uint32_t>(
             static_cast<unsigned char>(bmp[off])) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(bmp[off + 1])) << 8) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(bmp[off + 2])) << 16) |
         (static_cast<std::uint32_t>(
              static_cast<unsigned char>(bmp[off + 3])) << 24);
}

void test_frame_endpoint(const std::string& cert, const std::string& key) {
  FakeServerConfig server_config;
  server_config.width = 4;
  server_config.height = 3;
  server_config.radius = 1;
  server_config.cooldown_base = 2000;
  server_config.cooldown_per_px = 100;
  server_config.max_slots = 4;
  server_config.cert = cert;
  server_config.key = key;
  server_config.frame_enabled = true;
  server_config.frame_port = 0;

  FakeServer server(server_config);
  std::string error;
  if (!server.start(error)) {
    std::cerr << "frame server start failed: " << error << "\n";
    ++failures;
    return;
  }
  check(server.frame_port() != 0, "frame listener picks an ephemeral port");

  Token token0{};
  token0[0] = 0x41;
  token0[15] = 0x5A;
  Token token1{};
  token1[0] = 0x42;
  token1[15] = 0x5A;
  TickEvent event;
  const auto batch = protocol::encode_batch(
      std::vector<Bind>{Bind{0, token0}, Bind{1, token1}},
      std::vector<Paint>{Paint{0, 0, 0xFF112233u},
                         Paint{1, 5, 0xFF445566u}});
  check(server.process_batch(batch, event, error),
        "frame fixture bind+paint accepted");
  check(server.canvas()[0] == 0xFF112233u &&
            server.canvas()[5] == 0xFF445566u,
        "frame fixture canvas set");

  std::string response;
  check(http_get(server.frame_port(), "/frame.bmp", response),
        "frame BMP request answered");
  const std::size_t head_end = response.find("\r\n\r\n");
  check(head_end != std::string::npos, "frame BMP has HTTP headers");
  if (head_end != std::string::npos) {
    const std::string head = response.substr(0, head_end);
    const std::string bmp = response.substr(head_end + 4);
    check(head.find("HTTP/1.1 200 OK") == 0, "frame BMP status is 200");
    check(head.find("Content-Type: image/bmp") != std::string::npos,
          "frame BMP content type");
    check(bmp.size() == 54 + 12 * 3, "frame BMP size matches 4x3 canvas");
    if (bmp.size() >= 54) {
      check(bmp[0] == 'B' && bmp[1] == 'M', "frame BMP magic");
      check(bmp_u32(bmp, 18) == 4 && bmp_u32(bmp, 22) == 3,
            "frame BMP dimensions");
      // 正高度 BMP 从下往上存：源 (0,0) 在最后一行的开头。
      check(static_cast<unsigned char>(bmp[54 + 2 * 12 + 0]) == 0x11 &&
                static_cast<unsigned char>(bmp[54 + 2 * 12 + 1]) == 0x22 &&
                static_cast<unsigned char>(bmp[54 + 2 * 12 + 2]) == 0x33,
            "frame BMP stores BGR bottom-up");
      check(static_cast<unsigned char>(bmp[54 + 1 * 12 + 3]) == 0x44 &&
                static_cast<unsigned char>(bmp[54 + 1 * 12 + 4]) == 0x55 &&
                static_cast<unsigned char>(bmp[54 + 1 * 12 + 5]) == 0x66,
            "frame BMP samples the requested pixel");
    }
  }

  response.clear();
  check(http_get(server.frame_port(), "/frame.bmp?scale=2", response),
        "scaled frame BMP request answered");
  const std::size_t scaled_end = response.find("\r\n\r\n");
  check(scaled_end != std::string::npos, "scaled frame BMP has headers");
  if (scaled_end != std::string::npos) {
    const std::string bmp = response.substr(scaled_end + 4);
    check(bmp.size() == 54 + 8 * 2, "scaled frame BMP size matches 2x2");
    if (bmp.size() >= 54)
      check(bmp_u32(bmp, 18) == 2 && bmp_u32(bmp, 22) == 2,
            "scaled frame BMP dimensions");
  }

  response.clear();
  check(http_get(server.frame_port(), "/frame.raw", response),
        "frame raw request answered");
  const std::size_t raw_end = response.find("\r\n\r\n");
  check(raw_end != std::string::npos, "frame raw has HTTP headers");
  std::uint64_t version = 0;
  if (raw_end != std::string::npos) {
    const std::string head = response.substr(0, raw_end);
    const std::string body = response.substr(raw_end + 4);
    check(head.find("HTTP/1.1 200 OK") == 0, "frame raw status is 200");
    check(head.find("Content-Type: application/octet-stream") !=
              std::string::npos,
          "frame raw content type");
    check(head.find("X-Board-Width: 4") != std::string::npos &&
              head.find("X-Board-Height: 3") != std::string::npos,
          "frame raw reports board dimensions");
    check(body.size() == 4 * 3 * 4, "frame raw is RGBA");
    if (body.size() == 48) {
      check(static_cast<unsigned char>(body[0]) == 0x11 &&
                static_cast<unsigned char>(body[1]) == 0x22 &&
                static_cast<unsigned char>(body[2]) == 0x33 &&
                static_cast<unsigned char>(body[3]) == 0xFF,
            "frame raw pixel (0,0) is RGBA");
      check(static_cast<unsigned char>(body[20]) == 0x44 &&
                static_cast<unsigned char>(body[21]) == 0x55 &&
                static_cast<unsigned char>(body[22]) == 0x66,
            "frame raw pixel (1,1) is RGBA");
    }
    const std::size_t vpos = head.find("X-Board-Version: ");
    if (vpos != std::string::npos)
      version = std::strtoull(head.c_str() + vpos + 17, nullptr, 10);
    check(version > 0, "frame raw reports canvas version");
  }

  response.clear();
  check(http_get(server.frame_port(),
                 "/frame.raw?v=" + std::to_string(version), response),
        "conditional frame raw answered");
  check(response.find("HTTP/1.1 304 Not Modified") == 0,
        "unchanged version returns 304");
  check(response.find("Content-Length: 0") != std::string::npos,
        "304 has empty body");

  response.clear();
  check(http_get(server.frame_port(), "/", response),
        "frame HTML request answered");
  check(response.find("text/html") != std::string::npos &&
            response.find("<canvas") != std::string::npos &&
            response.find("/frame.raw") != std::string::npos &&
            response.find("/frame.bmp") == std::string::npos,
        "frame HTML serves a canvas-only viewer");

  server.stop();
}

bool recv_exact(int fd, std::uint8_t* data, std::size_t size) {
  std::size_t got = 0;
  while (got < size) {
    const ssize_t n = ::recv(fd, data + got, size - got, 0);
    if (n <= 0)
      return false;
    got += static_cast<std::size_t>(n);
  }
  return true;
}

bool read_ws_frame(int fd, int& opcode, std::vector<std::uint8_t>& payload) {
  std::uint8_t head[2];
  if (!recv_exact(fd, head, 2))
    return false;
  opcode = head[0] & 0x0F;
  std::uint64_t len = head[1] & 0x7F;
  std::uint8_t ext[8];
  if (len == 126) {
    if (!recv_exact(fd, ext, 2))
      return false;
    len = (static_cast<std::uint64_t>(ext[0]) << 8) | ext[1];
  } else if (len == 127) {
    if (!recv_exact(fd, ext, 8))
      return false;
    len = 0;
    for (int i = 0; i < 8; ++i)
      len = (len << 8) | ext[i];
  }
  payload.resize(static_cast<std::size_t>(len));
  return len == 0 || recv_exact(fd, payload.data(), payload.size());
}

void test_frame_websocket(const std::string& cert, const std::string& key) {
  FakeServerConfig server_config;
  server_config.width = 4;
  server_config.height = 3;
  server_config.radius = 1;
  server_config.cooldown_base = 0;
  server_config.cooldown_per_px = 0;
  server_config.max_slots = 4;
  server_config.cert = cert;
  server_config.key = key;
  server_config.frame_enabled = true;
  server_config.frame_port = 0;

  FakeServer server(server_config);
  std::string error;
  if (!server.start(error)) {
    std::cerr << "ws frame server start failed: " << error << "\n";
    ++failures;
    return;
  }

  Token token0{};
  token0[0] = 0x51;
  token0[15] = 0x5A;
  TickEvent event;
  auto batch = protocol::encode_batch(
      std::vector<Bind>{Bind{0, token0}},
      std::vector<Paint>{Paint{0, 0, 0xFF112233u}});
  check(server.process_batch(batch, event, error),
        "ws frame fixture paint accepted");

  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  check(fd >= 0, "ws frame client socket");
  if (fd < 0) {
    server.stop();
    return;
  }
  timeval timeout{3, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(server.frame_port());
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  check(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
        "ws frame client connected");
  const std::string request =
      "GET /frame.ws HTTP/1.1\r\n"
      "Host: 127.0.0.1\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n\r\n";
  ::send(fd, request.data(), request.size(), 0);

  std::string head;
  while (head.find("\r\n\r\n") == std::string::npos &&
         head.size() < 4096) {
    char c = 0;
    if (::recv(fd, &c, 1, 0) != 1)
      break;
    head.push_back(c);
  }
  check(head.find("HTTP/1.1 101 Switching Protocols") == 0,
        "ws frame upgrade switches protocols");
  check(head.find("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") !=
            std::string::npos,
        "ws frame accept derived from RFC key");

  int opcode = 0;
  std::vector<std::uint8_t> payload;
  check(read_ws_frame(fd, opcode, payload), "ws frame receives initial frame");
  check(opcode == 2, "ws frame is binary");
  check(payload.size() == 16 + 4 * 3 * 4, "ws frame carries 16B header + RGBA");
  std::uint64_t version0 = 0;
  if (payload.size() >= 16) {
    auto u32 = [&](std::size_t off) {
      return static_cast<std::uint32_t>(payload[off]) |
             (static_cast<std::uint32_t>(payload[off + 1]) << 8) |
             (static_cast<std::uint32_t>(payload[off + 2]) << 16) |
             (static_cast<std::uint32_t>(payload[off + 3]) << 24);
    };
    check(u32(0) == 4 && u32(4) == 3, "ws frame header has board size");
    for (int i = 0; i < 8; ++i)
      version0 |= static_cast<std::uint64_t>(payload[8 + i]) << (8 * i);
    check(version0 > 0, "ws frame header has version");
    if (payload.size() >= 20)
      check(payload[16] == 0x11 && payload[17] == 0x22 &&
                payload[18] == 0x33 && payload[19] == 0xFF,
            "ws frame pixel (0,0) is RGBA");
  }

  // 再画一笔：服务端应在版本变化时立刻推送新帧，不需要客户端轮询。
  batch = protocol::encode_batch(
      std::vector<Bind>{},
      std::vector<Paint>{Paint{0, 0, 0xFFAABBCCu}});
  check(server.process_batch(batch, event, error),
        "ws frame second paint accepted");
  payload.clear();
  check(read_ws_frame(fd, opcode, payload),
        "ws frame receives pushed update");
  if (payload.size() >= 20) {
    std::uint64_t version1 = 0;
    for (int i = 0; i < 8; ++i)
      version1 |= static_cast<std::uint64_t>(payload[8 + i]) << (8 * i);
    check(version1 > version0, "pushed frame has newer version");
    check(payload[16] == 0xAA && payload[17] == 0xBB &&
              payload[18] == 0xCC && payload[19] == 0xFF,
          "pushed frame contains updated pixel");
  }

  // 客户端关闭：服务端应回 Close 并结束该连接。
  const std::uint8_t client_close[6] = {0x88, 0x80, 0, 0, 0, 0};
  ::send(fd, client_close, sizeof(client_close), 0);
  payload.clear();
  check(read_ws_frame(fd, opcode, payload) && opcode == 8,
        "server replies close to client close");
  ::close(fd);

  server.stop();
}

void test_close_code_transport(const std::string& cert, const std::string& key) {
  FakeServerConfig server_config;
  server_config.width = 8;
  server_config.height = 8;
  server_config.radius = 1;
  server_config.cooldown_base = 2000;
  server_config.cooldown_per_px = 100;
  server_config.max_slots = 4;
  server_config.cert = cert;
  server_config.key = key;

  FakeServer server(server_config);
  std::string error;
  if (!server.start(error)) {
    std::cerr << "close-code server start failed: " << error << "\n";
    ++failures;
    return;
  }

  TcpTransport transport("127.0.0.1", std::to_string(server.port()), "");
  transport.connect("wss://127.0.0.1:" + std::to_string(server.port()) +
                    "/ws?public=0");
  auto rules = transport.recv(std::chrono::milliseconds(2000));
  check(rules.has_value() && !rules->empty() && (*rules)[0] == 0x84,
        "transport receives RULES before close");

  // 发送非法 BATCH（长度不对）触发服务端 4000 关闭。
  const std::vector<std::uint8_t> bad{0x01};
  transport.send(bad);
  bool caught = false;
  std::uint16_t code = 0;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(3);
  try {
    while (std::chrono::steady_clock::now() < deadline) {
      auto payload = transport.recv(std::chrono::milliseconds(200));
      if (payload && !payload->empty())
        break;
    }
  } catch (const WebSocketClosed& closed) {
    caught = true;
    code = closed.code();
  }
  check(caught, "transport throws WebSocketClosed on close frame");
  check(code == 4000, "close code 4000 is surfaced to caller");
  server.stop();
}

void test_engine_stops_on_4005(const std::string& cert, const std::string& key) {
  FakeServerConfig server_config;
  server_config.width = 8;
  server_config.height = 8;
  server_config.radius = 1;
  server_config.cooldown_base = 2000;
  server_config.cooldown_per_px = 100;
  server_config.max_slots = 4;
  server_config.cert = cert;
  server_config.key = key;
  server_config.work_close_code = 4005;

  FakeServer server(server_config);
  std::string error;
  if (!server.start(error)) {
    std::cerr << "4005 server start failed: " << error << "\n";
    ++failures;
    return;
  }

  Config config;
  config.host = "127.0.0.1";
  config.port = std::to_string(server.port());
  config.proxy.clear();
  config.dry_run = true;
  Token token{};
  token[0] = 0x51;
  token[15] = 0x5A;
  config.tokens.push_back(TokenEntry{Group::Paint, token, false});

  Engine engine(config);
  std::atomic<bool> finished{false};
  int rc = -1;
  std::thread engine_thread([&] {
    rc = engine.run();
    finished.store(true);
  });
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!finished.load() && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  if (!finished.load())
    engine.request_stop();
  engine_thread.join();

  check(finished.load(), "4005 stops engine instead of reconnecting");
  check(rc == 2, "4005 returns error code 2");
  check(server.snapshot().connections == 1,
        "4005 does not loop reconnect");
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
  test_frame_endpoint(cert, key);
  test_frame_websocket(cert, key);
  test_close_code_transport(cert, key);
  test_engine_stops_on_4005(cert, key);
  test_end_to_end(cert, key);

  if (failures == 0) {
    std::cout << "fake_server_test OK (state machine + NewSch1122 end-to-end)\n";
    return 0;
  }
  std::cerr << failures << " failure(s)\n";
  return 1;
}
