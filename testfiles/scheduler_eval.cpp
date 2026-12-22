// 调度器策略测评程序（离线、进程内模拟服务端）。
//
// 复用真实客户端栈：WorkConnection(ITransport) + Board + TokenPainter +
// SchedulerDeps，被测调度器全部来自生产端 src/scheduler/（classic / newsch1122
// 与 naive / ref-py / ref-go / full-go / chaos-guard 系列共用同一份实现，
// 生产端用 --scheduler 选择）；服务端是进程内模拟器（严格按协议编码
// RULES/TICK、按 uid 冷却、声呐菱形反馈、可注入竞争者覆盖），不经过
// TLS/socket，因此不依赖证书和外部进程。
//
// 三个场景（均先绑定全部 token）：
//   fill   空画布铺满合成/图片目标；测首轮覆盖耗时、吞吐、冷却率、空转重绘。
//   attack 铺满后在窗口内按固定速率持续随机覆盖 known 像素；测修复延迟分布、
//          脏像素面积/峰值/残留、声呐覆盖率。
//   burst  铺满后每 period 一次性覆盖 burst_size 个像素（模拟刷白爆发）；
//          测每次爆发的恢复时间、修复延迟分布与残留。
//
// 时间加速：冷却、调度器循环间隔按 --scale 等比缩小（默认 0.05 = 20 倍速），
// 所有耗时都换算回等效毫秒（与线上参数同尺度）；--scale 1 即真实时间。
// 这使同一组参数下的调度器/槽位分配可以在几秒内重复对比。
//
// 构建：make scheduler-eval
// 运行：./scheduler-eval --help

#include "paintboard/board.hpp"
#include "paintboard/config.hpp"
#include "paintboard/paint_queue.hpp"
#include "paintboard/painter.hpp"
#include "paintboard/scheduler.hpp"
#include "net/transport.hpp"
#include "net/work_connection.hpp"
#include "scheduler/classic_scheduler.hpp"
#include "scheduler/new_sch1122.hpp"
#include "scheduler/sonar_tiling.hpp"
#include "scheduler/target_builder.hpp"

// 调度器实现已迁入生产端 src/scheduler/，测评程序与生产共用同一份实现。
#include "scheduler/chaos_guard_scheduler.hpp"
#include "scheduler/full_go_scheduler.hpp"
#include "scheduler/naive_scheduler.hpp"
#include "scheduler/pool_scheduler_base.hpp"
#include "scheduler/ref_schedulers.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using namespace paintboard;
using Clock = std::chrono::steady_clock;

std::size_t pad4(std::size_t n) { return (n + 3) & ~std::size_t(3); }

void put16(std::vector<std::uint8_t>& out, std::size_t off, std::uint16_t v) {
  out[off] = static_cast<std::uint8_t>(v & 0xFF);
  out[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
}
void put32(std::vector<std::uint8_t>& out, std::size_t off, std::uint32_t v) {
  for (int i = 0; i < 4; ++i)
    out[off + static_cast<std::size_t>(i)] =
        static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
}
void put64(std::vector<std::uint8_t>& out, std::size_t off, std::uint64_t v) {
  for (int i = 0; i < 8; ++i)
    out[off + static_cast<std::size_t>(i)] =
        static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
}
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

std::uint32_t manhattan(std::uint32_t a, std::uint32_t b, std::uint32_t w) {
  if (w == 0) return 0;
  const std::uint32_t ax = a % w, ay = a / w;
  const std::uint32_t bx = b % w, by = b / w;
  return (ax > bx ? ax - bx : bx - ax) + (ay > by ? ay - by : by - ay);
}

std::uint32_t color_diff(std::uint32_t a, std::uint32_t b) {
  const std::int32_t ar = a & 255, ag = (a >> 8) & 255, ab = (a >> 16) & 255;
  const std::int32_t br = b & 255, bg = (b >> 8) & 255, bb = (b >> 16) & 255;
  return static_cast<std::uint32_t>(
      std::abs(ar - br) + std::abs(ag - bg) + std::abs(ab - bb));
}

std::uint64_t uid_for(const Token& token) {
  std::uint64_t hash = 1469598103934665603ull;
  for (std::uint8_t byte : token) {
    hash ^= byte;
    hash *= 1099511628211ull;
  }
  return hash == 0 ? 1 : hash;
}

// 与目标色差异足够大的破坏色，保证声呐 damaged 阈值能识别。
std::uint32_t wrong_color_for(std::uint32_t target) {
  static const std::uint32_t kCandidates[] = {
      0xFFFFFFFFu, 0xFF000000u, 0xFF0000FFu, 0xFF00FF00u,
      0xFFFF0000u, 0xFF00FFFFu, 0xFFFFFF00u, 0xFFFF00FFu};
  for (std::uint32_t c : kCandidates)
    if (color_diff(c, target) > 128) return c;
  return 0xFF000000u;
}

struct EvalArgs {
  std::vector<std::string> schedulers{"classic", "newsch1122"};
  std::vector<std::string> scenarios{"fill", "attack", "burst"};
  std::uint32_t width = 32, height = 24;
  std::string image;
  std::uint32_t paint_slots = 16;
  std::uint32_t repair_slots = 20;
  std::uint32_t sonar_slots = 4;
  double scale = 0.05;
  std::uint64_t fill_limit_ms = 180000;
  std::uint64_t attack_ms = 60000;
  std::uint64_t burst_ms = 60000;
  std::uint64_t collapse_ms = 120000; // collapse 重创恢复窗口
  double corrupt_rate = 10.0; // 像素 / 等效秒
  std::uint64_t burst_period_ms = 20000;
  std::uint32_t burst_size = 30;
  std::uint32_t hotspot_side = 10; // hotspot 场景：局部方块边长
  double wipe_frac = 0.25;         // wipe 场景：每次被覆盖的 known 像素比例
  double collapse_frac = 0.45;     // collapse 场景：一次性覆盖的 known 像素比例
  // collapse 场景：重创后基础设施受限（更少 paint/repair/sonar 槽），
  // 用于检验阈值恢复/全铺满策略；其它场景仍用 paint_slots/repair_slots/sonar_slots。
  std::uint32_t collapse_paint_slots = 8;
  std::uint32_t collapse_repair_slots = 8;
  std::uint32_t collapse_sonar_slots = 4;
  std::uint64_t seed = 20261217;
  std::uint32_t paint_ms = 250;
  std::uint32_t repair_ms = 500;
  std::uint32_t sonar_ms = 800;
  std::uint64_t repair_verify_ms = 60000;
  std::uint32_t repair_thresh = 96;
  bool verbose = false;
  std::string csv_path;
};

struct SimTarget {
  std::uint32_t W = 0, H = 0;
  std::vector<std::uint32_t> pix;
  std::vector<std::uint8_t> known;
  std::vector<std::uint32_t> known_idx;
};

struct Counters {
  std::uint64_t ok = 0;
  std::uint64_t cooling = 0;
  std::uint64_t invalid = 0;
  std::uint64_t noop = 0;
  std::uint64_t hop_sum = 0;
  std::uint64_t hop_count = 0;
};

struct WindowMetrics {
  std::uint64_t corruptions = 0;
  double dirty_area_sim_us = 0.0;
  std::uint64_t max_dirty = 0;
  std::uint64_t final_dirty = 0;
  std::vector<double> repair_latency_sim_us;
};

// 进程内服务端：实现 2027 协议的 RULES/TICK 子集，直接暴露给 ITransport，
// 不压缩、不走网络。只保留工作连接相关逻辑（绑定/冷却/声呐/画笔）。
class SimServer {
 public:
  SimServer(SimTarget target, Rules rules, double scale)
      : target_(std::move(target)), rules_(rules), scale_(scale) {
    const std::size_t n = static_cast<std::size_t>(target_.W) * target_.H;
    canvas_.assign(n, 0);
    corrupt_since_.assign(n, 0);
    wrong_count_ = target_.known_idx.size();
    slots_.assign(std::max<std::uint32_t>(1, rules_.max_slots), Binding{});
    base_mono_ = Clock::now();
    base_us_ = 1000000000ull;
    last_account_sim_us_ = 0.0;
  }

  // ---- 时间 ----
  double sim_now_us() const {
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        Clock::now() - base_mono_);
    return static_cast<double>(elapsed.count()) / scale_;
  }
  std::uint64_t real_now_us() const {
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        Clock::now() - base_mono_);
    return base_us_ + static_cast<std::uint64_t>(elapsed.count());
  }
  Tick tick_now() {
    const Tick raw =
        static_cast<Tick>(sim_now_us() * static_cast<double>(rules_.tps) / 1e6);
    if (raw > last_tick_) last_tick_ = raw;
    return last_tick_;
  }

  // ---- 状态查询 ----
  std::uint64_t wrong_count() const { return wrong_count_; }
  bool all_correct() const { return wrong_count_ == 0; }
  std::size_t known_count() const { return target_.known_idx.size(); }
  const Counters& counters() const { return counters_; }
  const std::vector<std::uint64_t>& ok_by_slot() const { return ok_by_slot_; }
  const WindowMetrics& window() const { return window_; }
  double first_complete_sim_us() const { return first_complete_sim_us_; }

  void begin_window() {
    account_to_now();
    window_ = WindowMetrics{};
    window_.max_dirty = wrong_count_;
    window_.final_dirty = wrong_count_;
    last_account_sim_us_ = sim_now_us();
  }
  void end_window() {
    account_to_now();
    window_.final_dirty = wrong_count_;
  }

  // 竞争者覆盖：把 known 像素改成与目标色差异很大的颜色。
  void corrupt(std::uint32_t idx) {
    if (idx >= canvas_.size() || !target_.known[idx]) return;
    const std::uint32_t target_color = target_.pix[idx];
    const std::uint32_t color = wrong_color_for(target_color);
    if (canvas_[idx] == target_color) {
      account_to_now();
      canvas_[idx] = color;
      ++wrong_count_;
      corrupt_since_[idx] = static_cast<std::uint64_t>(sim_now_us());
      ++window_.corruptions;
      if (wrong_count_ > window_.max_dirty) window_.max_dirty = wrong_count_;
    } else {
      canvas_[idx] = color;
    }
  }

  // ---- 协议：RULES / BATCH→TICK ----
  std::vector<std::uint8_t> rules_payload() const {
    std::vector<std::uint8_t> out(96, 0);
    out[0] = 0x84;
    out[1] = 1;
    put16(out, 2, 0x20);
    put16(out, 4, static_cast<std::uint16_t>(rules_.width));
    put16(out, 6, static_cast<std::uint16_t>(rules_.height));
    put16(out, 8, rules_.radius);
    put32(out, 12, static_cast<std::uint32_t>(rules_.tps));
    put64(out, 16, rules_.cooldown_base);
    put64(out, 24, rules_.cooldown_per_px);
    put64(out, 32, 0);
    put64(out, 40, 50);
    put32(out, 64, rules_.max_slots);
    put32(out, 68, 1u << 20);
    put32(out, 72, 128);
    put32(out, 76, 128);
    put32(out, 80, 1u << 20);
    put32(out, 84, 1u << 20);
    put64(out, 88, real_now_us());
    return out;
  }

  bool process_batch(std::span<const std::uint8_t> payload,
                     std::vector<std::uint8_t>& tick_out) {
    if (payload.size() < 16 || payload[0] != 0x01 || payload[1] != 1)
      return false;
    const std::uint32_t nb = rd32(payload, 4);
    const std::uint32_t np = rd32(payload, 8);
    const std::size_t slot_end = 16 + 2 * static_cast<std::size_t>(nb);
    const std::size_t token_start = pad4(slot_end);
    const std::size_t token_end = token_start + 16 * static_cast<std::size_t>(nb);
    const std::size_t paint_slot_end =
        token_end + 2 * static_cast<std::size_t>(np);
    const std::size_t idx_start = pad4(paint_slot_end);
    const std::size_t idx_end = idx_start + 4 * static_cast<std::size_t>(np);
    const std::size_t color_start = idx_end;
    const std::size_t color_end = color_start + 4 * static_cast<std::size_t>(np);
    if (color_end != payload.size()) return false;

    struct BindIn {
      SlotId slot;
      Token token;
    };
    struct PaintIn {
      SlotId slot;
      std::uint32_t idx;
      std::uint32_t color;
    };
    std::vector<BindIn> binds(nb);
    for (std::uint32_t i = 0; i < nb; ++i) {
      binds[i].slot = rd16(payload, 16 + 2 * static_cast<std::size_t>(i));
      if (binds[i].slot >= slots_.size()) return false;
      std::memcpy(binds[i].token.data(),
                  payload.data() + token_start + 16 * static_cast<std::size_t>(i),
                  16);
    }
    std::vector<PaintIn> paints(np);
    for (std::uint32_t i = 0; i < np; ++i) {
      paints[i].slot = rd16(payload, token_end + 2 * static_cast<std::size_t>(i));
      paints[i].idx = rd32(payload, idx_start + 4 * static_cast<std::size_t>(i));
      paints[i].color =
          rd32(payload, color_start + 4 * static_cast<std::size_t>(i));
      if (paints[i].slot >= slots_.size() || paints[i].idx >= canvas_.size())
        return false;
    }

    TickEvent event;
    event.tick = tick_now();
    std::vector<PaintResult> results;
    results.reserve(nb + np);

    for (const BindIn& bind : binds) {
      Binding& slot = slots_[bind.slot];
      slot.used = true;
      slot.token = bind.token;
      slot.uid = uid_for(bind.token);
      PaintResult r;
      r.status = PaintStatus::Ok;
      results.push_back(r);
    }

    std::vector<std::uint32_t> ok_indices;
    std::vector<SlotId> ok_slots;
    ok_indices.reserve(np);
    ok_slots.reserve(np);
    for (const PaintIn& paint : paints) {
      PaintResult result;
      const Binding& bind = slots_[paint.slot];
      if (!bind.used) {
        result.status = PaintStatus::SlotInvalid;
        ++counters_.invalid;
        results.push_back(result);
        continue;
      }
      Brush& brush = brush_by_uid_[bind.uid];
      const std::uint64_t now = real_now_us();
      bool cooling = false;
      if (brush.has) {
        const std::uint64_t dist =
            manhattan(brush.idx, paint.idx, rules_.width);
        const std::uint64_t ready =
            brush.t + rules_.cooldown_base + rules_.cooldown_per_px * dist;
        if (now < ready) {
          cooling = true;
          result.status = PaintStatus::Cooling;
          result.value = std::min<std::uint64_t>(ready - now, 0xFFFFFFFFu);
          ++counters_.cooling;
        }
      }
      if (cooling) {
        results.push_back(result);
        continue;
      }
      result.status = PaintStatus::Ok;
      ++counters_.ok;
      if (ok_by_slot_.size() < slots_.size()) ok_by_slot_.resize(slots_.size(), 0);
      ++ok_by_slot_[paint.slot];
      const std::uint32_t old = canvas_[paint.idx];
      if (old == paint.color) ++counters_.noop;
      if (brush.has) {
        counters_.hop_sum +=
            manhattan(brush.idx, paint.idx, rules_.width);
        ++counters_.hop_count;
      }
      const bool is_known = target_.known[paint.idx] != 0;
      const bool target_color =
          is_known && paint.color == target_.pix[paint.idx];
      if (target_color) {
        if (old != target_.pix[paint.idx]) {
          account_to_now();
          if (wrong_count_ > 0) --wrong_count_;
          if (corrupt_since_[paint.idx] != 0) {
            const double now_sim = sim_now_us();
            window_.repair_latency_sim_us.push_back(
                now_sim - static_cast<double>(corrupt_since_[paint.idx]));
            corrupt_since_[paint.idx] = 0;
          }
          if (wrong_count_ == 0 && first_complete_sim_us_ < 0)
            first_complete_sim_us_ = sim_now_us();
        }
      } else if (is_known && old == target_.pix[paint.idx]) {
        // 客户端写了非目标色（正常调度器不会出现）：按脏像素记账。
        account_to_now();
        ++wrong_count_;
        corrupt_since_[paint.idx] = static_cast<std::uint64_t>(sim_now_us());
      }
      canvas_[paint.idx] = paint.color;
      brush.has = true;
      brush.idx = paint.idx;
      brush.t = now;
      event.brushes.push_back(BrushUpdate{paint.slot, paint.idx, now});
      ok_indices.push_back(paint.idx);
      ok_slots.push_back(paint.slot);
      results.push_back(result);
    }

    event.results = std::move(results);
    event.sonar.radius = rules_.radius;
    event.sonar.tick = event.tick;
    event.sonar.center = ok_indices;
    const std::uint64_t cells =
        2ull * rules_.radius * rules_.radius + 2ull * rules_.radius + 1;
    event.sonar.color.reserve(ok_indices.size() * cells);
    for (std::uint32_t idx : ok_indices) {
      const std::int64_t cx = idx % rules_.width;
      const std::int64_t cy = idx / rules_.width;
      for (std::int64_t dy = -static_cast<std::int64_t>(rules_.radius);
           dy <= static_cast<std::int64_t>(rules_.radius); ++dy) {
        const std::int64_t span =
            static_cast<std::int64_t>(rules_.radius) - std::abs(dy);
        for (std::int64_t dx = -span; dx <= span; ++dx) {
          const std::int64_t x = cx + dx, y = cy + dy;
          if (x < 0 || y < 0 || x >= rules_.width || y >= rules_.height) {
            event.sonar.color.push_back(0);
          } else {
            event.sonar.color.push_back(
                canvas_[static_cast<std::size_t>(y) * rules_.width + x]);
          }
        }
      }
    }
    tick_out = encode_tick(event);
    return true;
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

  void account_to(double now_sim) {
    if (now_sim > last_account_sim_us_) {
      window_.dirty_area_sim_us +=
          static_cast<double>(wrong_count_) * (now_sim - last_account_sim_us_);
      last_account_sim_us_ = now_sim;
    }
  }
  void account_to_now() { account_to(sim_now_us()); }

  static std::vector<std::uint8_t> encode_tick(const TickEvent& event) {
    const std::uint64_t cells = 2ull * event.sonar.radius * event.sonar.radius +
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

  SimTarget target_;
  Rules rules_;
  double scale_;
  Clock::time_point base_mono_;
  std::uint64_t base_us_ = 0;
  Tick last_tick_ = 0;
  std::vector<std::uint32_t> canvas_;
  std::vector<Binding> slots_;
  std::map<std::uint64_t, Brush> brush_by_uid_;
  std::vector<std::uint64_t> corrupt_since_;
  std::uint64_t wrong_count_ = 0;
  double first_complete_sim_us_ = -1;
  double last_account_sim_us_ = 0;
  Counters counters_;
  std::vector<std::uint64_t> ok_by_slot_;
  WindowMetrics window_;
};

class SimTransport final : public ITransport {
 public:
  explicit SimTransport(SimServer& server) : server_(server) {}

  void connect(const std::string&) override {
    outbox_.clear();
    outbox_.push_back(server_.rules_payload());
  }
  void send(std::span<const std::uint8_t> payload) override {
    std::vector<std::uint8_t> tick;
    if (server_.process_batch(payload, tick))
      outbox_.push_back(std::move(tick));
  }
  std::optional<std::vector<std::uint8_t>> recv(
      std::chrono::milliseconds timeout) override {
    if (!outbox_.empty()) {
      auto out = std::move(outbox_.front());
      outbox_.pop_front();
      return out;
    }
    if (timeout.count() > 0)
      std::this_thread::sleep_for(timeout);
    return std::nullopt;
  }
  void close() override { outbox_.clear(); }

 private:
  SimServer& server_;
  std::deque<std::vector<std::uint8_t>> outbox_;
};

struct LatencySummary {
  std::size_t n = 0;
  double mean_ms = 0;
  double p95_ms = 0;
  double max_ms = 0;
};

LatencySummary summarize_latency(std::vector<double> samples_sim_us) {
  LatencySummary out;
  out.n = samples_sim_us.size();
  if (samples_sim_us.empty()) return out;
  double sum = 0;
  for (double v : samples_sim_us) sum += v;
  out.mean_ms = sum / static_cast<double>(samples_sim_us.size()) / 1000.0;
  std::sort(samples_sim_us.begin(), samples_sim_us.end());
  const double max_us = samples_sim_us.back();
  double max_ms = max_us / 1000.0;
  if (!samples_sim_us.empty()) {
    const std::size_t idx = static_cast<std::size_t>(
        std::ceil(0.95 * static_cast<double>(samples_sim_us.size()))) - 1;
    out.p95_ms = samples_sim_us[std::min(idx, samples_sim_us.size() - 1)] /
                 1000.0;
  }
  out.max_ms = max_ms;
  return out;
}

// ---------------------------------------------------------------------------
// 对照调度器（实现在 src/scheduler/，与生产端共用）
//   naive      : 行序全局队列 + 按队列顺序轮流分给槽位（RoundRobin 语义），
//                正确的冷却检查；无蛇形、无块局部性、无修复、无声呐。
//   ref-py     : concertb/lgs-paintboard-2027-py 的调度主干（单池动态）。
//   ref-go     : zzwdsj/LGS-Paintboard-2027-GPT-plan 的调度主干（Hilbert +
//                全局最近拍卖式修复）。两者细节见 PoolRefScheduler 注释。
// ---------------------------------------------------------------------------

struct RunResult {
  std::string scenario;
  std::string scheduler;
  std::uint32_t paint_slots = 0, repair_slots = 0, sonar_slots = 0;
  double duration_ms = 0;
  double fill_ms = -1;
  double fill50_ms = -1;
  double fill90_ms = -1;
  bool completed = false;
  double ok_per_s = 0;
  double cool_pct = 0;
  double noop_pct = 0;
  double avg_hop = 0;
  Counters delta;
  std::array<std::uint64_t, 3> ok_by_group{};
  std::array<std::uint64_t, 3> sent_by_group{};
  std::uint64_t bind_failures = 0;
  LatencySummary repair;
  double dirty_avg = 0;
  std::uint64_t dirty_max = 0;
  std::uint64_t dirty_end = 0;
  std::uint64_t corruptions = 0;
  double sonar_known_pct = 0;
  LatencySummary burst_recovery;
  std::size_t burst_unrecovered = 0;
};

RunResult run_case(const EvalArgs& args, const std::string& scheduler_name,
                   const std::string& scenario) {
  RunResult out;
  out.scenario = scenario;
  out.scheduler = scheduler_name;

  std::uint32_t paint_slots = args.paint_slots;
  std::uint32_t repair_slots = args.repair_slots;
  std::uint32_t sonar_slots = args.sonar_slots;
  if (scenario == "fill") {
    paint_slots = std::max<std::uint32_t>(1, args.paint_slots);
    repair_slots = 0;
    sonar_slots = 0;
  } else if (scenario == "collapse") {
    paint_slots = args.collapse_paint_slots;
    repair_slots = args.collapse_repair_slots;
    sonar_slots = args.collapse_sonar_slots;
  }
  out.paint_slots = paint_slots;
  out.repair_slots = repair_slots;
  out.sonar_slots = sonar_slots;

  Rules rules;
  rules.width = args.width;
  rules.height = args.height;
  rules.radius = 2;
  rules.tps = 128;
  rules.cooldown_base = std::max<std::uint64_t>(
      1, static_cast<std::uint64_t>(std::llround(1000000.0 * args.scale)));
  rules.cooldown_per_px = std::max<std::uint64_t>(
      1, static_cast<std::uint64_t>(std::llround(100000.0 * args.scale)));
  rules.max_slots = paint_slots + repair_slots + sonar_slots;

  Config config;
  config.daemon = true;
  config.scheduler = scheduler_name == "classic" ? SchedulerKind::Classic
                                                 : SchedulerKind::NewSch1122;
  auto scaled_ms = [&](std::uint32_t ms) {
    return std::max<std::uint32_t>(
        1, static_cast<std::uint32_t>(std::llround(ms * args.scale)));
  };
  config.paint_ms = scaled_ms(args.paint_ms);
  config.repair_ms = scaled_ms(args.repair_ms);
  config.sonar_ms = scaled_ms(args.sonar_ms);
  config.round_cap = 256;
  config.queue_cap = 2048;
  config.repair_verify_ms = args.repair_verify_ms;
  config.repair_thresh = args.repair_thresh;
  config.sonar_stride = 5;
  config.paint_loop_ms = 0;
  if (!args.image.empty()) {
    config.image_path = args.image;
  } else {
    const std::uint32_t W = args.width, H = args.height;
    config.draws.reserve(static_cast<std::size_t>(W) * H);
    for (std::uint32_t y = 0; y < H; ++y) {
      for (std::uint32_t x = 0; x < W; ++x) {
        std::uint32_t color;
        if (x < W / 2 && y < H / 2)
          color = 0xFFFFFFFFu; // 白
        else if (x >= W / 2 && y < H / 2)
          color = 0xFF0000FFu; // 红
        else if (x < W / 2)
          color = 0xFF00FF00u; // 绿
        else
          color = 0xFFFF0000u; // 蓝
        config.draws.push_back(Draw{x, y, color});
      }
    }
  }

  const Target target = TargetBuilder{}.build(config, rules);
  if (target.known_idx.empty()) {
    std::cerr << "empty target (check --image/--width/--height)\n";
    std::exit(2);
  }
  SimTarget sim_target;
  sim_target.W = target.W;
  sim_target.H = target.H;
  sim_target.pix = target.pix;
  sim_target.known = target.known;
  sim_target.known_idx = target.known_idx;

  // 画笔：槽位就是 token 数，分组决定身份。
  std::vector<std::unique_ptr<TokenPainter>> painter_storage;
  std::vector<IPainter*> painters;
  SlotId slot = 0;
  auto add_painters = [&](Group group, std::uint32_t count) {
    for (std::uint32_t i = 0; i < count; ++i, ++slot) {
      Token token{};
      token[0] = static_cast<std::uint8_t>((slot + 1) & 0xFF);
      token[1] = static_cast<std::uint8_t>(((slot + 1) >> 8) & 0xFF);
      token[15] = 0xA5;
      painter_storage.push_back(
          std::make_unique<TokenPainter>(slot, group, token, false));
      painters.push_back(painter_storage.back().get());
    }
  };
  add_painters(Group::Paint, paint_slots);
  add_painters(Group::Repair, repair_slots);
  add_painters(Group::Sonar, sonar_slots);

  RuntimeStatus status;
  Logger log;
  Board board;
  PaintQueue queue;
  SimServer server(std::move(sim_target), rules, args.scale);

  WorkConnection work(painters, std::make_unique<SimTransport>(server), config,
                      status, log);
  work.connect();
  board.apply_rules(work.rules());

  SchedulerDeps deps{queue, painters, board, config, status, log};
  std::unique_ptr<IScheduler> scheduler;
  if (scheduler_name == "classic")
    scheduler = std::make_unique<ClassicScheduler>(deps);
  else if (scheduler_name == "naive")
    scheduler = std::make_unique<NaiveScheduler>(deps);
  else if (scheduler_name == "ref-py" || scheduler_name == "singlepool")
    scheduler = std::make_unique<RefPyScheduler>(deps);
  else if (scheduler_name == "ref-go")
    scheduler = std::make_unique<RefGoScheduler>(deps);
  else if (scheduler_name == "full-go")
    scheduler = std::make_unique<FullGoScheduler>(deps);
  else if (scheduler_name == "chaos-guard")
    scheduler = std::make_unique<ChaosGuardScheduler>(deps, false);
  else if (scheduler_name == "chaos-guard-p02")
    scheduler = std::make_unique<ChaosGuardScheduler>(deps, true);
  else if (scheduler_name == "chaos-guard-v3")
    scheduler = std::make_unique<ChaosGuardScheduler>(deps, true, true);
  else if (scheduler_name == "chaos-guard-v4")
    scheduler = std::make_unique<ChaosGuardScheduler>(deps, true, true, true);
  else
    scheduler = std::make_unique<NewSch1122>(deps);
  scheduler->prepare();

  work.request_all_binds();
  work.flush();
  const auto bind_deadline = Clock::now() + std::chrono::seconds(3);
  while (!work.binds_settled() && Clock::now() < bind_deadline) {
    auto event = work.poll(std::chrono::milliseconds(1));
    if (event) {
      board.apply_sonar(event->sonar);
      scheduler->on_tick(*event);
    }
    work.flush();
  }
  out.bind_failures = work.bind_fail_count();
  scheduler->on_all_bound();

  const Counters counters_before = server.counters();
  auto step_once = [&]() {
    auto event = work.poll(std::chrono::milliseconds(1));
    if (event) {
      board.apply_sonar(event->sonar);
      scheduler->on_tick(*event);
    }
    scheduler->step(work.now());
    work.flush();
  };

  // ---- 阶段 1：铺满目标 ----
  const double fill_t0 = server.sim_now_us();
  const double fill_limit_us = static_cast<double>(args.fill_limit_ms) * 1000.0;
  const std::size_t known = target.known_idx.size();
  bool got50 = false, got90 = false;
  double fill50_abs = -1, fill90_abs = -1;
  while (server.sim_now_us() - fill_t0 < fill_limit_us) {
    step_once();
    const std::uint64_t correct =
        static_cast<std::uint64_t>(known) - server.wrong_count();
    if (!got50 && correct * 2 >= known) {
      got50 = true;
      fill50_abs = server.sim_now_us();
    }
    if (!got90 && correct * 10 >= known * 9) {
      got90 = true;
      fill90_abs = server.sim_now_us();
    }
    if (server.all_correct() && work.pending_paint_count() == 0) break;
  }
  out.completed = server.all_correct();
  if (fill50_abs >= 0) out.fill50_ms = (fill50_abs - fill_t0) / 1000.0;
  if (fill90_abs >= 0) out.fill90_ms = (fill90_abs - fill_t0) / 1000.0;
  if (server.first_complete_sim_us() >= 0 &&
      server.first_complete_sim_us() - fill_t0 <= fill_limit_us) {
    out.fill_ms = (server.first_complete_sim_us() - fill_t0) / 1000.0;
    out.completed = true;
  }

  // ---- 阶段 2：竞争者覆盖 ----
  std::vector<double> burst_recovery_sim_us;
  std::size_t burst_unrecovered = 0;
  const bool burst_like = scenario == "burst" || scenario == "hotspot" ||
                          scenario == "wipe" || scenario == "collapse";
  if (scenario != "fill" && out.completed) {
    server.begin_window();
    const double window_t0 = server.sim_now_us();
    const double window_limit_us =
        static_cast<double>(scenario == "collapse" ? args.collapse_ms
                            : burst_like ? args.burst_ms
                                         : args.attack_ms) * 1000.0;
    std::mt19937_64 rng(args.seed);
    const std::vector<std::uint32_t>& pool = target.known_idx;

    if (scenario == "attack") {
      double budget = 0.0;
      double last_t = window_t0;
      while (server.sim_now_us() - window_t0 < window_limit_us) {
        step_once();
        const double now = server.sim_now_us();
        const double dt = now - last_t;
        last_t = now;
        if (dt > 0)
          budget += args.corrupt_rate * dt / 1e6;
        int guard = 0;
        while (budget >= 1.0 && guard < 2000) {
          const std::uint32_t idx = pool[rng() % pool.size()];
          server.corrupt(idx);
          budget -= 1.0;
          ++guard;
        }
      }
    } else { // burst / hotspot / wipe：定时事件，统计恢复时间直到全图重新正确
      const double window_end = window_t0 + window_limit_us;
      // hotspot/wipe 留最后 15% 窗口收尾，避免恰好在窗口末触发事件让未恢复
      // 计数固定 +1；burst 保持原口径（与历史数据一致）。
      const double event_end =
          scenario == "burst" ? window_end
                              : window_t0 + window_limit_us * 0.85;
      double next_burst =
          window_t0 + static_cast<double>(args.burst_period_ms) * 1000.0;
      std::vector<double> pending_bursts;
      if (scenario == "collapse") {
        // 重创：窗口一开始一次性静默覆盖 collapse_frac 比例的 known 像素，
        // 之后不再注入，测量全图重新正确的恢复时间（走 burst_* 字段）。
        std::vector<std::uint32_t> shuffled = pool;
        std::shuffle(shuffled.begin(), shuffled.end(), rng);
        const std::size_t k = std::min<std::size_t>(
            static_cast<std::size_t>(std::llround(
                args.collapse_frac * static_cast<double>(shuffled.size()))),
            shuffled.size());
        for (std::size_t i = 0; i < k; ++i) server.corrupt(shuffled[i]);
        pending_bursts.push_back(window_t0);
      }
      while (server.sim_now_us() - window_t0 < window_limit_us) {
        step_once();
        const double now = server.sim_now_us();
        if (scenario != "collapse" && now >= next_burst &&
            next_burst <= event_end) {
          if (scenario == "burst") {
            std::vector<std::uint32_t> shuffled = pool;
            std::shuffle(shuffled.begin(), shuffled.end(), rng);
            const std::size_t k = std::min<std::size_t>(
                args.burst_size, shuffled.size());
            for (std::size_t i = 0; i < k; ++i) server.corrupt(shuffled[i]);
          } else if (scenario == "hotspot") {
            // 局部方块：随机选一个 known 像素作中心，覆盖 side×side 方块内
            // 所有 known 像素（贴边自动裁剪），模拟竞争者集中涂改一块区域。
            const std::uint32_t center = pool[rng() % pool.size()];
            const int cx = static_cast<int>(center % target.W);
            const int cy = static_cast<int>(center / target.W);
            const int side = static_cast<int>(args.hotspot_side);
            const int x0 = std::max(0, cx - side / 2);
            const int y0 = std::max(0, cy - side / 2);
            const int x1 = std::min(static_cast<int>(target.W) - 1, x0 + side - 1);
            const int y1 = std::min(static_cast<int>(target.H) - 1, y0 + side - 1);
            for (int y = y0; y <= y1; ++y) {
              for (int x = x0; x <= x1; ++x) {
                const std::uint32_t idx =
                    static_cast<std::uint32_t>(y) * target.W +
                    static_cast<std::uint32_t>(x);
                if (idx < target.known.size() && target.known[idx])
                  server.corrupt(idx);
              }
            }
          } else { // wipe：一次性覆盖 frac × known 像素（随机散布）
            std::vector<std::uint32_t> shuffled = pool;
            std::shuffle(shuffled.begin(), shuffled.end(), rng);
            const std::size_t k = std::min<std::size_t>(
                static_cast<std::size_t>(
                    std::llround(args.wipe_frac *
                                 static_cast<double>(shuffled.size()))),
                shuffled.size());
            for (std::size_t i = 0; i < k; ++i) server.corrupt(shuffled[i]);
          }
          pending_bursts.push_back(now);
          next_burst += static_cast<double>(args.burst_period_ms) * 1000.0;
          if (next_burst < now)
            next_burst = now + static_cast<double>(args.burst_period_ms) * 1000.0;
        }
        if (server.all_correct() && !pending_bursts.empty()) {
          for (double bt : pending_bursts)
            burst_recovery_sim_us.push_back(now - bt);
          pending_bursts.clear();
        }
      }
      burst_unrecovered = pending_bursts.size();
    }
    server.end_window();
  }
  const double run_end_sim = server.sim_now_us();

  if (args.verbose) {
    std::fprintf(stderr, "[eval] ok by slot:");
    for (std::size_t i = 0; i < server.ok_by_slot().size(); ++i)
      std::fprintf(stderr, " %zu=%llu", i,
                   static_cast<unsigned long long>(server.ok_by_slot()[i]));
    std::fprintf(stderr, "\n");
  }
  scheduler->stop();
  work.close();

  // ---- 汇总指标 ----
  const Counters counters_after = server.counters();
  out.delta.ok = counters_after.ok - counters_before.ok;
  out.delta.cooling = counters_after.cooling - counters_before.cooling;
  out.delta.invalid = counters_after.invalid - counters_before.invalid;
  out.delta.noop = counters_after.noop - counters_before.noop;
  out.delta.hop_sum = counters_after.hop_sum - counters_before.hop_sum;
  out.delta.hop_count = counters_after.hop_count - counters_before.hop_count;

  for (std::size_t g = 0; g < 3; ++g) {
    out.ok_by_group[g] = status.ok[g].load();
    out.sent_by_group[g] = status.sent[g].load();
  }
  const double duration_us = std::max(1.0, run_end_sim - fill_t0);
  out.duration_ms = duration_us / 1000.0;
  const double duration_s = duration_us / 1e6;
  out.ok_per_s = static_cast<double>(out.delta.ok) / duration_s;
  const std::uint64_t attempts = out.delta.ok + out.delta.cooling;
  out.cool_pct = attempts ? 100.0 * static_cast<double>(out.delta.cooling) /
                                static_cast<double>(attempts)
                          : 0.0;
  out.noop_pct = out.delta.ok
                     ? 100.0 * static_cast<double>(out.delta.noop) /
                           static_cast<double>(out.delta.ok)
                     : 0.0;
  out.avg_hop = out.delta.hop_count
                    ? static_cast<double>(out.delta.hop_sum) /
                          static_cast<double>(out.delta.hop_count)
                    : 0.0;

  if (scenario != "fill") {
    const WindowMetrics& w = server.window();
    out.repair = summarize_latency(w.repair_latency_sim_us);
    out.corruptions = w.corruptions;
    out.dirty_max = w.max_dirty;
    out.dirty_end = w.final_dirty;
    const double window_limit_us =
        static_cast<double>(scenario == "collapse" ? args.collapse_ms
                            : burst_like ? args.burst_ms
                                         : args.attack_ms) * 1000.0;
    const double window_dur_us = out.completed ? window_limit_us : 0.0;
    out.dirty_avg = window_dur_us > 0
                        ? w.dirty_area_sim_us / window_dur_us
                        : 0.0;
    out.burst_recovery = summarize_latency(burst_recovery_sim_us);
    out.burst_unrecovered = burst_unrecovered;
  }

  const SonarSnapshot sonar = board.sonar_snapshot();
  if (sonar.tick.size() >= static_cast<std::size_t>(target.W) * target.H) {
    std::size_t seen = 0;
    for (std::uint32_t p : target.known_idx)
      if (p < sonar.tick.size() && sonar.tick[p] != 0) ++seen;
    out.sonar_known_pct =
        known ? 100.0 * static_cast<double>(seen) / static_cast<double>(known)
              : 0.0;
  }
  return out;
}

std::vector<std::string> split_list(const std::string& text) {
  std::vector<std::string> out;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    const std::size_t end = text.find(',', pos);
    const std::string part = text.substr(
        pos, end == std::string::npos ? std::string::npos : end - pos);
    if (!part.empty()) out.push_back(part);
    if (end == std::string::npos) break;
    pos = end + 1;
  }
  return out;
}

void usage(const char* program) {
  std::printf(
      "usage: %s [options]\n"
      "  --scheduler <name|all>                 调度器：classic / newsch1122 / ref-py /\n"
      "                                         ref-go / full-go / chaos-guard /\n"
      "                                         chaos-guard-p02 / chaos-guard-v3 /\n"
      "                                         chaos-guard-v4 / naive\n"
      "                                         （chaos-guard = 阈值恢复 v1，30s 新鲜窗口；\n"
      "                                         chaos-guard-p02 = P0-2 Belief/attempted/duty；\n"
      "                                         chaos-guard-v3 = 动态软区域 + 尾部匹配；\n"
      "                                         chaos-guard-v4 = v3 + 守卫修复也走软区域；\n"
      "                                         ref-* / full-go / naive 为测评对照；默认 all）\n"
      "  --scenarios <list|all>                 场景：fill,attack,burst,hotspot,wipe,"
      "collapse\n"
      "                                         （默认 fill,attack,burst；all 含 6 个；\n"
      "                                         collapse=开局一次性大面积重创后测恢复）\n"
      "  --preset <hard>                        高区分度硬配置：48x36、槽位 24/32/8、\n"
      "                                         corrupt=25、attack 60s、事件窗口 70s、\n"
      "                                         周期 15s、burst=30px、hotspot=10x10、\n"
      "                                         wipe=6%%、collapse=45%% + 槽位 8/8/4 + 120s 窗口；\n"
      "                                         scenarios=fill,attack,hotspot,collapse,burst\n"
      "  --width N --height N                   合成目标尺寸（默认 32x24）\n"
      "  --image <file>                         用图片作目标（覆盖合成目标）\n"
      "  --paint-slots N --repair-slots N --sonar-slots N\n"
      "                                         槽位分配（默认 16/20/4；fill 只用 paint）\n"
      "  --scale <f>                            时间加速比（默认 0.05 = 20 倍速；1=真实时间）\n"
      "  --fill-limit-ms N                      铺满阶段上限（等效 ms，默认 180000）\n"
      "  --attack-ms N                          持续覆盖窗口（等效 ms，默认 60000）\n"
      "  --burst-ms N                           爆发场景窗口（等效 ms，默认 60000）\n"
      "  --collapse-ms N                        collapse 重创恢复窗口（默认 120000）\n"
      "  --corrupt-rate N                       持续覆盖速率（像素/等效秒，默认 10）\n"
      "  --burst-period-ms N --burst-size N     事件周期/规模（默认 20000ms / 30px；\n"
      "                                         burst/hotspot/wipe 共用周期窗口）\n"
      "  --hotspot-side N                       hotspot 局部方块边长（默认 10）\n"
      "  --wipe-frac F                          wipe 每次覆盖的 known 比例（默认 0.25）\n"
      "  --collapse-frac F                      collapse 一次性重创覆盖比例（默认 0.45）\n"
      "  --collapse-slots P/R/S                 collapse 场景槽位（默认 8/8/4，\n"
      "                                         重创后基础设施受限；其它场景按总槽位）\n"
      "  --seed N                               随机种子（默认 20261217）\n"
      "  --paint-ms N --repair-ms N --sonar-ms N 调度循环间隔（等效 ms，默认 250/500/800）\n"
      "  --repair-verify-ms N                   stale 校验窗口（等效 ms，默认 60000）\n"
      "  --verbose                              打印调度器/连接日志（默认静默）\n"
      "  --csv <file>                           结果另存为 CSV\n"
      "  --help\n",
      program);
}

bool parse_u32(const char* text, std::uint32_t& out) {
  if (!text || !*text) return false;
  char* end = nullptr;
  const unsigned long v = std::strtoul(text, &end, 10);
  if (!end || *end != '\0' || v > 0xFFFFFFFFul) return false;
  out = static_cast<std::uint32_t>(v);
  return true;
}
bool parse_u64(const char* text, std::uint64_t& out) {
  if (!text || !*text) return false;
  char* end = nullptr;
  const unsigned long long v = std::strtoull(text, &end, 10);
  if (!end || *end != '\0') return false;
  out = static_cast<std::uint64_t>(v);
  return true;
}
bool parse_double(const char* text, double& out) {
  if (!text || !*text) return false;
  char* end = nullptr;
  const double v = std::strtod(text, &end);
  if (!end || *end != '\0' || !(v > 0)) return false;
  out = v;
  return true;
}

void print_row(const RunResult& r) {
  std::printf(
      "%-6s %-10s slots=%u/%u/%u  %6.1fs  fill=%s  ok=%5.1f/s  "
      "cool=%4.1f%%  noop=%4.1f%%  hop=%.2f  ok[p/r/s]=%llu/%llu/%llu\n",
      r.scenario.c_str(), r.scheduler.c_str(), r.paint_slots, r.repair_slots,
      r.sonar_slots, r.duration_ms / 1000.0,
      r.fill_ms >= 0 ? std::to_string(static_cast<long long>(r.fill_ms)).c_str()
                     : "-",
      r.ok_per_s, r.cool_pct, r.noop_pct, r.avg_hop,
      static_cast<unsigned long long>(r.ok_by_group[0]),
      static_cast<unsigned long long>(r.ok_by_group[1]),
      static_cast<unsigned long long>(r.ok_by_group[2]));
  if (r.scenario == "fill") {
    std::printf(
        "         t50=%sms  t90=%sms  completed=%s  bind_fail=%llu\n",
        r.fill50_ms >= 0
            ? std::to_string(static_cast<long long>(r.fill50_ms)).c_str()
            : "-",
        r.fill90_ms >= 0
            ? std::to_string(static_cast<long long>(r.fill90_ms)).c_str()
            : "-",
        r.completed ? "yes" : "no",
        static_cast<unsigned long long>(r.bind_failures));
  } else {
    std::printf(
        "         repair: n=%zu mean=%.0fms p95=%.0fms max=%.0fms | "
        "corrupt=%llu | dirty avg=%.1f max=%llu end=%llu | sonar=%.0f%%\n",
        r.repair.n, r.repair.mean_ms, r.repair.p95_ms, r.repair.max_ms,
        static_cast<unsigned long long>(r.corruptions), r.dirty_avg,
        static_cast<unsigned long long>(r.dirty_max),
        static_cast<unsigned long long>(r.dirty_end), r.sonar_known_pct);
    if (r.scenario == "burst") {
      std::printf(
          "         burst recovery: n=%zu mean=%.0fms max=%.0fms  "
          "unrecovered=%zu\n",
          r.burst_recovery.n, r.burst_recovery.mean_ms,
          r.burst_recovery.max_ms, r.burst_unrecovered);
    }
  }
}

} // namespace

int main(int argc, char** argv) {
  EvalArgs args;
  for (int i = 1; i < argc; ++i) {
    const char* arg = argv[i];
    auto need = [&](const char* option) -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "%s needs an argument\n", option);
        std::exit(2);
      }
      return argv[++i];
    };
    if (!std::strcmp(arg, "--help") || !std::strcmp(arg, "-h")) {
      usage(argv[0]);
      return 0;
    } else if (!std::strcmp(arg, "--scheduler")) {
      const std::string value = need(arg);
      args.schedulers.clear();
      auto add_one = [&](std::string name) {
        if (name == "new_sch1122")
          name = "newsch1122";
        else if (name == "singlepool")
          name = "ref-py";
        else if (name == "chaosGuard" || name == "chaosguard")
          name = "chaos-guard";
        else if (name == "chaos-guard-p02" || name == "chaosGuard-p02" ||
                 name == "chaosguard-p02" || name == "chaosGuardP02" ||
                 name == "chaos-guard-v2")
          name = "chaos-guard-p02";
        else if (name == "chaos-guard-v3" || name == "chaosGuard-v3" ||
                 name == "chaosguard-v3" || name == "chaosGuardV3" ||
                 name == "chaos-guard-soft" || name == "chaosGuard-soft" ||
                 name == "chaos-guard-softmatch")
          name = "chaos-guard-v3";
        else if (name == "chaos-guard-v4" || name == "chaosGuard-v4" ||
                 name == "chaosguard-v4" || name == "chaosGuardV4" ||
                 name == "chaos-guard-guardsoft" ||
                 name == "chaosGuard-guardsoft")
          name = "chaos-guard-v4";
        args.schedulers.push_back(name);
      };
      if (value == "all") {
        args.schedulers = {"classic", "newsch1122", "ref-py", "ref-go", "full-go",
                           "chaos-guard", "chaos-guard-p02", "chaos-guard-v3",
                           "chaos-guard-v4", "naive"};
      } else if (value == "classic" || value == "newsch1122" ||
                 value == "new_sch1122" || value == "naive" ||
                 value == "ref-py" || value == "ref-go" ||
                 value == "full-go" || value == "chaos-guard" ||
                 value == "chaosGuard" || value == "chaosguard" ||
                 value == "chaos-guard-p02" || value == "chaosGuard-p02" ||
                 value == "chaosguard-p02" || value == "chaosGuardP02" ||
                 value == "chaos-guard-v2" || value == "chaos-guard-v3" ||
                 value == "chaosGuard-v3" || value == "chaosguard-v3" ||
                 value == "chaosGuardV3" || value == "chaos-guard-soft" ||
                 value == "chaosGuard-soft" || value == "chaos-guard-softmatch" ||
                 value == "chaos-guard-v4" || value == "chaosGuard-v4" ||
                 value == "chaosguard-v4" || value == "chaosGuardV4" ||
                 value == "chaos-guard-guardsoft" ||
                 value == "chaosGuard-guardsoft" ||
                 value == "singlepool") {
        add_one(value);
      } else {
        std::fprintf(stderr, "unknown scheduler: %s\n", value.c_str());
        return 2;
      }
    } else if (!std::strcmp(arg, "--scenarios")) {
      const std::string value = need(arg);
      if (value == "all") {
        args.scenarios = {"fill", "attack", "burst", "hotspot", "wipe",
                          "collapse"};
      } else {
        args.scenarios.clear();
        for (const std::string& part : split_list(value)) {
          if (part != "fill" && part != "attack" && part != "burst" &&
              part != "hotspot" && part != "wipe" && part != "collapse") {
            std::fprintf(stderr, "unknown scenario: %s\n", part.c_str());
            return 2;
          }
          args.scenarios.push_back(part);
        }
        if (args.scenarios.empty()) return 2;
      }
    } else if (!std::strcmp(arg, "--hotspot-side")) {
      if (!parse_u32(need(arg), args.hotspot_side)) return 2;
      if (args.hotspot_side < 1) args.hotspot_side = 1;
    } else if (!std::strcmp(arg, "--wipe-frac")) {
      if (!parse_double(need(arg), args.wipe_frac)) return 2;
      if (args.wipe_frac < 0.0) args.wipe_frac = 0.0;
      if (args.wipe_frac > 1.0) args.wipe_frac = 1.0;
    } else if (!std::strcmp(arg, "--collapse-frac")) {
      if (!parse_double(need(arg), args.collapse_frac)) return 2;
      if (args.collapse_frac < 0.0) args.collapse_frac = 0.0;
      if (args.collapse_frac > 1.0) args.collapse_frac = 1.0;
    } else if (!std::strcmp(arg, "--collapse-slots")) {
      unsigned p = 0, r = 0, so = 0;
      const char* text = need(arg);
      if (std::sscanf(text, "%u/%u/%u", &p, &r, &so) != 3) {
        std::fprintf(stderr, "--collapse-slots expects P/R/S\n");
        return 2;
      }
      args.collapse_paint_slots = p;
      args.collapse_repair_slots = r;
      args.collapse_sonar_slots = so;
    } else if (!std::strcmp(arg, "--preset")) {
      const std::string value = need(arg);
      if (value == "hard") {
        args.width = 48;
        args.height = 36;
        args.paint_slots = 24;
        args.repair_slots = 32;
        args.sonar_slots = 8;
        args.corrupt_rate = 25.0;
        args.attack_ms = 60000;
        args.burst_ms = 70000;
        args.burst_size = 30;
        args.burst_period_ms = 15000;
        args.hotspot_side = 10;
        args.wipe_frac = 0.06;
        args.collapse_frac = 0.45;
        args.collapse_ms = 120000;
        args.collapse_paint_slots = 8;
        args.collapse_repair_slots = 8;
        args.collapse_sonar_slots = 4;
        args.fill_limit_ms = 240000;
        args.scenarios = {"fill", "attack", "hotspot", "collapse", "burst"};
      } else {
        std::fprintf(stderr, "unknown preset: %s\n", value.c_str());
        return 2;
      }
    } else if (!std::strcmp(arg, "--width")) {
      if (!parse_u32(need(arg), args.width)) return 2;
    } else if (!std::strcmp(arg, "--height")) {
      if (!parse_u32(need(arg), args.height)) return 2;
    } else if (!std::strcmp(arg, "--image")) {
      args.image = need(arg);
    } else if (!std::strcmp(arg, "--paint-slots")) {
      if (!parse_u32(need(arg), args.paint_slots)) return 2;
    } else if (!std::strcmp(arg, "--repair-slots")) {
      if (!parse_u32(need(arg), args.repair_slots)) return 2;
    } else if (!std::strcmp(arg, "--sonar-slots")) {
      if (!parse_u32(need(arg), args.sonar_slots)) return 2;
    } else if (!std::strcmp(arg, "--scale")) {
      if (!parse_double(need(arg), args.scale)) return 2;
    } else if (!std::strcmp(arg, "--fill-limit-ms")) {
      if (!parse_u64(need(arg), args.fill_limit_ms)) return 2;
    } else if (!std::strcmp(arg, "--attack-ms")) {
      if (!parse_u64(need(arg), args.attack_ms)) return 2;
    } else if (!std::strcmp(arg, "--burst-ms")) {
      if (!parse_u64(need(arg), args.burst_ms)) return 2;
    } else if (!std::strcmp(arg, "--collapse-ms")) {
      if (!parse_u64(need(arg), args.collapse_ms)) return 2;
    } else if (!std::strcmp(arg, "--corrupt-rate")) {
      if (!parse_double(need(arg), args.corrupt_rate)) return 2;
    } else if (!std::strcmp(arg, "--burst-period-ms")) {
      if (!parse_u64(need(arg), args.burst_period_ms)) return 2;
    } else if (!std::strcmp(arg, "--burst-size")) {
      if (!parse_u32(need(arg), args.burst_size)) return 2;
    } else if (!std::strcmp(arg, "--seed")) {
      if (!parse_u64(need(arg), args.seed)) return 2;
    } else if (!std::strcmp(arg, "--paint-ms")) {
      if (!parse_u32(need(arg), args.paint_ms)) return 2;
    } else if (!std::strcmp(arg, "--repair-ms")) {
      if (!parse_u32(need(arg), args.repair_ms)) return 2;
    } else if (!std::strcmp(arg, "--sonar-ms")) {
      if (!parse_u32(need(arg), args.sonar_ms)) return 2;
    } else if (!std::strcmp(arg, "--repair-verify-ms")) {
      if (!parse_u64(need(arg), args.repair_verify_ms)) return 2;
    } else if (!std::strcmp(arg, "--verbose")) {
      args.verbose = true;
    } else if (!std::strcmp(arg, "--csv")) {
      args.csv_path = need(arg);
    } else {
      std::fprintf(stderr, "unknown option: %s\n", arg);
      usage(argv[0]);
      return 2;
    }
  }
  if (args.paint_slots + args.repair_slots + args.sonar_slots == 0) {
    std::fprintf(stderr, "need at least one slot\n");
    return 2;
  }
  if (args.scale > 1.0) args.scale = 1.0;
  if (args.scale < 0.004) {
    std::fprintf(stderr,
                 "scale %.4f too small: scheduler loop timers floor at 1ms\n",
                 args.scale);
    return 2;
  }

  // 默认静默调度器/工作连接的日志，结果表保持干净。
  std::ofstream devnull("/dev/null");
  std::streambuf* saved_cout = nullptr;
  if (!args.verbose)
    saved_cout = std::cout.rdbuf(devnull.rdbuf());

  std::vector<RunResult> results;
  for (const std::string& scenario : args.scenarios) {
    for (const std::string& scheduler : args.schedulers) {
      results.push_back(run_case(args, scheduler, scenario));
    }
  }

  if (saved_cout) std::cout.rdbuf(saved_cout);

  std::printf(
      "== scheduler-eval ==\n"
      "target: %ux%u%s  scale=%.3f (%.1fx)  slots(paint/repair/sonar)="
      "%u/%u/%u\n"
      "timings(equiv ms): paint_ms=%u repair_ms=%u sonar_ms=%u "
      "verify_ms=%llu\n",
      args.width, args.height,
      args.image.empty() ? " synthetic" : (" " + args.image).c_str(),
      args.scale, 1.0 / args.scale, args.paint_slots, args.repair_slots,
      args.sonar_slots, args.paint_ms, args.repair_ms, args.sonar_ms,
      static_cast<unsigned long long>(args.repair_verify_ms));
  if (args.scenarios.end() !=
          std::find(args.scenarios.begin(), args.scenarios.end(), "attack") ||
      args.scenarios.end() !=
          std::find(args.scenarios.begin(), args.scenarios.end(), "burst") ||
      args.scenarios.end() !=
          std::find(args.scenarios.begin(), args.scenarios.end(), "collapse")) {
    std::printf(
        "attack: corrupt_rate=%.1f px/equiv-s  burst=%u px every %llums  "
        "collapse=%.0f%% once  windows attack=%llums burst=%llums collapse=%llums\n",
        args.corrupt_rate, args.burst_size,
        static_cast<unsigned long long>(args.burst_period_ms),
        args.collapse_frac * 100.0,
        static_cast<unsigned long long>(args.attack_ms),
        static_cast<unsigned long long>(args.burst_ms),
        static_cast<unsigned long long>(args.collapse_ms));
  }
  std::printf(
      "times are equivalent ms (production scale); fill/repair latencies "
      "already include cooldown\n\n");
  for (const RunResult& r : results) {
    print_row(r);
    std::printf("\n");
  }

  if (!args.csv_path.empty()) {
    std::ofstream csv(args.csv_path);
    if (!csv) {
      std::fprintf(stderr, "cannot write %s\n", args.csv_path.c_str());
      return 1;
    }
    csv << "scenario,scheduler,paint_slots,repair_slots,sonar_slots,scale,"
           "duration_ms,fill_ms,fill50_ms,fill90_ms,completed,ok_per_s,"
           "cool_pct,noop_pct,avg_hop,ok,ok_paint,ok_repair,ok_sonar,"
           "sent_paint,sent_repair,sent_sonar,cooling,invalid,noop,"
           "bind_failures,repair_n,repair_mean_ms,repair_p95_ms,"
           "repair_max_ms,dirty_avg,dirty_max,dirty_end,corruptions,"
           "sonar_known_pct,burst_n,burst_mean_ms,burst_max_ms,"
           "burst_unrecovered\n";
    for (const RunResult& r : results) {
      csv << r.scenario << ',' << r.scheduler << ',' << r.paint_slots << ','
          << r.repair_slots << ',' << r.sonar_slots << ',' << args.scale << ','
          << r.duration_ms << ',' << r.fill_ms << ',' << r.fill50_ms << ','
          << r.fill90_ms << ',' << (r.completed ? 1 : 0) << ',' << r.ok_per_s
          << ',' << r.cool_pct << ',' << r.noop_pct << ',' << r.avg_hop << ','
          << r.delta.ok << ',' << r.ok_by_group[0] << ','
          << r.ok_by_group[1] << ',' << r.ok_by_group[2] << ','
          << r.sent_by_group[0] << ',' << r.sent_by_group[1] << ','
          << r.sent_by_group[2] << ',' << r.delta.cooling << ','
          << r.delta.invalid << ',' << r.delta.noop << ',' << r.bind_failures
          << ',' << r.repair.n << ',' << r.repair.mean_ms << ','
          << r.repair.p95_ms << ',' << r.repair.max_ms << ',' << r.dirty_avg
          << ',' << r.dirty_max << ',' << r.dirty_end << ',' << r.corruptions
          << ',' << r.sonar_known_pct << ',' << r.burst_recovery.n << ','
          << r.burst_recovery.mean_ms << ',' << r.burst_recovery.max_ms
          << ',' << r.burst_unrecovered << '\n';
    }
  }
  return 0;
}
