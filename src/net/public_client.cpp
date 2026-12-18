#include "net/public_client.hpp"

#include "net/transport.hpp"
#include "protocol/wire.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <string>
#include <thread>

namespace paintboard {

PublicClient::PublicClient(const Config& config, Board& board,
                           RuntimeStatus& status, Logger& log)
    : config_(config), board_(board), status_(status), log_(log) {}

void PublicClient::request_stop() { stop_.store(true); }

void PublicClient::run() {
  int failures = 0;
  while (!stop_.load() && !status_.stop.load() && !status_.abort.load()) {
    std::uint32_t retry_ms = 1000;
    try {
      TcpTransport transport(config_.host, config_.port, config_.proxy);
      std::string path = "/ws?public=1";
      const Tick since = board_.since();
      if (since != 0) path += "&since=" + std::to_string(since);
      const std::string url =
          "wss://" + config_.host + ":" + config_.port + path;
      transport.connect(url);
      log_.logf("[pub] connected {}", path);
      failures = 0;

      while (!stop_.load() && !status_.stop.load() && !status_.abort.load()) {
        auto payload = transport.recv(std::chrono::milliseconds(200));
        if (!payload) continue;
        if (payload->empty()) continue;

        switch ((*payload)[0]) {
          case 0x84:
            board_.apply_rules(protocol::parse_rules(*payload));
            break;
          case 0x83:
            if (!board_.apply_snapshot(*payload)) {
              log_.logf("[pub] bad snapshot");
            }
            break;
          case 0x82:
            if (!board_.apply_public(*payload)) {
              log_.logf("[pub] public version mismatch; resync");
              break;
            }
            continue;
          default:
            // 未知类型必须忽略，前向兼容。
            break;
        }
        if ((*payload)[0] == 0x82) break;
      }
    } catch (const WebSocketClosed& closed) {
      const std::uint16_t code = closed.code();
      if (!stop_.load() && !status_.stop.load() && !status_.abort.load()) {
        log_.logf("[pub] closed code={}\n", code);
      }
      if (code == 4005) {
        log_.logf("[pub] IP banned (4005); stop reconnecting\n");
        status_.abort.store(true);
        return;
      }
      const bool violation = code == 4000 || code == 4002;
      if (violation) {
        ++failures;
        const int shift = std::min(failures - 1, 6);
        retry_ms = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(30000ull << shift, 300000ull));
        log_.logf("[pub] reconnect in {}ms\n", retry_ms);
      }
    } catch (const std::exception& e) {
      if (!stop_.load() && !status_.stop.load() && !status_.abort.load()) {
        log_.logf("[pub] {}", e.what());
      }
      ++failures;
      const int shift = std::min(failures - 1, 6);
      retry_ms = static_cast<std::uint32_t>(
          std::min<std::uint64_t>(1000ull << shift, 60000ull));
    }

    if (!stop_.load() && !status_.stop.load() && !status_.abort.load()) {
      for (std::uint32_t waited = 0;
           waited < retry_ms && !stop_.load() && !status_.stop.load() &&
           !status_.abort.load();
           waited += 100) {
        std::this_thread::sleep_for(
            std::chrono::milliseconds(std::min<std::uint32_t>(100, retry_ms - waited)));
      }
    }
  }
}

} // namespace paintboard
