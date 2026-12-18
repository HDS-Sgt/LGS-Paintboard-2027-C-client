// 独立假服务端进程。配合 `./main --fake` 使用：
//
//   make fake-server
//   ./fake_server
//   ./main --fake --scheduler newsch1122 --draw 4,4,FF0000 --limit 1
//
// 实现 /ws?public=0（绑定/绘画/TICK）和 /ws?public=1（RULES + SNAPSHOT/PUBLIC）；
// 定位是理想网络状态：零延迟、有序、不丢包、不断线、无限流、无竞争者，
// 公共流在版本变化时立即推送（事件驱动，不模拟 public_delay_ms）。
// 可选 --frame-port 在 127.0.0.1 上开一个只读网页画布端点（仅显示画布，
// WebSocket 实时推送），
// 不实现线上协议 API 和对抗性故障注入。
#include "fake_server/fake_server.hpp"
#include "fake_server/tui.hpp"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <chrono>
#include <unistd.h>

namespace {

volatile std::sig_atomic_t g_stop = 0;

extern "C" void handle_signal(int) { g_stop = 1; }

void usage(const char* program) {
  std::printf("usage: %s [options]\n", program);
  std::puts("  --host <ipv4>                监听地址（默认 127.0.0.1）");
  std::puts("  --port N                     监听端口（默认 18443，0=临时端口）");
  std::puts("  --frame-port N               本地网页画布端口（仅显示画布、实时推送；0=临时端口；默认关闭）");
  std::puts("  --width N / --height N       画布尺寸（默认 16x16）");
  std::puts("  --radius N                   声纳半径（默认 2）");
  std::puts("  --tps N                      RULES 里的 tick 频率（默认 128）");
  std::puts("  --cooldown-base-us N         冷却基数（默认 2000）");
  std::puts("  --cooldown-per-px-us N       每格曼哈顿冷却（默认 100）");
  std::puts("  --max-slots N                槽位上限（默认 16）");
  std::puts("  --max-paints N               单 BATCH 绘画上限（默认 1024）");
  std::puts("  --cert <file>                证书（默认 fake_server_cert.pem）");
  std::puts("  --key <file>                 私钥（默认 fake_server_key.pem）");
  std::puts("  --trace <file>               写事件 CSV（含 SNAPSHOT/PUBLIC；会影响吞吐）");
  std::puts("  --tui                        启动实时终端界面（q 退出）");
}

bool parse_u32(const char* text, std::uint32_t& out) {
  if (!text || !*text)
    return false;
  char* end = nullptr;
  const unsigned long value = std::strtoul(text, &end, 10);
  if (!end || *end != '\0' || value > 0xFFFFFFFFul)
    return false;
  out = static_cast<std::uint32_t>(value);
  return true;
}

bool parse_u16(const char* text, std::uint16_t& out) {
  std::uint32_t value = 0;
  if (!parse_u32(text, value) || value > 0xFFFFu)
    return false;
  out = static_cast<std::uint16_t>(value);
  return true;
}

bool parse_u64(const char* text, std::uint64_t& out) {
  if (!text || !*text)
    return false;
  char* end = nullptr;
  const unsigned long long value = std::strtoull(text, &end, 10);
  if (!end || *end != '\0')
    return false;
  out = static_cast<std::uint64_t>(value);
  return true;
}

} // namespace

int main(int argc, char** argv) {
  using namespace paintboard::dev;

  FakeServerConfig config;
  config.port = 18443;
  bool use_tui = false;

  for (int i = 1; i < argc; ++i) {
    const char* arg = argv[i];
    auto need = [&](const char* option) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s needs an argument\n", option);
        return nullptr;
      }
      return argv[++i];
    };

    if (!std::strcmp(arg, "--help") || !std::strcmp(arg, "-h")) {
      usage(argv[0]);
      return 0;
    } else if (!std::strcmp(arg, "--host")) {
      const char* value = need(arg);
      if (!value) return 2;
      config.host = value;
    } else if (!std::strcmp(arg, "--port")) {
      const char* value = need(arg);
      if (!value) return 2;
      if (!parse_u16(value, config.port)) {
        std::fprintf(stderr, "bad --port: %s\n", value);
        return 2;
      }
    } else if (!std::strcmp(arg, "--frame-port")) {
      const char* value = need(arg);
      if (!value) return 2;
      if (!parse_u16(value, config.frame_port)) {
        std::fprintf(stderr, "bad --frame-port: %s\n", value);
        return 2;
      }
      config.frame_enabled = true;
    } else if (!std::strcmp(arg, "--width")) {
      const char* value = need(arg);
      if (!value) return 2;
      if (!parse_u16(value, config.width)) {
        std::fprintf(stderr, "bad --width: %s\n", value);
        return 2;
      }
    } else if (!std::strcmp(arg, "--height")) {
      const char* value = need(arg);
      if (!value) return 2;
      if (!parse_u16(value, config.height)) {
        std::fprintf(stderr, "bad --height: %s\n", value);
        return 2;
      }
    } else if (!std::strcmp(arg, "--radius")) {
      const char* value = need(arg);
      if (!value) return 2;
      if (!parse_u16(value, config.radius)) {
        std::fprintf(stderr, "bad --radius: %s\n", value);
        return 2;
      }
    } else if (!std::strcmp(arg, "--tps")) {
      const char* value = need(arg);
      if (!value) return 2;
      if (!parse_u64(value, config.tps)) {
        std::fprintf(stderr, "bad --tps: %s\n", value);
        return 2;
      }
    } else if (!std::strcmp(arg, "--cooldown-base-us")) {
      const char* value = need(arg);
      if (!value) return 2;
      if (!parse_u64(value, config.cooldown_base)) {
        std::fprintf(stderr, "bad --cooldown-base-us: %s\n", value);
        return 2;
      }
    } else if (!std::strcmp(arg, "--cooldown-per-px-us")) {
      const char* value = need(arg);
      if (!value) return 2;
      if (!parse_u64(value, config.cooldown_per_px)) {
        std::fprintf(stderr, "bad --cooldown-per-px-us: %s\n", value);
        return 2;
      }
    } else if (!std::strcmp(arg, "--max-slots")) {
      const char* value = need(arg);
      if (!value) return 2;
      if (!parse_u32(value, config.max_slots)) {
        std::fprintf(stderr, "bad --max-slots: %s\n", value);
        return 2;
      }
    } else if (!std::strcmp(arg, "--max-paints")) {
      const char* value = need(arg);
      if (!value) return 2;
      if (!parse_u32(value, config.max_paints)) {
        std::fprintf(stderr, "bad --max-paints: %s\n", value);
        return 2;
      }
    } else if (!std::strcmp(arg, "--cert")) {
      const char* value = need(arg);
      if (!value) return 2;
      config.cert = value;
    } else if (!std::strcmp(arg, "--key")) {
      const char* value = need(arg);
      if (!value) return 2;
      config.key = value;
    } else if (!std::strcmp(arg, "--trace")) {
      const char* value = need(arg);
      if (!value) return 2;
      config.trace_path = value;
    } else if (!std::strcmp(arg, "--tui")) {
      use_tui = true;
    } else {
      std::fprintf(stderr, "unknown option: %s\n", arg);
      usage(argv[0]);
      return 2;
    }
  }

  if (::access(config.cert.c_str(), R_OK) != 0) {
    std::fprintf(stderr,
                 "certificate not readable: %s\n"
                 "run `make fake-server` first, or pass --cert/--key\n",
                 config.cert.c_str());
    return 2;
  }
  if (::access(config.key.c_str(), R_OK) != 0) {
    std::fprintf(stderr, "private key not readable: %s\n", config.key.c_str());
    return 2;
  }

  ::signal(SIGINT, handle_signal);
  ::signal(SIGTERM, handle_signal);

  FakeServer server(config);
  std::string error;
  if (!server.start(error)) {
    std::fprintf(stderr, "fake_server start failed: %s\n", error.c_str());
    return 1;
  }

  if (use_tui) {
    FakeServerConfig view = config;
    view.port = server.port();
    view.frame_port = server.frame_port();
    if (!run_tui(server, view, g_stop)) {
      std::fprintf(stderr, "TUI failed, falling back to headless mode\n");
      use_tui = false;
    }
  }

  if (!use_tui) {
    std::printf("fake_server listening %s:%u\n", config.host.c_str(),
                static_cast<unsigned>(server.port()));
    if (config.frame_enabled)
      std::printf("frame=http://127.0.0.1:%u/ (canvas only, read-only)\n",
                  static_cast<unsigned>(server.frame_port()));
    std::printf("cert=%s key=%s\n", config.cert.c_str(), config.key.c_str());
    if (!config.trace_path.empty())
      std::printf("trace=%s\n", config.trace_path.c_str());
    std::printf("connect with: ./main --fake%s\n",
                config.port == 18443 ? "" : " --fake-port <this port>");
    std::fflush(stdout);

    while (!g_stop) {
      if (server.has_error())
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }

  server.stop();
  std::printf("fake_server stats: bound=%llu ok=%llu cooling=%llu invalid=%llu "
              "batches=%llu ticks=%llu\n",
              static_cast<unsigned long long>(server.bind_ok()),
              static_cast<unsigned long long>(server.ok_paints()),
              static_cast<unsigned long long>(server.cooling()),
              static_cast<unsigned long long>(server.invalid_paints()),
              static_cast<unsigned long long>(server.batches()),
              static_cast<unsigned long long>(server.ticks()));

  if (!server.error().empty()) {
    std::fprintf(stderr, "fake_server error: %s\n", server.error().c_str());
    return 1;
  }
  return 0;
}
