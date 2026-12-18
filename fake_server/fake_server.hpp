// 独立假服务端：真实 TLS/WebSocket/zstd，处理 /ws?public=0 和 /ws?public=1。
//
// 定位是「理想网络状态」的服务端：零延迟、不丢包、不乱序、不合并、不断线、
// 无限流（不模拟线上 public_delay_ms / 消息令牌桶 / 429 / 4003 / 4004），
// 也只有一个写入者（不注入竞争者）。工作连接每条 BATCH 同步回一条 TICK；
// 公共流在版本变化时经唤醒管道立即推送，RULES/SNAPSHOT/PUBLIC 严格按序。
// 仅保留协议本身的校验（非法 BATCH → 4000/4002）和默认关闭的
// work_close_code 测试注入。测试和独立进程共用这一份实现。
#pragma once

#include "paintboard/types.hpp"
#include "protocol/wire.hpp"

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <random>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace paintboard::dev {

using namespace paintboard;

namespace {
std::size_t pad4(std::size_t n) { return (n + 3) & ~std::size_t(3); }

std::uint16_t rd16(std::span<const std::uint8_t> p, std::size_t off) {
  return static_cast<std::uint16_t>(p[off]) |
         (static_cast<std::uint16_t>(p[off + 1]) << 8);
}

std::uint32_t rd32(std::span<const std::uint8_t> p, std::size_t off) {
  return static_cast<std::uint32_t>(p[off]) |
         (static_cast<std::uint32_t>(p[off + 1]) << 8) |
         (static_cast<std::uint32_t>(p[off + 2]) << 16) |
         (static_cast<std::uint32_t>(p[off + 3]) << 24);
}

void put16(std::vector<std::uint8_t>& out, std::size_t off,
           std::uint32_t value) {
  out[off] = static_cast<std::uint8_t>(value & 255);
  out[off + 1] = static_cast<std::uint8_t>((value >> 8) & 255);
}

void put32(std::vector<std::uint8_t>& out, std::size_t off,
           std::uint32_t value) {
  for (int i = 0; i < 4; ++i)
    out[off + i] = static_cast<std::uint8_t>((value >> (8 * i)) & 255);
}

void put64(std::vector<std::uint8_t>& out, std::size_t off,
           std::uint64_t value) {
  for (int i = 0; i < 8; ++i)
    out[off + i] = static_cast<std::uint8_t>((value >> (8 * i)) & 255);
}

std::string lower(std::string s) {
  for (char& c : s)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string trim(std::string s) {
  const std::size_t first = s.find_first_not_of(" \t\r\n");
  if (first == std::string::npos)
    return {};
  const std::size_t last = s.find_last_not_of(" \t\r\n");
  return s.substr(first, last - first + 1);
}

std::string ssl_error_text() {
  const unsigned long code = ERR_get_error();
  if (code == 0)
    return "unknown TLS error";
  char buf[256];
  ERR_error_string_n(code, buf, sizeof(buf));
  return buf;
}

std::string csv_escape(const std::string& text) {
  if (text.find_first_of(",\"\r\n") == std::string::npos)
    return text;
  std::string out = "\"";
  for (char c : text) {
    if (c == '"')
      out += "\"\"";
    else
      out += c;
  }
  out += '"';
  return out;
}
} // namespace

// 事件 trace：TUI 的“最近操作”和离线性能统计共用这一份记录。
// 只记录服务端真实发生的事，不记录 token 内容（uid 是 token 的稳定哈希）。
enum class TraceKind {
  Rules,
  ClientConnect,
  ClientDisconnect,
  BatchRecv,
  Bind,
  Unbind,
  BindLost,
  PaintOk,
  PaintCooling,
  PaintSlotInvalid,
  Sonar,
  TickSent,
  SnapshotSent,
  PublicSent,
  Error,
};

inline const char* trace_kind_name(TraceKind kind) {
  switch (kind) {
    case TraceKind::Rules: return "RULES";
    case TraceKind::ClientConnect: return "CLIENT_CONNECT";
    case TraceKind::ClientDisconnect: return "CLIENT_DISCONNECT";
    case TraceKind::BatchRecv: return "BATCH_RECV";
    case TraceKind::Bind: return "BIND";
    case TraceKind::Unbind: return "UNBIND";
    case TraceKind::BindLost: return "BIND_LOST";
    case TraceKind::PaintOk: return "PAINT_OK";
    case TraceKind::PaintCooling: return "PAINT_COOLING";
    case TraceKind::PaintSlotInvalid: return "PAINT_SLOT_INVALID";
    case TraceKind::Sonar: return "SONAR";
    case TraceKind::TickSent: return "TICK_SENT";
    case TraceKind::SnapshotSent: return "SNAPSHOT_SENT";
    case TraceKind::PublicSent: return "PUBLIC_SENT";
    case TraceKind::Error: return "ERROR";
  }
  return "UNKNOWN";
}

struct TraceEvent {
  std::uint64_t t_us = 0; // 服务端 UNIX 微秒，与 brush.t / cooling 同源
  TraceKind kind = TraceKind::Error;
  std::uint16_t slot = 0;
  std::uint64_t uid = 0;
  std::uint32_t idx = 0;
  std::uint32_t color = 0;
  std::uint8_t status = 0;
  std::uint64_t value = 0;
  std::uint64_t tick = 0;
  std::uint32_t a = 0;
  std::uint32_t b = 0;
  std::string detail;
};

// 给 TUI 用的一致性快照。canvas / recent 都是拷贝，调用方可以慢慢画。
struct FakeServerSnapshot {
  std::uint64_t now_us = 0;
  std::uint64_t started_us = 0;
  std::uint64_t bind_ok = 0;
  std::uint64_t ok_paints = 0;
  std::uint64_t cooling = 0;
  std::uint64_t invalid_paints = 0;
  std::uint64_t batches = 0;
  std::uint64_t ticks = 0;
  std::uint64_t current_tick = 0;
  std::uint64_t connections = 0;
  bool client_connected = false;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
  std::uint16_t radius = 0;
  std::uint32_t max_slots = 0;
  std::uint32_t active_bindings = 0;
  std::string error;
  std::vector<std::uint32_t> canvas;
  std::vector<TraceEvent> recent;
};

struct FakeServerConfig {
  std::string host = "127.0.0.1";
  std::uint16_t port = 0; // 0 = 临时端口；独立进程默认用 18443
  std::uint16_t width = 16;
  std::uint16_t height = 16;
  std::uint16_t radius = 2;
  std::uint64_t tps = 128;
  std::uint64_t cooldown_base = 2000;
  std::uint64_t cooldown_per_px = 100;
  std::uint32_t max_slots = 16;
  std::uint32_t max_paints = 1024;
  std::string cert = "fake_server_cert.pem";
  std::string key = "fake_server_key.pem";
  std::string trace_path; // 空 = 不写 CSV；非空时追加到文件
  bool frame_enabled = false;   // 可选的本地只读看图端点
  std::uint16_t frame_port = 0; // 0 = 临时端口（仅 frame_enabled 时）
  // 非 0：工作连接发完 RULES 后立即用该关闭码断开（测试客户端关闭码路径）。
  std::uint16_t work_close_code = 0;
};

class FakeServer {
 public:
  explicit FakeServer(FakeServerConfig config)
      : config_(std::move(config)),
        slots_(config_.max_slots),
        canvas_(static_cast<std::size_t>(config_.width) * config_.height, 0),
        l1_(static_cast<std::size_t>(config_.width) * config_.height, 0),
        l2_(static_cast<std::size_t>(config_.width) * config_.height, 0) {
    base_mono_ = std::chrono::steady_clock::now();
    base_us_ = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
  }

  ~FakeServer() { stop(); }

  FakeServer(const FakeServer&) = delete;
  FakeServer& operator=(const FakeServer&) = delete;

  bool start(std::string& error) {
    if (!config_.trace_path.empty()) {
      trace_file_.open(config_.trace_path,
                       std::ios::out | std::ios::trunc);
      if (!trace_file_) {
        error = "open trace file failed: " + config_.trace_path;
        return false;
      }
      trace_file_ << "t_us,event,slot,uid,idx,color,status,value,tick,a,b,detail\n";
      trace_file_.flush();
    }

    context_ = SSL_CTX_new(TLS_server_method());
    if (!context_) {
      error = "SSL_CTX_new: " + ssl_error_text();
      return false;
    }
    SSL_CTX_set_min_proto_version(context_, TLS1_2_VERSION);
    if (SSL_CTX_use_certificate_chain_file(context_, config_.cert.c_str()) !=
        1) {
      error = "load certificate: " + ssl_error_text();
      return false;
    }
    if (SSL_CTX_use_PrivateKey_file(context_, config_.key.c_str(),
                                    SSL_FILETYPE_PEM) != 1) {
      error = "load private key: " + ssl_error_text();
      return false;
    }
    if (SSL_CTX_check_private_key(context_) != 1) {
      error = "private key does not match certificate";
      return false;
    }

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      error = "socket failed";
      return false;
    }
    int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    if (::inet_pton(AF_INET, config_.host.c_str(), &addr.sin_addr) != 1) {
      error = "bind host must be an IPv4 address: " + config_.host;
      return false;
    }
    addr.sin_port = htons(config_.port);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr),
               sizeof(addr)) != 0) {
      error = "bind failed";
      return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) !=
        0) {
      error = "getsockname failed";
      return false;
    }
    port_ = ntohs(addr.sin_port);
    if (::listen(listen_fd_, 4) != 0) {
      error = "listen failed";
      return false;
    }

    if (config_.frame_enabled && !start_frame_listener(error))
      return false;

    // 公共流即时推送用的唤醒管道（读/写端都非阻塞）。
    if (::pipe(public_wake_) != 0) {
      error = "public wake pipe failed";
      return false;
    }
    for (int end : public_wake_) {
      const int flags = ::fcntl(end, F_GETFL, 0);
      if (flags < 0 || ::fcntl(end, F_SETFL, flags | O_NONBLOCK) != 0) {
        error = "public wake pipe fcntl failed";
        return false;
      }
    }

    thread_ = std::thread([this] { run(); });
    if (frame_listen_fd_ >= 0)
      frame_thread_ = std::thread([this] { run_frame_server(); });
    return true;
  }

  void stop() {
    stop_.store(true);
    if (listen_fd_ >= 0)
      ::shutdown(listen_fd_, SHUT_RDWR);
    if (frame_listen_fd_ >= 0)
      ::shutdown(frame_listen_fd_, SHUT_RDWR);
    if (thread_.joinable())
      thread_.join();
    if (frame_thread_.joinable())
      frame_thread_.join();
    {
      std::lock_guard<std::mutex> lock(mu_);
      frame_cv_.notify_all();
    }
    join_frame_ws_workers();

    std::vector<ClientWorker> clients;
    {
      std::lock_guard<std::mutex> lock(conns_mu_);
      for (int fd : client_fds_)
        ::shutdown(fd, SHUT_RDWR);
      clients.swap(client_threads_);
    }
    for (ClientWorker& client : clients) {
      if (client.thread.joinable())
        client.thread.join();
    }
    {
      std::lock_guard<std::mutex> lock(conns_mu_);
      client_fds_.clear();
    }
    active_connections_.store(0);

    if (trace_file_.is_open())
      trace_file_.close();
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }
    if (frame_listen_fd_ >= 0) {
      ::close(frame_listen_fd_);
      frame_listen_fd_ = -1;
    }
    for (int& end : public_wake_) {
      if (end >= 0) {
        ::close(end);
        end = -1;
      }
    }
    if (context_) {
      SSL_CTX_free(context_);
      context_ = nullptr;
    }
  }

  std::uint16_t port() const { return port_; }
  std::uint16_t frame_port() const { return frame_port_; }

  std::string error() const {
    std::lock_guard<std::mutex> lock(mu_);
    return error_;
  }

  bool has_error() const {
    std::lock_guard<std::mutex> lock(mu_);
    return !error_.empty();
  }

  std::vector<std::uint32_t> canvas() const {
    std::lock_guard<std::mutex> lock(mu_);
    return canvas_;
  }

  std::uint64_t bind_ok() const {
    std::lock_guard<std::mutex> lock(mu_);
    return bind_ok_;
  }
  std::uint64_t ok_paints() const {
    std::lock_guard<std::mutex> lock(mu_);
    return ok_paints_;
  }
  std::uint64_t cooling() const {
    std::lock_guard<std::mutex> lock(mu_);
    return cooling_;
  }
  std::uint64_t invalid_paints() const {
    std::lock_guard<std::mutex> lock(mu_);
    return invalid_paints_;
  }
  std::uint64_t batches() const {
    std::lock_guard<std::mutex> lock(mu_);
    return batches_;
  }
  std::uint64_t ticks() const {
    std::lock_guard<std::mutex> lock(mu_);
    return ticks_;
  }

  FakeServerSnapshot snapshot(std::size_t recent_limit = 64) const {
    std::lock_guard<std::mutex> lock(mu_);
    FakeServerSnapshot out;
    out.now_us = now_us();
    out.started_us = base_us_;
    out.bind_ok = bind_ok_;
    out.ok_paints = ok_paints_;
    out.cooling = cooling_;
    out.invalid_paints = invalid_paints_;
    out.batches = batches_;
    out.ticks = ticks_;
    out.current_tick = tick_;
    out.connections = connections_;
    out.client_connected = active_connections_.load() > 0;
    out.width = config_.width;
    out.height = config_.height;
    out.radius = config_.radius;
    out.max_slots = config_.max_slots;
    out.active_bindings = static_cast<std::uint32_t>(
        std::count_if(slots_.begin(), slots_.end(),
                      [](const Binding& slot) { return slot.used; }));
    out.error = error_;
    out.canvas = canvas_;
    out.recent.reserve(std::min(recent_limit, recent_.size()));
    const std::size_t begin = recent_.size() > recent_limit
                                  ? recent_.size() - recent_limit
                                  : 0;
    for (std::size_t i = begin; i < recent_.size(); ++i)
      out.recent.push_back(recent_[i]);
    return out;
  }

  // 直接调用状态机（不经过 socket），供确定性单测使用。
  bool process_batch(std::span<const std::uint8_t> payload, TickEvent& out,
                     std::string& error) {
    std::lock_guard<std::mutex> lock(mu_);
    return process_batch_locked(payload, out, error);
  }

  std::vector<std::uint8_t> encode_tick(const TickEvent& event) const {
    const std::uint64_t cells =
        2ull * event.sonar.radius * event.sonar.radius +
        2ull * event.sonar.radius + 1;
    const std::size_t nr = event.results.size();
    const std::size_t nb = event.brushes.size();
    const std::size_t nk = event.sonar.center.size();
    const std::size_t ns = event.lost.size();
    const std::size_t total =
        32 + 12 * nb + pad4(2 * nb) + pad4(nr) + 4 * nr + 4 * nk +
        4 * nk * static_cast<std::size_t>(cells) + pad4(2 * ns);

    std::vector<std::uint8_t> out(total, 0);
    out[0] = 0x81;
    out[1] = 1;
    put16(out, 2, event.sonar.radius);
    put32(out, 4, static_cast<std::uint32_t>(nr));
    put64(out, 8, event.tick);
    put32(out, 16, static_cast<std::uint32_t>(nb));
    put32(out, 20, static_cast<std::uint32_t>(nk));
    put32(out, 24, static_cast<std::uint32_t>(ns));
    put32(out, 28, 0);

    const std::size_t bt = 32;
    const std::size_t bi = bt + 8 * nb;
    const std::size_t bs = bi + 4 * nb;
    const std::size_t st = bs + pad4(2 * nb);
    const std::size_t va = st + pad4(nr);
    const std::size_t si = va + 4 * nr;
    const std::size_t sc = si + 4 * nk;
    const std::size_t ls = sc + 4 * nk * static_cast<std::size_t>(cells);

    for (std::size_t i = 0; i < nb; ++i) {
      put64(out, bt + 8 * i, event.brushes[i].t);
      put32(out, bi + 4 * i, event.brushes[i].idx);
      put16(out, bs + 2 * i, event.brushes[i].slot);
    }
    for (std::size_t i = 0; i < nr; ++i) {
      out[st + i] = static_cast<std::uint8_t>(event.results[i].status);
      put32(out, va + 4 * i,
            static_cast<std::uint32_t>(
                std::min<std::uint64_t>(event.results[i].value, 0xFFFFFFFFu)));
    }
    for (std::size_t i = 0; i < nk; ++i)
      put32(out, si + 4 * i, event.sonar.center[i]);
    for (std::size_t i = 0; i < event.sonar.color.size(); ++i)
      put32(out, sc + 4 * i, event.sonar.color[i]);
    for (std::size_t i = 0; i < ns; ++i)
      put16(out, ls + 2 * i, event.lost[i]);
    return out;
  }

  std::vector<std::uint8_t> encode_rules() const {
    std::vector<std::uint8_t> out(96, 0);
    out[0] = 0x84;
    out[1] = 1;
    put16(out, 2, 0x20);
    put16(out, 4, config_.width);
    put16(out, 6, config_.height);
    put16(out, 8, config_.radius);
    put32(out, 12, static_cast<std::uint32_t>(config_.tps));
    put64(out, 16, config_.cooldown_base);
    put64(out, 24, config_.cooldown_per_px);
    put64(out, 32, 0); // 假服务端公共流立即推送，不模拟 public_delay_ms
    put64(out, 40, 50);
    put32(out, 64, config_.max_slots);
    put32(out, 68, config_.max_paints);
    put32(out, 72, 128);
    put32(out, 76, 128);
    put32(out, 80, 1u << 20);
    put32(out, 84, 1u << 20);
    put64(out, 88, now_us());
    return out;
  }

 private:
  struct Binding {
    bool used = false;
    Token token{};
    std::uint64_t uid = 0;
  };

  struct Brush {
    bool has = false;
    std::uint32_t idx = 0;
    std::uint64_t t = 0;
  };

  struct PublicChange {
    std::uint64_t version = 0;
    std::uint32_t idx = 0;
    std::uint32_t color = 0;
  };

  enum class PublicSend { Ok, NeedSnapshot, Error };

  static std::uint64_t uid_for(const Token& token) {
    std::uint64_t hash = 1469598103934665603ull;
    for (std::uint8_t byte : token) {
      hash ^= byte;
      hash *= 1099511628211ull;
    }
    return hash == 0 ? 1 : hash;
  }

  static bool zero_token(const Token& token) {
    for (std::uint8_t byte : token)
      if (byte != 0)
        return false;
    return true;
  }

  std::uint64_t now_us() const {
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - base_mono_);
    return base_us_ + static_cast<std::uint64_t>(elapsed.count());
  }

  void notify_public_locked() {
    if (public_wake_[1] >= 0) {
      const char byte = 1;
      const ssize_t ignored = ::write(public_wake_[1], &byte, 1);
      (void)ignored; // 管道满说明已有未消费通知，无需再写
    }
    frame_cv_.notify_all();
  }

  void drain_public_wake() {
    if (public_wake_[0] < 0)
      return;
    char buf[128];
    while (::read(public_wake_[0], buf, sizeof(buf)) > 0) {
    }
  }

  void set_error_locked(const std::string& text) {
    if (error_.empty())
      error_ = text;
  }

  void emit_trace_locked(TraceKind kind, std::uint16_t slot = 0,
                         std::uint64_t uid = 0, std::uint32_t idx = 0,
                         std::uint32_t color = 0, std::uint8_t status = 0,
                         std::uint64_t value = 0, std::uint64_t tick = 0,
                         std::uint32_t a = 0, std::uint32_t b = 0,
                         std::string detail = {}) {
    TraceEvent event;
    event.t_us = now_us();
    event.kind = kind;
    event.slot = slot;
    event.uid = uid;
    event.idx = idx;
    event.color = color;
    event.status = status;
    event.value = value;
    event.tick = tick;
    event.a = a;
    event.b = b;
    event.detail = std::move(detail);

    recent_.push_back(event);
    if (recent_.size() > kRecentTraceLimit)
      recent_.pop_front();

    if (!trace_file_.is_open())
      return;
    std::ostringstream line;
    line << event.t_us << ',' << trace_kind_name(event.kind) << ','
         << event.slot << ',' << event.uid << ',' << event.idx << ','
         << event.color << ',' << static_cast<unsigned>(event.status) << ','
         << event.value << ',' << event.tick << ',' << event.a << ','
         << event.b << ',' << csv_escape(event.detail) << '\n';
    trace_file_ << line.str();
    trace_file_.flush();
  }

  bool process_batch_locked(std::span<const std::uint8_t> payload,
                            TickEvent& out, std::string& error) {
    auto fail = [&](const std::string& text) {
      emit_trace_locked(TraceKind::Error, 0, 0, 0, 0, 0, 0, tick_ + 1, 0,
                        0, text);
      error = text;
      return false;
    };

    if (payload.size() < 16)
      return fail("BATCH shorter than 16-byte header");
    if (payload[0] != 0x01 || payload[1] != 1)
      return fail("BATCH type/version mismatch");
    if (rd16(payload, 2) != 0)
      return fail("BATCH reserved u16 not zero");
    const std::uint32_t nb = rd32(payload, 4);
    const std::uint32_t np = rd32(payload, 8);
    if (rd32(payload, 12) != 0)
      return fail("BATCH reserved u32 not zero");
    if (nb > config_.max_slots || np > config_.max_paints)
      return fail("BATCH count exceeds RULES limits");
    emit_trace_locked(TraceKind::BatchRecv, 0, 0, 0, 0, 0, 0, tick_ + 1,
                      nb, np);

    const std::size_t slot_end = 16 + 2 * static_cast<std::size_t>(nb);
    const std::size_t token_start = pad4(slot_end);
    const std::size_t token_end = token_start + 16 * static_cast<std::size_t>(nb);
    const std::size_t paint_slot_end =
        token_end + 2 * static_cast<std::size_t>(np);
    const std::size_t idx_start = pad4(paint_slot_end);
    const std::size_t idx_end = idx_start + 4 * static_cast<std::size_t>(np);
    const std::size_t color_start = idx_end;
    const std::size_t color_end = color_start + 4 * static_cast<std::size_t>(np);
    if (color_end != payload.size())
      return fail("BATCH length mismatch");

    for (std::size_t i = slot_end; i < token_start; ++i)
      if (payload[i] != 0)
        return fail("BATCH bind.slot padding not zero");
    for (std::size_t i = paint_slot_end; i < idx_start; ++i)
      if (payload[i] != 0)
        return fail("BATCH paint.slot padding not zero");

    std::vector<Bind> binds;
    binds.reserve(nb);
    for (std::uint32_t i = 0; i < nb; ++i) {
      Bind bind;
      bind.slot = rd16(payload, 16 + 2 * i);
      if (bind.slot >= config_.max_slots)
        return fail("BATCH bind.slot out of range");
      std::memcpy(bind.token.data(), payload.data() + token_start + 16 * i, 16);
      binds.push_back(bind);
    }

    std::vector<Paint> paints;
    paints.reserve(np);
    for (std::uint32_t i = 0; i < np; ++i) {
      Paint paint;
      paint.slot = rd16(payload, token_end + 2 * i);
      if (paint.slot >= config_.max_slots)
        return fail("BATCH paint.slot out of range");
      paint.idx = rd32(payload, idx_start + 4 * i);
      paint.color = rd32(payload, color_start + 4 * i);
      if (paint.idx >= canvas_.size())
        return fail("BATCH paint.idx out of range");
      if ((paint.color >> 24) != 255)
        return fail("BATCH paint.color alpha is not 255");
      paints.push_back(paint);
    }

    TickEvent event;
    event.tick = ++tick_;
    bool public_changed = false;
    event.results.reserve(binds.size() + paints.size());

    for (const Bind& bind : binds) {
      ++bind_ok_;
      if (zero_token(bind.token)) {
        if (slots_[bind.slot].used) {
          emit_trace_locked(TraceKind::Unbind, bind.slot,
                            slots_[bind.slot].uid, 0, 0, 0, 0, tick_ + 1);
          token_slot_.erase(slots_[bind.slot].token);
          slots_[bind.slot] = Binding{};
        }
      } else {
        const auto used = token_slot_.find(bind.token);
        if (used != token_slot_.end() && used->second != bind.slot) {
          const SlotId old = used->second;
          emit_trace_locked(TraceKind::BindLost, old, slots_[old].uid, 0, 0, 0,
                            0, tick_ + 1);
          slots_[old] = Binding{};
          token_slot_.erase(used);
          event.lost.push_back(old);
        }
        if (slots_[bind.slot].used) {
          emit_trace_locked(TraceKind::Unbind, bind.slot,
                            slots_[bind.slot].uid, 0, 0, 0, 0, tick_ + 1);
          token_slot_.erase(slots_[bind.slot].token);
        }
        Binding next;
        next.used = true;
        next.token = bind.token;
        next.uid = uid_for(bind.token);
        slots_[bind.slot] = next;
        token_slot_[bind.token] = bind.slot;
        emit_trace_locked(TraceKind::Bind, bind.slot, next.uid, 0, 0, 0, 0,
                          tick_ + 1);
      }
      TickResult result;
      result.status = PaintStatus::Ok;
      event.results.push_back(result);
    }

    std::vector<std::uint32_t> ok_indices;
    std::vector<SlotId> ok_slots;
    ok_indices.reserve(paints.size());
    ok_slots.reserve(paints.size());
    for (const Paint& paint : paints) {
      TickResult result;
      const Binding& bind = slots_[paint.slot];
      if (!bind.used) {
        result.status = PaintStatus::SlotInvalid;
        ++invalid_paints_;
        emit_trace_locked(TraceKind::PaintSlotInvalid, paint.slot, 0, paint.idx,
                          paint.color, static_cast<std::uint8_t>(result.status),
                          0, tick_ + 1);
        event.results.push_back(result);
        continue;
      }

      Brush& brush = brush_by_uid_[bind.uid];
      const std::uint64_t now = now_us();
      if (brush.has) {
        const std::uint64_t ax = brush.idx % config_.width;
        const std::uint64_t ay = brush.idx / config_.width;
        const std::uint64_t bx = paint.idx % config_.width;
        const std::uint64_t by = paint.idx / config_.width;
        const std::uint64_t distance =
            (ax > bx ? ax - bx : bx - ax) + (ay > by ? ay - by : by - ay);
        const std::uint64_t ready =
            brush.t + config_.cooldown_base + config_.cooldown_per_px * distance;
        if (now < ready) {
          result.status = PaintStatus::Cooling;
          result.value = std::min<std::uint64_t>(ready - now, 0xFFFFFFFFu);
          ++cooling_;
          emit_trace_locked(
              TraceKind::PaintCooling, paint.slot, bind.uid, paint.idx,
              paint.color, static_cast<std::uint8_t>(result.status),
              result.value, tick_ + 1);
          event.results.push_back(result);
          continue;
        }
      }

      result.status = PaintStatus::Ok;
      ++ok_paints_;
      const std::uint32_t old = canvas_[paint.idx];
      if (old != paint.color) {
        const std::uint32_t h1 = l1_[paint.idx];
        const std::uint32_t h2 = l2_[paint.idx];
        std::uint32_t next_l2 = paint.color;
        if (h1 != old && h1 != paint.color)
          next_l2 = h1;
        else if (h2 != old && h2 != paint.color)
          next_l2 = h2;
        l2_[paint.idx] = next_l2;
        l1_[paint.idx] = old;
        canvas_[paint.idx] = paint.color;
        ++public_version_;
        public_changes_.push_back(
            PublicChange{public_version_, paint.idx, paint.color});
        if (public_changes_.size() > kPublicLogLimit)
          public_changes_.pop_front();
        public_changed = true;
      }
      brush.has = true;
      brush.idx = paint.idx;
      brush.t = now;
      event.brushes.push_back(BrushUpdate{paint.slot, paint.idx, now});
      ok_indices.push_back(paint.idx);
      ok_slots.push_back(paint.slot);
      emit_trace_locked(TraceKind::PaintOk, paint.slot, bind.uid, paint.idx,
                        paint.color, static_cast<std::uint8_t>(result.status),
                        0, tick_ + 1);
      event.results.push_back(result);
    }

    ++batches_;
    event.sonar.radius = config_.radius;
    event.sonar.tick = event.tick;
    const std::uint64_t cells =
        2ull * config_.radius * config_.radius + 2ull * config_.radius + 1;
    event.sonar.center.reserve(ok_indices.size());
    event.sonar.color.reserve(ok_indices.size() *
                              static_cast<std::size_t>(cells));
    for (std::size_t oi = 0; oi < ok_indices.size(); ++oi) {
      const std::uint32_t idx = ok_indices[oi];
      event.sonar.center.push_back(idx);
      const SlotId slot = ok_slots[oi];
      const std::uint64_t uid = slots_[slot].uid;
      emit_trace_locked(TraceKind::Sonar, slot, uid, idx, 0, 0,
                        config_.radius, tick_ + 1,
                        static_cast<std::uint32_t>(cells));
      const std::uint32_t cx = idx % config_.width;
      const std::uint32_t cy = idx / config_.width;
      const std::int32_t radius = config_.radius;
      for (std::int32_t dy = -radius; dy <= radius; ++dy) {
        const std::int32_t span = radius - std::abs(dy);
        for (std::int32_t dx = -span; dx <= span; ++dx) {
          const std::int64_t x = static_cast<std::int64_t>(cx) + dx;
          const std::int64_t y = static_cast<std::int64_t>(cy) + dy;
          if (x < 0 || y < 0 || x >= config_.width || y >= config_.height) {
            event.sonar.color.push_back(0);
          } else {
            event.sonar.color.push_back(
                canvas_[static_cast<std::size_t>(y) * config_.width + x]);
          }
        }
      }
    }

    ++ticks_;
    if (public_changed)
      notify_public_locked();
    out = std::move(event);
    return true;
  }

  std::vector<std::uint8_t> encode_snapshot(
      std::span<const std::uint32_t> cols, std::span<const std::uint32_t> l1,
      std::span<const std::uint32_t> l2, std::uint64_t version) const {
    const std::size_t pixels =
        static_cast<std::size_t>(config_.width) * config_.height;
    std::vector<std::uint8_t> out(16 + 12 * pixels, 0);
    out[0] = 0x83;
    out[1] = 1;
    out[2] = 1; // codec 1：当前画面 + L1 + L2
    put16(out, 4, config_.width);
    put16(out, 6, config_.height);
    put64(out, 8, version);
    for (std::size_t i = 0; i < pixels; ++i) {
      put32(out, 16 + 4 * i, cols[i]);
      put32(out, 16 + 4 * pixels + 4 * i, l1[i]);
      put32(out, 16 + 8 * pixels + 4 * i, l2[i]);
    }
    return out;
  }

  std::vector<std::uint8_t> encode_public(
      std::span<const PublicChange> changes, std::uint64_t from) const {
    std::vector<PublicChange> sorted(changes.begin(), changes.end());
    // PUBLIC 的差分键必须非降序；同一像素重复落笔时保持版本顺序。
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const PublicChange& a, const PublicChange& b) {
                       return a.idx < b.idx;
                     });

    const std::size_t n = sorted.size();
    std::vector<std::uint8_t> deltas;
    deltas.reserve(n);
    std::vector<std::uint32_t> big;
    std::uint32_t prev = 0;
    for (std::size_t i = 0; i < n; ++i) {
      const std::uint32_t key = sorted[i].idx;
      const std::uint32_t delta =
          i == 0 ? key : (key >= prev ? key - prev : 0);
      if (delta >= 255) {
        deltas.push_back(255);
        big.push_back(delta);
      } else {
        deltas.push_back(static_cast<std::uint8_t>(delta));
      }
      prev = key;
    }

    const std::size_t total =
        36 + 8 + pad4(n) + 4 * big.size() + 4 * n;
    std::vector<std::uint8_t> out(total, 0);
    out[0] = 0x82;
    out[1] = 1;
    put16(out, 2, 32);
    put32(out, 4, static_cast<std::uint32_t>(n));
    put64(out, 8, from);
    put64(out, 16, from + n);
    put32(out, 24, 1); // 一条 PUBLIC 一个段，段内按 idx 前缀和
    put32(out, 28, static_cast<std::uint32_t>(big.size()));
    put32(out, 32, 0); // order=0：键就是行优先 idx
    put32(out, 36, static_cast<std::uint32_t>(n)); // seg.tick
    put32(out, 40, static_cast<std::uint32_t>(n)); // seg.n
    const std::size_t dsmall_at = 44;
    for (std::size_t i = 0; i < n; ++i)
      out[dsmall_at + i] = deltas[i];
    const std::size_t dbig_at = dsmall_at + pad4(n);
    for (std::size_t i = 0; i < big.size(); ++i)
      put32(out, dbig_at + 4 * i, big[i]);
    const std::size_t color_at = dbig_at + 4 * big.size();
    for (std::size_t i = 0; i < n; ++i)
      put32(out, color_at + 4 * i, sorted[i].color);
    return out;
  }

  bool send_snapshot(SSL* ssl, std::uint64_t& cursor) {
    std::vector<std::uint32_t> cols;
    std::vector<std::uint32_t> l1;
    std::vector<std::uint32_t> l2;
    std::uint64_t version = 0;
    {
      std::lock_guard<std::mutex> lock(mu_);
      cols = canvas_;
      l1 = l1_;
      l2 = l2_;
      version = public_version_;
    }
    const auto payload = encode_snapshot(cols, l1, l2, version);
    const auto wire = protocol::zstd_encode(payload);
    if (!send_frame(ssl, 2, wire))
      return false;
    cursor = version;
    std::lock_guard<std::mutex> lock(mu_);
    emit_trace_locked(TraceKind::SnapshotSent, 0, 0, 0, 0, 0, payload.size(),
                      version, config_.width, config_.height, "codec 1");
    return true;
  }

  bool can_catch_up(std::uint64_t since) const {
    std::lock_guard<std::mutex> lock(mu_);
    if (since == 0 || since > public_version_)
      return false;
    if (since == public_version_)
      return true;
    return !public_changes_.empty() &&
           public_changes_.front().version <= since + 1;
  }

  PublicSend send_public_updates(SSL* ssl, std::uint64_t& cursor) {
    // 理想网络：一次把积压的 PUBLIC 全部连续推完，不按轮询周期分批。
    for (;;) {
      std::vector<PublicChange> changes;
      std::uint64_t version = 0;
      {
        std::lock_guard<std::mutex> lock(mu_);
        version = public_version_;
        if (cursor == version)
          return PublicSend::Ok;
        if (cursor > version || public_changes_.empty() ||
            public_changes_.front().version > cursor + 1)
          return PublicSend::NeedSnapshot;
        for (const PublicChange& change : public_changes_) {
          if (change.version > cursor) {
            changes.push_back(change);
            if (changes.size() >= 4096)
              break;
          }
        }
      }
      if (changes.empty())
        return PublicSend::NeedSnapshot;
      for (std::size_t i = 0; i < changes.size(); ++i) {
        if (changes[i].version != cursor + 1 + i)
          return PublicSend::NeedSnapshot;
      }
      const std::uint64_t to = changes.back().version;
      const auto payload = encode_public(changes, cursor);
      const auto wire = protocol::zstd_encode(payload);
      if (!send_frame(ssl, 2, wire))
        return PublicSend::Error;
      cursor = to;
      std::lock_guard<std::mutex> lock(mu_);
      emit_trace_locked(TraceKind::PublicSent, 0, 0, 0, 0, 0,
                        static_cast<std::uint64_t>(changes.size()), to, 0, 0);
    }
  }

  // ---------- Optional plain-HTTP frame endpoint ----------
  // 只监听 127.0.0.1：/ 返回仅显示画布的网页，/frame.raw 返回原始 RGBA，
  // /frame.bmp 保留 24-bit BMP 兼容旧用法；用于本地浏览器看图，
  // 不参与 2027 协议，也不能通过它绘画。

  bool start_frame_listener(std::string& error) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      error = "frame socket failed";
      return false;
    }
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(config_.frame_port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      const int saved = errno;
      ::close(fd);
      error = "frame bind 127.0.0.1 failed: " + std::string(std::strerror(saved));
      return false;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      const int saved = errno;
      ::close(fd);
      error = "frame getsockname failed: " + std::string(std::strerror(saved));
      return false;
    }
    frame_port_ = ntohs(addr.sin_port);
    if (::listen(fd, 8) != 0) {
      const int saved = errno;
      ::close(fd);
      error = "frame listen failed: " + std::string(std::strerror(saved));
      return false;
    }
    frame_listen_fd_ = fd;
    return true;
  }

  static bool plain_send_all(int fd, const void* data, std::size_t size) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    while (size > 0) {
      const ssize_t wrote = ::send(fd, p, size, MSG_NOSIGNAL);
      if (wrote > 0) {
        p += wrote;
        size -= static_cast<std::size_t>(wrote);
        continue;
      }
      if (wrote < 0 && errno == EINTR)
        continue;
      return false;
    }
    return true;
  }

  static bool send_http_response(int fd, const std::string& status,
                                 const std::string& content_type,
                                 std::span<const std::uint8_t> body,
                                 std::uint64_t version,
                                 const std::string& extra_headers = {}) {
    std::string head = "HTTP/1.1 " + status + "\r\n";
    if (!content_type.empty())
      head += "Content-Type: " + content_type + "\r\n";
    head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    head += "Cache-Control: no-store\r\n";
    head += "X-Board-Version: " + std::to_string(version) + "\r\n";
    head += extra_headers;
    head += "Connection: close\r\n\r\n";
    return plain_send_all(fd, head.data(), head.size()) &&
           (body.empty() || plain_send_all(fd, body.data(), body.size()));
  }

  static void send_http_text(int fd, const std::string& status,
                             const std::string& text,
                             std::uint64_t version = 0) {
    const auto body = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    send_http_response(fd, status, "text/plain; charset=utf-8", body,
                       version);
  }

  static unsigned query_scale(const std::string& query) {
    constexpr const char* kKey = "scale=";
    std::size_t pos = 0;
    while (pos <= query.size()) {
      const std::size_t end = query.find('&', pos);
      const std::string part =
          query.substr(pos, end == std::string::npos ? std::string::npos
                                                    : end - pos);
      if (part.rfind(kKey, 0) == 0) {
        char* tail = nullptr;
        const char* text = part.c_str() + std::strlen(kKey);
        const unsigned long value = std::strtoul(text, &tail, 10);
        if (tail && *tail == '\0' && value >= 1 && value <= 16)
          return static_cast<unsigned>(value);
        return 1;
      }
      if (end == std::string::npos)
        break;
      pos = end + 1;
    }
    return 1;
  }

  static const char* frame_html() {
    return R"HTML(<!doctype html>
<html lang="zh-CN">
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>canvas</title>
<style>
  html, body { margin:0; width:100%; height:100%; background:#000;
               overflow:hidden; }
  body { display:flex; align-items:center; justify-content:center; }
  canvas { display:block; image-rendering:pixelated;
           image-rendering:crisp-edges; background:#000; }
</style>
<canvas id="view"></canvas>
<script>
(() => {
  const view = document.getElementById('view');
  const ctx = view.getContext('2d', { alpha: false });
  let version = -1;
  let pollTimer = 0;
  let wsAttempts = 0;

  function fit() {
    if (!view.width || !view.height) return;
    const scale = Math.min(window.innerWidth / view.width,
                           window.innerHeight / view.height);
    view.style.width = Math.round(view.width * scale) + 'px';
    view.style.height = Math.round(view.height * scale) + 'px';
  }
  window.addEventListener('resize', fit);

  function show(w, h, bytes) {
    if (!w || !h || bytes.byteLength !== w * h * 4) return;
    if (view.width !== w || view.height !== h) {
      view.width = w;
      view.height = h;
      fit();
    }
    ctx.putImageData(new ImageData(bytes, w, h), 0, 0);
  }

  // 实时推送：画布一变化，服务端立刻下发一帧（16B 头 + RGBA）。
  function connect() {
    let ws;
    try {
      ws = new WebSocket('ws://' + location.host + '/frame.ws');
    } catch (e) {
      startPolling();
      return;
    }
    ws.binaryType = 'arraybuffer';
    ws.onopen = () => { wsAttempts = 0; };
    ws.onmessage = (ev) => {
      const buf = ev.data;
      if (!(buf instanceof ArrayBuffer) || buf.byteLength < 16) return;
      const dv = new DataView(buf);
      show(dv.getUint32(0, true), dv.getUint32(4, true),
           new Uint8ClampedArray(buf, 16));
      version = Number(dv.getBigUint64(8, true));
    };
    ws.onclose = () => {
      wsAttempts += 1;
      if (wsAttempts >= 3) {
        // 推送通道建立不起来时退回轮询，保证仍能看到画布。
        startPolling();
        return;
      }
      setTimeout(connect, 300 * wsAttempts);
    };
    ws.onerror = () => { try { ws.close(); } catch (e) {} };
  }

  // 兜底：每 100ms 拉取一次 /frame.raw（版本未变时服务端返回 304）。
  async function startPolling() {
    if (pollTimer) return;
    const poll = async () => {
      try {
        const url = version >= 0 ? '/frame.raw?v=' + version : '/frame.raw';
        const res = await fetch(url, { cache: 'no-store' });
        if (res.status === 200) {
          const w = Number(res.headers.get('X-Board-Width')) || 0;
          const h = Number(res.headers.get('X-Board-Height')) || 0;
          const buf = await res.arrayBuffer();
          if (w > 0 && h > 0 && buf.byteLength === w * h * 4) {
            show(w, h, new Uint8ClampedArray(buf));
            version = Number(res.headers.get('X-Board-Version')) || 0;
          }
        } else if (res.status === 304) {
          version = Number(res.headers.get('X-Board-Version')) || version;
        }
      } catch (e) {
        // 服务端暂未就绪或请求失败：保持当前画面，稍后重试。
      }
      pollTimer = setTimeout(poll, 100);
    };
    poll();
  }

  connect();
})();
</script>
</html>)HTML";
  }

  // 按 key=value 解析查询串里的无符号整数；缺省或格式错误返回 false。
  static bool query_u64(const std::string& query, const char* key,
                        std::uint64_t& out) {
    const std::size_t key_len = std::strlen(key);
    std::size_t pos = 0;
    while (pos <= query.size()) {
      const std::size_t end = query.find('&', pos);
      const std::string part =
          query.substr(pos, end == std::string::npos ? std::string::npos
                                                     : end - pos);
      if (part.size() > key_len && part.compare(0, key_len, key) == 0 &&
          part[key_len] == '=') {
        const char* text = part.c_str() + key_len + 1;
        char* tail = nullptr;
        const unsigned long long value = std::strtoull(text, &tail, 10);
        if (tail && *tail == '\0') {
          out = static_cast<std::uint64_t>(value);
          return true;
        }
        return false;
      }
      if (end == std::string::npos)
        break;
      pos = end + 1;
    }
    return false;
  }

  // 当前画布的原始 RGBA（每像素 4 字节，行优先从上到下），供网页端直接
  // 写入 ImageData，避免每帧重新编码 BMP。
  std::vector<std::uint8_t> frame_raw(std::uint32_t& w, std::uint32_t& h,
                                      std::uint64_t& version) const {
    std::vector<std::uint32_t> canvas;
    {
      std::lock_guard<std::mutex> lock(mu_);
      canvas = canvas_;
      version = public_version_;
    }
    w = config_.width;
    h = config_.height;
    const std::size_t pixels = static_cast<std::size_t>(w) * h;
    if (w == 0 || h == 0 || canvas.size() < pixels)
      return {};
    std::vector<std::uint8_t> out(pixels * 4);
    for (std::size_t i = 0; i < pixels; ++i) {
      const std::uint32_t color = canvas[i];
      out[i * 4] = static_cast<std::uint8_t>((color >> 16) & 0xFF);     // R
      out[i * 4 + 1] = static_cast<std::uint8_t>((color >> 8) & 0xFF);  // G
      out[i * 4 + 2] = static_cast<std::uint8_t>(color & 0xFF);         // B
      out[i * 4 + 3] = 0xFF;                                            // A
    }
    return out;
  }

  std::vector<std::uint8_t> frame_bmp(unsigned scale,
                                      std::uint64_t& version) const {
    scale = std::max(1u, std::min(scale, 16u));
    std::vector<std::uint32_t> canvas;
    {
      std::lock_guard<std::mutex> lock(mu_);
      canvas = canvas_;
      version = public_version_;
    }
    const std::uint32_t w = config_.width;
    const std::uint32_t h = config_.height;
    if (w == 0 || h == 0 || canvas.size() < static_cast<std::size_t>(w) * h)
      return {};
    const std::uint32_t ow = (w + scale - 1) / scale;
    const std::uint32_t oh = (h + scale - 1) / scale;
    if (static_cast<std::uint64_t>(ow) * oh > 16ull * 1024 * 1024)
      return {};
    const std::size_t stride =
        (static_cast<std::size_t>(ow) * 3 + 3) & ~std::size_t(3);
    const std::size_t total = 54 + stride * oh;
    std::vector<std::uint8_t> bmp(total, 0);
    bmp[0] = 'B';
    bmp[1] = 'M';
    put32(bmp, 2, static_cast<std::uint32_t>(total));
    put32(bmp, 10, 54);
    put32(bmp, 14, 40);
    put32(bmp, 18, ow);
    put32(bmp, 22, oh); // 正高度：行从下往上写
    put16(bmp, 26, 1);
    put16(bmp, 28, 24);
    put32(bmp, 34, static_cast<std::uint32_t>(stride * oh));
    put32(bmp, 38, 2835);
    put32(bmp, 42, 2835);
    for (std::uint32_t y = 0; y < oh; ++y) {
      const std::uint32_t sy =
          std::min<std::uint32_t>(y * scale, h - 1);
      const std::size_t row =
          54 + static_cast<std::size_t>(oh - 1 - y) * stride;
      for (std::uint32_t x = 0; x < ow; ++x) {
        const std::uint32_t sx =
            std::min<std::uint32_t>(x * scale, w - 1);
        const std::uint32_t color =
            canvas[static_cast<std::size_t>(sy) * w + sx];
        const std::size_t p = row + static_cast<std::size_t>(x) * 3;
        bmp[p] = static_cast<std::uint8_t>((color >> 16) & 0xFF); // B
        bmp[p + 1] = static_cast<std::uint8_t>((color >> 8) & 0xFF); // G
        bmp[p + 2] = static_cast<std::uint8_t>(color & 0xFF);        // R
      }
    }
    return bmp;
  }

  // 从 HTTP 请求头里按名字取一个值（不区分大小写）。
  static std::string header_value(const std::string& request,
                                  const char* name) {
    const std::size_t name_len = std::strlen(name);
    std::size_t pos = request.find("\r\n");
    while (pos != std::string::npos) {
      pos += 2;
      const std::size_t end = request.find("\r\n", pos);
      if (end == std::string::npos)
        break;
      const std::string line = request.substr(pos, end - pos);
      const std::size_t colon = line.find(':');
      if (colon != std::string::npos && colon == name_len) {
        bool equal = true;
        for (std::size_t i = 0; i < name_len && equal; ++i)
          equal = std::tolower(static_cast<unsigned char>(line[i])) ==
                  std::tolower(static_cast<unsigned char>(name[i]));
        if (equal) {
          std::size_t start = colon + 1;
          while (start < line.size() &&
                 (line[start] == ' ' || line[start] == '\t'))
            ++start;
          std::size_t stop = line.size();
          while (stop > start &&
                 (line[stop - 1] == ' ' || line[stop - 1] == '\t'))
            --stop;
          return line.substr(start, stop - start);
        }
      }
      pos = end;
    }
    return {};
  }

  // 发送一个未掩码的二进制 WebSocket 帧（服务端→浏览器）。
  static bool send_ws_binary(int fd, const std::uint8_t* data,
                             std::size_t size) {
    std::uint8_t head[10];
    std::size_t head_len = 0;
    head[0] = 0x82; // FIN + binary
    if (size < 126) {
      head[1] = static_cast<std::uint8_t>(size);
      head_len = 2;
    } else if (size <= 0xFFFF) {
      head[1] = 126;
      head[2] = static_cast<std::uint8_t>((size >> 8) & 0xFF);
      head[3] = static_cast<std::uint8_t>(size & 0xFF);
      head_len = 4;
    } else {
      head[1] = 127;
      for (int i = 0; i < 8; ++i)
        head[2 + i] = static_cast<std::uint8_t>(
            (static_cast<std::uint64_t>(size) >> (56 - 8 * i)) & 0xFF);
      head_len = 10;
    }
    return plain_send_all(fd, head, head_len) &&
           (size == 0 || plain_send_all(fd, data, size));
  }

  // 非阻塞检查对端连接是否仍然存活；收到 Close 就回一个 Close 并结束。
  static bool ws_peer_alive(int fd) {
    std::uint8_t buf[256];
    while (true) {
      const ssize_t got = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
      if (got == 0)
        return false;
      if (got < 0) {
        if (errno == EINTR)
          continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          return true;
        return false;
      }
      if ((buf[0] & 0x0F) == 8) {
        const std::uint8_t close_frame[4] = {0x88, 0x02, 0x03, 0xE8};
        plain_send_all(fd, close_frame, sizeof(close_frame));
        return false;
      }
      // 其它控制帧（如 Ping）忽略。
    }
  }

  // 一条网页推送连接：首帧立即发送当前画布，之后由版本变化唤醒推送。
  void frame_ws_stream(int fd) {
    std::uint64_t sent_version = ~0ull;
    while (!stop_.load()) {
      std::vector<std::uint8_t> payload;
      std::uint64_t version = 0;
      {
        std::unique_lock<std::mutex> lock(mu_);
        if (public_version_ == sent_version) {
          frame_cv_.wait_for(lock, std::chrono::milliseconds(200), [&] {
            return stop_.load() || !error_.empty() ||
                   public_version_ != sent_version;
          });
        }
        if (stop_.load() || !error_.empty())
          break;
        if (public_version_ == sent_version) {
          lock.unlock();
          if (!ws_peer_alive(fd))
            break;
          continue;
        }
        const std::uint32_t w = config_.width;
        const std::uint32_t h = config_.height;
        const std::size_t pixels = static_cast<std::size_t>(w) * h;
        if (w == 0 || h == 0 || canvas_.size() < pixels)
          continue;
        version = public_version_;
        payload.resize(16 + pixels * 4);
        put32(payload, 0, w);
        put32(payload, 4, h);
        for (int i = 0; i < 8; ++i)
          payload[8 + static_cast<std::size_t>(i)] =
              static_cast<std::uint8_t>((version >> (8 * i)) & 0xFF);
        for (std::size_t i = 0; i < pixels; ++i) {
          const std::uint32_t color = canvas_[i];
          std::uint8_t* dst = payload.data() + 16 + i * 4;
          dst[0] = static_cast<std::uint8_t>((color >> 16) & 0xFF); // R
          dst[1] = static_cast<std::uint8_t>((color >> 8) & 0xFF);  // G
          dst[2] = static_cast<std::uint8_t>(color & 0xFF);         // B
          dst[3] = 0xFF;                                            // A
        }
      }
      if (!ws_peer_alive(fd) ||
          !send_ws_binary(fd, payload.data(), payload.size()))
        break;
      sent_version = version;
    }
  }

  void start_frame_ws(int fd) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::lock_guard<std::mutex> lock(frame_ws_mu_);
    for (auto it = frame_ws_workers_.begin(); it != frame_ws_workers_.end();) {
      if (it->done->load()) {
        if (it->thread.joinable())
          it->thread.join();
        it = frame_ws_workers_.erase(it);
      } else {
        ++it;
      }
    }
    frame_ws_workers_.push_back(FrameWsWorker{
        std::thread([this, fd, done] {
          frame_ws_stream(fd);
          ::close(fd);
          done->store(true);
        }),
        done});
  }

  void join_frame_ws_workers() {
    std::vector<FrameWsWorker> workers;
    {
      std::lock_guard<std::mutex> lock(frame_ws_mu_);
      workers.swap(frame_ws_workers_);
    }
    for (FrameWsWorker& worker : workers)
      if (worker.thread.joinable())
        worker.thread.join();
  }

  bool handle_frame_client(int fd) {
    std::string request;
    char buf[2048];
    while (request.size() < 16384 &&
           request.find("\r\n\r\n") == std::string::npos) {
      const ssize_t got = ::recv(fd, buf, sizeof(buf), 0);
      if (got <= 0)
        return false;
      request.append(buf, static_cast<std::size_t>(got));
    }
    const std::size_t line_end = request.find("\r\n");
    if (line_end == std::string::npos) {
      send_http_text(fd, "400 Bad Request", "bad request\n");
      return false;
    }
    std::istringstream line_stream(request.substr(0, line_end));
    std::string method, target, http_version;
    if (!(line_stream >> method >> target >> http_version)) {
      send_http_text(fd, "400 Bad Request", "bad request\n");
      return false;
    }
    if (method != "GET") {
      send_http_text(fd, "405 Method Not Allowed", "only GET is supported\n");
      return false;
    }
    const std::size_t question = target.find('?');
    const std::string path = target.substr(0, question);
    const std::string query =
        question == std::string::npos ? std::string() : target.substr(question + 1);

    if (path == "/frame.ws") {
      const std::string key = header_value(request, "sec-websocket-key");
      if (key.empty()) {
        send_http_text(fd, "426 Upgrade Required",
                       "websocket upgrade required\n");
        return false;
      }
      unsigned char digest[EVP_MAX_MD_SIZE];
      unsigned int digest_len = 0;
      const std::string source =
          key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
      EVP_Digest(source.data(), source.size(), digest, &digest_len,
                 EVP_sha1(), nullptr);
      std::string accept(4 * ((digest_len + 2) / 3), '\0');
      const int accept_len = EVP_EncodeBlock(
          reinterpret_cast<unsigned char*>(accept.data()), digest,
          digest_len);
      accept.resize(static_cast<std::size_t>(accept_len));
      const std::string response =
          "HTTP/1.1 101 Switching Protocols\r\n"
          "Upgrade: websocket\r\n"
          "Connection: Upgrade\r\n"
          "Sec-WebSocket-Accept: " +
          accept + "\r\n\r\n";
      if (!plain_send_all(fd, response.data(), response.size()))
        return false;
      start_frame_ws(fd);
      return true; // fd 交给推送线程，由它负责关闭
    }
    if (path == "/" || path == "/index.html") {
      const std::string html = frame_html();
      const auto body = std::span<const std::uint8_t>(
          reinterpret_cast<const std::uint8_t*>(html.data()), html.size());
      send_http_response(fd, "200 OK", "text/html; charset=utf-8", body, 0);
      return false;
    }
    if (path == "/frame.bmp") {
      std::uint64_t version = 0;
      const std::vector<std::uint8_t> bmp = frame_bmp(query_scale(query), version);
      if (bmp.empty()) {
        send_http_text(fd, "413 Payload Too Large", "frame too large\n");
        return false;
      }
      send_http_response(fd, "200 OK", "image/bmp", bmp, version);
      return false;
    }
    if (path == "/frame.raw") {
      std::uint64_t want = 0;
      std::uint64_t current = 0;
      {
        std::lock_guard<std::mutex> lock(mu_);
        current = public_version_;
      }
      if (query_u64(query, "v", want) && want == current) {
        send_http_response(fd, "304 Not Modified", std::string(), {}, current);
        return false;
      }
      std::uint32_t w = 0;
      std::uint32_t h = 0;
      std::uint64_t version = 0;
      const std::vector<std::uint8_t> raw = frame_raw(w, h, version);
      if (raw.empty()) {
        send_http_text(fd, "503 Service Unavailable", "frame unavailable\n");
        return false;
      }
      const std::string extra = "X-Board-Width: " + std::to_string(w) +
                                "\r\nX-Board-Height: " +
                                std::to_string(h) + "\r\n";
      send_http_response(fd, "200 OK", "application/octet-stream", raw, version,
                         extra);
      return false;
    }
    if (path == "/favicon.ico") {
      send_http_text(fd, "204 No Content", "");
      return false;
    }
    send_http_text(fd, "404 Not Found", "not found\n");
    return false;
  }

  void run_frame_server() {
    while (!stop_.load() && !has_error()) {
      pollfd pfd{frame_listen_fd_, POLLIN, 0};
      const int ready = ::poll(&pfd, 1, 50);
      if (ready < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      if (ready == 0)
        continue;
      const int fd = ::accept(frame_listen_fd_, nullptr, nullptr);
      if (fd < 0) {
        if (errno == EINTR)
          continue;
        if (stop_.load())
          break;
        continue;
      }
      bool keep_open = false;
      if (set_timeout(fd, 2, 0))
        keep_open = handle_frame_client(fd);
      if (!keep_open)
        ::close(fd);
    }
  }

  // ---------- WebSocket / TLS ----------

  struct ConnState {
    std::vector<std::uint8_t> pre;
    std::size_t pre_pos = 0;
    bool peer_closed = false;
  };

  static bool set_timeout(int fd, int seconds, int usec) {
    timeval tv{seconds, usec};
    return ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
           ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
  }

  bool ssl_write_all(SSL* ssl, const std::uint8_t* data, std::size_t size) {
    while (size > 0) {
      const int chunk = static_cast<int>(std::min<std::size_t>(size, 1 << 20));
      const int wrote = SSL_write(ssl, data, chunk);
      if (wrote > 0) {
        data += wrote;
        size -= static_cast<std::size_t>(wrote);
        continue;
      }
      const int error = SSL_get_error(ssl, wrote);
      if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) {
        if (stop_.load())
          return false;
        continue;
      }
      return false;
    }
    return true;
  }

  bool ssl_send_http(SSL* ssl, const std::string& status,
                     const std::string& content_type,
                     const std::string& body) {
    std::string head = "HTTP/1.1 " + status + "\r\n";
    head += "Content-Type: " + content_type + "\r\n";
    head += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    head += "Connection: close\r\n\r\n";
    if (!ssl_write_all(ssl, reinterpret_cast<const std::uint8_t*>(head.data()),
                       head.size()))
      return false;
    if (!body.empty())
      return ssl_write_all(ssl,
                           reinterpret_cast<const std::uint8_t*>(body.data()),
                           body.size());
    return true;
  }

  static std::string random_hex(std::size_t bytes) {
    static thread_local std::mt19937_64 rng{std::random_device{}()};
    static const char* hex = "0123456789abcdef";
    std::uniform_int_distribution<int> dist(0, 255);
    std::string out;
    out.resize(bytes * 2);
    for (std::size_t i = 0; i < bytes; ++i) {
      const int v = dist(rng);
      out[i * 2] = hex[(v >> 4) & 0xF];
      out[i * 2 + 1] = hex[v & 0xF];
    }
    return out;
  }

  bool send_frame(SSL* ssl, std::uint8_t op,
                  std::span<const std::uint8_t> data) {
    std::vector<std::uint8_t> frame;
    frame.reserve(data.size() + 10);
    frame.push_back(static_cast<std::uint8_t>(0x80 | op));
    if (data.size() < 126) {
      frame.push_back(static_cast<std::uint8_t>(data.size()));
    } else if (data.size() <= 65535) {
      frame.push_back(126);
      frame.push_back(static_cast<std::uint8_t>(data.size() >> 8));
      frame.push_back(static_cast<std::uint8_t>(data.size()));
    } else {
      frame.push_back(127);
      const std::uint64_t size = data.size();
      for (int i = 7; i >= 0; --i)
        frame.push_back(static_cast<std::uint8_t>(size >> (8 * i)));
    }
    frame.insert(frame.end(), data.begin(), data.end());
    return ssl_write_all(ssl, frame.data(), frame.size());
  }

  bool send_close(SSL* ssl, std::uint16_t code) {
    const std::uint8_t payload[2] = {
        static_cast<std::uint8_t>(code >> 8),
        static_cast<std::uint8_t>(code & 255),
    };
    return send_frame(ssl, 8, payload);
  }

  bool read_exact(SSL* ssl, ConnState& state, std::uint8_t* dst,
                  std::size_t size) {
    while (size > 0) {
      if (state.pre_pos < state.pre.size()) {
        const std::size_t take =
            std::min(size, state.pre.size() - state.pre_pos);
        std::memcpy(dst, state.pre.data() + state.pre_pos, take);
        state.pre_pos += take;
        dst += take;
        size -= take;
        continue;
      }
      if (stop_.load())
        return false;
      const int got = SSL_read(ssl, dst, static_cast<int>(size));
      if (got > 0) {
        dst += got;
        size -= static_cast<std::size_t>(got);
        continue;
      }
      const int error = SSL_get_error(ssl, got);
      if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
        continue;
      if (error == SSL_ERROR_ZERO_RETURN ||
          (error == SSL_ERROR_SYSCALL && got == 0))
        state.peer_closed = true;
      return false;
    }
    return true;
  }

  // 返回 1=收到 Binary，0=暂无完整帧/停止/有公共更新待推，-1=错误，2=Close。
  // wake_fd >= 0 时同时等待公共流唤醒管道：一有版本变化就立刻返回 0，
  // 让调用方马上推送 PUBLIC，而不是等 50ms 轮询超时。
  int read_frame(SSL* ssl, ConnState& state,
                 std::vector<std::uint8_t>& message, int wake_fd = -1) {
    if (state.pre_pos >= state.pre.size()) {
      const int fd = SSL_get_fd(ssl);
      if (SSL_pending(ssl) <= 0) {
        pollfd pfds[2] = {{fd, POLLIN, 0}, {wake_fd, POLLIN, 0}};
        const nfds_t count = wake_fd >= 0 ? 2 : 1;
        int ready = 0;
        do {
          ready = ::poll(pfds, count, 50);
        } while (ready < 0 && errno == EINTR && !stop_.load());
        if (ready < 0)
          return -1;
        if (ready == 0)
          return 0;
        if (wake_fd >= 0 && pfds[1].revents != 0) {
          drain_public_wake();
          return 0;
        }
      }
    }

    std::uint8_t head[2];
    if (!read_exact(ssl, state, head, 2))
      return stop_.load() ? 0 : -1;
    const bool fin = (head[0] & 0x80) != 0;
    const std::uint8_t op = head[0] & 0x0f;
    if (head[0] & 0x70)
      return -1;
    const bool masked = (head[1] & 0x80) != 0;
    std::uint64_t size = head[1] & 0x7f;
    if (!masked)
      return -1;
    if (size == 126) {
      std::uint8_t ext[2];
      if (!read_exact(ssl, state, ext, 2))
        return -1;
      size = (static_cast<std::uint64_t>(ext[0]) << 8) | ext[1];
    } else if (size == 127) {
      std::uint8_t ext[8];
      if (!read_exact(ssl, state, ext, 8))
        return -1;
      if (ext[0] & 0x80)
        return -1;
      size = 0;
      for (std::uint8_t byte : ext)
        size = (size << 8) | byte;
    }
    if ((op & 8) && (!fin || size > 125))
      return -1;
    if (size > (2u << 20))
      return -1;

    std::uint8_t mask[4];
    if (!read_exact(ssl, state, mask, 4))
      return -1;
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    if (size > 0 && !read_exact(ssl, state, data.data(), data.size()))
      return -1;
    for (std::size_t i = 0; i < data.size(); ++i)
      data[i] ^= mask[i & 3];

    if (op == 0 || op == 1 || op == 3 || op > 10)
      return -1;
    if (op == 8)
      return 2;
    if (op == 9) {
      if (!send_frame(ssl, 10, data))
        return -1;
      return 0;
    }
    if (op == 10)
      return 0;
    if (op != 2)
      return -1;
    message = std::move(data);
    return 1;
  }

  static std::string header_value(const std::string& header,
                                  const std::string& name) {
    const std::string wanted = lower(name) + ":";
    std::size_t pos = 0;
    while (pos < header.size()) {
      const std::size_t end = header.find("\r\n", pos);
      const std::string line =
          header.substr(pos, end == std::string::npos ? std::string::npos
                                                      : end - pos);
      if (lower(line).rfind(wanted, 0) == 0)
        return trim(line.substr(wanted.size()));
      if (end == std::string::npos)
        break;
      pos = end + 2;
    }
    return {};
  }

  struct RequestTarget {
    bool public_stream = false;
    std::uint64_t since = 0;
  };

  static RequestTarget parse_target(const std::string& header) {
    RequestTarget out;
    const std::size_t line_end = header.find("\r\n");
    const std::string line =
        header.substr(0, line_end == std::string::npos ? header.size()
                                                       : line_end);
    const std::size_t first = line.find(' ');
    if (first == std::string::npos)
      return out;
    const std::size_t second = line.find(' ', first + 1);
    if (second == std::string::npos)
      return out;
    const std::string path = line.substr(first + 1, second - first - 1);
    const std::size_t question = path.find('?');
    if (question == std::string::npos)
      return out;
    const std::string query = path.substr(question + 1);
    std::size_t pos = 0;
    while (pos < query.size()) {
      const std::size_t amp = query.find('&', pos);
      const std::string pair =
          query.substr(pos, amp == std::string::npos ? std::string::npos
                                                    : amp - pos);
      const std::size_t eq = pair.find('=');
      if (eq != std::string::npos) {
        const std::string key = pair.substr(0, eq);
        const std::string value = pair.substr(eq + 1);
        if (key == "public" && value == "1") {
          out.public_stream = true;
        } else if (key == "since") {
          char* end = nullptr;
          errno = 0;
          const unsigned long long parsed =
              std::strtoull(value.c_str(), &end, 10);
          if (errno == 0 && end != value.c_str() && *end == '\0')
            out.since = static_cast<std::uint64_t>(parsed);
        }
      }
      if (amp == std::string::npos)
        break;
      pos = amp + 1;
    }
    return out;
  }

  bool send_rules(SSL* ssl) {
    const auto payload = encode_rules();
    const auto wire = protocol::zstd_encode(payload);
    return send_frame(ssl, 2, wire);
  }

  bool serve_public(SSL* ssl, ConnState& state, std::uint64_t& cursor) {
    while (!stop_.load()) {
      std::vector<std::uint8_t> wire;
      const int status =
          read_frame(ssl, state, wire, public_wake_[0]);
      if (status == 2)
        return true;
      if (status < 0) {
        if (!stop_.load() && !state.peer_closed) {
          std::lock_guard<std::mutex> lock(mu_);
          set_error_locked("public WebSocket frame error");
        }
        return false;
      }
      if (status == 1) {
        // 公共连接只读；BATCH 走工作连接。
        send_close(ssl, 4000);
        return false;
      }
      const PublicSend sent = send_public_updates(ssl, cursor);
      if (sent == PublicSend::Error)
        return false;
      if (sent == PublicSend::NeedSnapshot && !send_snapshot(ssl, cursor))
        return false;
    }
    return true;
  }

  bool serve_work(SSL* ssl, ConnState& state) {
    if (config_.work_close_code != 0) {
      send_close(ssl, config_.work_close_code);
      // 等客户端读走 close 并回 close（或短暂超时），别立刻关连接把关闭码
      // 变成纯 TLS 断开；真实服务端也会等 close 握手。
      for (int i = 0; i < 40 && !stop_.load(); ++i) {
        std::vector<std::uint8_t> wire;
        const int status = read_frame(ssl, state, wire);
        if (status == 2 || status < 0)
          break;
      }
      return false;
    }
    while (!stop_.load()) {
      std::vector<std::uint8_t> wire;
      const int status = read_frame(ssl, state, wire);
      if (status == 0)
        continue;
      if (status == 2)
        return true;
      if (status < 0) {
        if (!stop_.load() && !state.peer_closed) {
          std::lock_guard<std::mutex> lock(mu_);
          set_error_locked("WebSocket frame error");
        }
        return false;
      }

      std::vector<std::uint8_t> payload;
      try {
        payload = protocol::zstd_decode_one(wire);
      } catch (const std::exception& error) {
        std::lock_guard<std::mutex> lock(mu_);
        set_error_locked(std::string("zstd decode: ") + error.what());
        send_close(ssl, 4000);
        return false;
      }
      if (payload.size() > (1u << 20)) {
        std::lock_guard<std::mutex> lock(mu_);
        set_error_locked("BATCH payload exceeds 1 MiB");
        send_close(ssl, 4002);
        return false;
      }

      TickEvent event;
      std::string error;
      if (!process_batch(payload, event, error)) {
        std::lock_guard<std::mutex> lock(mu_);
        set_error_locked("BATCH: " + error);
        send_close(ssl, 4000);
        return false;
      }
      if (!event.results.empty()) {
        const auto tick_payload = encode_tick(event);
        const auto tick_wire = protocol::zstd_encode(tick_payload);
        if (!send_frame(ssl, 2, tick_wire)) {
          std::lock_guard<std::mutex> lock(mu_);
          set_error_locked("failed to send TICK");
          return false;
        }
        std::lock_guard<std::mutex> lock(mu_);
        emit_trace_locked(
            TraceKind::TickSent, 0, 0, 0, 0, 0, 0, event.tick,
            static_cast<std::uint32_t>(event.results.size()),
            static_cast<std::uint32_t>(event.brushes.size()));
      }
    }
    return true;
  }

  void serve_client(int fd,
                   const std::shared_ptr<std::atomic<bool>>& done) {
    SSL* ssl = nullptr;
    ConnState state;
    std::string close_detail = "client closed";
    active_connections_.fetch_add(1);
    {
      std::lock_guard<std::mutex> lock(mu_);
      ++connections_;
      emit_trace_locked(TraceKind::ClientConnect, 0, 0, 0, 0, 0, 0, tick_,
                        0, 0, "TLS/WebSocket client accepted");
    }
    auto finish = [&]() {
      if (ssl) {
        SSL_shutdown(ssl);
        SSL_free(ssl);
        ssl = nullptr;
      }
      {
        std::lock_guard<std::mutex> lock(conns_mu_);
        client_fds_.erase(fd);
      }
      ::close(fd);
      active_connections_.fetch_sub(1);
      std::lock_guard<std::mutex> lock(mu_);
      emit_trace_locked(TraceKind::ClientDisconnect, 0, 0, 0, 0, 0, 0, tick_,
                        0, 0, close_detail);
      done->store(true);
    };

    if (!set_timeout(fd, 5, 0)) {
      {
        std::lock_guard<std::mutex> lock(mu_);
        set_error_locked("setsockopt timeout failed");
      }
      return finish();
    }

    ssl = SSL_new(context_);
    if (!ssl)
      return finish();
    SSL_set_fd(ssl, fd);
    if (SSL_accept(ssl) != 1) {
      if (!stop_.load()) {
        std::lock_guard<std::mutex> lock(mu_);
        set_error_locked("TLS accept: " + ssl_error_text());
      }
      return finish();
    }
    set_timeout(fd, 0, 200000);

    std::vector<std::uint8_t> raw;
    std::size_t header_end = std::string::npos;
    while (header_end == std::string::npos && !stop_.load()) {
      std::uint8_t buf[2048];
      const int got = SSL_read(ssl, buf, sizeof(buf));
      if (got > 0) {
        raw.insert(raw.end(), buf, buf + got);
        const std::string text(raw.begin(), raw.end());
        header_end = text.find("\r\n\r\n");
        if (raw.size() > 16384)
          break;
        continue;
      }
      const int error = SSL_get_error(ssl, got);
      if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
        continue;
      break;
    }
    if (header_end == std::string::npos) {
      if (!stop_.load()) {
        std::lock_guard<std::mutex> lock(mu_);
        set_error_locked("HTTP upgrade header not received");
      }
      return finish();
    }

    const std::string header(raw.begin(), raw.begin() + header_end + 4);
    state.pre.assign(raw.begin() + header_end + 4, raw.end());
    const RequestTarget target = parse_target(header);
    close_detail = target.public_stream ? "public client closed"
                                        : "work client closed";
    // Serve simple API routes for fake server compatibility
    std::size_t first_lf = header.find("\r\n");
    std::string first_line = (first_lf != std::string::npos) ? header.substr(0, first_lf) : "";
    if (first_line.find("/api/meta") != std::string::npos) {
      const std::string body =
          "{\"board\":{\"width\":" + std::to_string(config_.width) +
          ",\"height\":" + std::to_string(config_.height) +
          "},\"rules\":{\"cooldown_base_us\":" +
          std::to_string(config_.cooldown_base) +
          ",\"cooldown_per_px_us\":" +
          std::to_string(config_.cooldown_per_px) +
          ",\"sonar_radius_px\":" + std::to_string(config_.radius) +
          ",\"limits\":{\"max_slots\":" +
          std::to_string(config_.max_slots) +
          "}}}";
      ssl_send_http(ssl, "200 OK", "application/json", body);
      return finish();
    }
    if (first_line.find("/api/paint-token") != std::string::npos) {
      const std::string body =
          "{\"paint_token\":\"" + random_hex(16) + "\"}";
      ssl_send_http(ssl, "200 OK", "application/json", body);
      return finish();
    }

    const std::string key = header_value(header, "sec-websocket-key");
    if (key.empty()) {
      std::lock_guard<std::mutex> lock(mu_);
      set_error_locked("missing Sec-WebSocket-Key");
      return finish();
    }

    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_len = 0;
    const std::string source =
        key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    EVP_Digest(source.data(), source.size(), digest, &digest_len, EVP_sha1(),
               nullptr);
    std::string accept(4 * ((digest_len + 2) / 3), '\0');
    const int accept_len = EVP_EncodeBlock(
        reinterpret_cast<unsigned char*>(accept.data()), digest, digest_len);
    accept.resize(static_cast<std::size_t>(accept_len));

    const std::string response =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " +
        accept + "\r\n\r\n";
    if (!ssl_write_all(ssl, reinterpret_cast<const std::uint8_t*>(response.data()),
                       response.size()) ||
        !send_rules(ssl)) {
      {
        std::lock_guard<std::mutex> lock(mu_);
        set_error_locked("failed to send WebSocket upgrade/RULES");
      }
      return finish();
    }
    {
      std::lock_guard<std::mutex> lock(mu_);
      emit_trace_locked(TraceKind::Rules, 0, 0, 0, 0, 0, 0, tick_,
                        config_.width, config_.height,
                        target.public_stream ? "public=1" : "public=0");
    }

    if (target.public_stream) {
      std::uint64_t cursor = 0;
      bool caught_up = false;
      if (target.since != 0 && can_catch_up(target.since)) {
        cursor = target.since;
        const PublicSend sent = send_public_updates(ssl, cursor);
        if (sent == PublicSend::Error) {
          std::lock_guard<std::mutex> lock(mu_);
          set_error_locked("failed to send PUBLIC catch-up");
          return finish();
        }
        if (sent == PublicSend::NeedSnapshot) {
          if (!send_snapshot(ssl, cursor)) {
            std::lock_guard<std::mutex> lock(mu_);
            set_error_locked("failed to send SNAPSHOT");
            return finish();
          }
        }
        caught_up = true;
      }
      if (!caught_up && !send_snapshot(ssl, cursor)) {
        std::lock_guard<std::mutex> lock(mu_);
        set_error_locked("failed to send SNAPSHOT");
        return finish();
      }
      serve_public(ssl, state, cursor);
    } else {
      serve_work(ssl, state);
    }
    finish();
  }

  void start_client(int fd) {
    std::lock_guard<std::mutex> lock(conns_mu_);
    if (stop_.load()) {
      ::close(fd);
      return;
    }
    // 回收已经结束的连接线程，避免长跑/反复重连时 thread 对象无限累积。
    for (auto it = client_threads_.begin(); it != client_threads_.end();) {
      if (it->done->load()) {
        if (it->thread.joinable())
          it->thread.join();
        it = client_threads_.erase(it);
      } else {
        ++it;
      }
    }
    client_fds_.insert(fd);
    auto done = std::make_shared<std::atomic<bool>>(false);
    ClientWorker worker;
    worker.done = done;
    worker.thread = std::thread([this, fd, done] { serve_client(fd, done); });
    client_threads_.push_back(std::move(worker));
  }

  void run() {
    while (!stop_.load() && !has_error()) {
      pollfd pfd{listen_fd_, POLLIN, 0};
      const int ready = ::poll(&pfd, 1, 50);
      if (ready < 0) {
        if (errno == EINTR)
          continue;
        std::lock_guard<std::mutex> lock(mu_);
        set_error_locked("listen poll failed");
        break;
      }
      if (ready == 0)
        continue;
      const int fd = ::accept(listen_fd_, nullptr, nullptr);
      if (fd < 0)
        continue;
      start_client(fd);
    }
  }

  FakeServerConfig config_;
  mutable std::mutex mu_;
  std::vector<Binding> slots_;
  std::map<Token, SlotId> token_slot_;
  std::map<std::uint64_t, Brush> brush_by_uid_;
  std::vector<std::uint32_t> canvas_;
  std::vector<std::uint32_t> l1_;
  std::vector<std::uint32_t> l2_;
  std::uint64_t public_version_ = 0;
  std::deque<PublicChange> public_changes_;
  std::string error_;

  std::uint64_t bind_ok_ = 0;
  std::uint64_t ok_paints_ = 0;
  std::uint64_t cooling_ = 0;
  std::uint64_t invalid_paints_ = 0;
  std::uint64_t batches_ = 0;
  std::uint64_t ticks_ = 0;
  std::uint64_t tick_ = 0;
  std::uint64_t connections_ = 0;

  static constexpr std::size_t kRecentTraceLimit = 512;
  static constexpr std::size_t kPublicLogLimit = 65536;
  std::deque<TraceEvent> recent_;
  std::ofstream trace_file_;

  std::uint64_t base_us_ = 0;
  std::chrono::steady_clock::time_point base_mono_{};

  std::atomic<bool> stop_{false};
  std::atomic<int> active_connections_{0};
  int listen_fd_ = -1;
  std::uint16_t port_ = 0;
  SSL_CTX* context_ = nullptr;
  std::thread thread_;
  struct FrameWsWorker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };

  std::condition_variable frame_cv_; // 画布版本变化时唤醒网页推送线程
  std::mutex frame_ws_mu_;
  std::vector<FrameWsWorker> frame_ws_workers_;

  int frame_listen_fd_ = -1;
  std::uint16_t frame_port_ = 0;
  std::thread frame_thread_;
  int public_wake_[2] = {-1, -1};

  struct ClientWorker {
    std::thread thread;
    std::shared_ptr<std::atomic<bool>> done;
  };

  std::mutex conns_mu_;
  std::set<int> client_fds_;
  std::vector<ClientWorker> client_threads_;
};
} // namespace paintboard::dev
