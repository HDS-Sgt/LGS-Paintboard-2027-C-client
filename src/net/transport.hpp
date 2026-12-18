#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace paintboard {

// 对端发送了 WebSocket Close 帧；code 是 RFC 6455 关闭码（如 4005）。
// 不是 Close 帧导致的 TLS/TCP 断开仍以普通 std::runtime_error 抛出。
class WebSocketClosed : public std::runtime_error {
 public:
  explicit WebSocketClosed(std::uint16_t code);

  std::uint16_t code() const noexcept { return code_; }

 private:
  std::uint16_t code_;
};

// 一条完整的 WebSocket 二进制消息，已解压为协议载荷。
class ITransport {
 public:
  virtual ~ITransport() = default;
  virtual void connect(const std::string& url) = 0;
  virtual void send(std::span<const std::uint8_t> payload) = 0;
  virtual std::optional<std::vector<std::uint8_t>> recv(
      std::chrono::milliseconds timeout) = 0;
  virtual void close() = 0;
};

class TcpTransport final : public ITransport {
 public:
  TcpTransport(std::string host, std::string port, std::string proxy);
  ~TcpTransport() override;

  TcpTransport(const TcpTransport&) = delete;
  TcpTransport& operator=(const TcpTransport&) = delete;

  void connect(const std::string& url) override;
  void send(std::span<const std::uint8_t> payload) override;
  std::optional<std::vector<std::uint8_t>> recv(
      std::chrono::milliseconds timeout) override;
  void close() override;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace paintboard
