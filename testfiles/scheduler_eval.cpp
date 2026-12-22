// 调度器策略测评程序（离线、进程内模拟服务端）。
//
// 复用真实客户端栈：WorkConnection(ITransport) + Board + TokenPainter +
// SchedulerDeps，被测调度器是真正的 ClassicScheduler / NewSch1122；另有
// 测评专用对照调度器 naive（行序轮询基线）与参考策略 ref-py / ref-go（移植
// concertb / zzwdsj 的调度主干），它们只在本测评程序内实现、不接入生产；服务端
// 是进程内模拟器（严格按协议编码 RULES/TICK、按 uid 冷却、声呐菱形反馈、
// 可注入竞争者覆盖），不经过 TLS/socket，因此不依赖证书和外部进程。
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
// 测评专用对照调度器（只存在于 scheduler-eval，不接入生产 Engine/CLI）
//   naive      : 行序全局队列 + 按队列顺序轮流分给槽位（RoundRobin 语义），
//                正确的冷却检查；无蛇形、无块局部性、无修复、无声呐。
//   ref-py     : concertb/lgs-paintboard-2027-py 的调度主干（单池动态）。
//   ref-go     : zzwdsj/LGS-Paintboard-2027-GPT-plan 的调度主干（Hilbert +
//                全局最近拍卖式修复）。两者细节见 PoolRefScheduler 注释。
// ---------------------------------------------------------------------------
class EvalPoolSchedulerBase : public IScheduler {
 public:
  explicit EvalPoolSchedulerBase(SchedulerDeps deps) : deps_(deps) {}
  void on_all_bound() override {}
  void on_disconnect(std::vector<PaintOp> pending) override {
    for (const PaintOp& op : pending)
      if (op.idx < pending_.size()) pending_[op.idx] = 0;
  }
  bool done() const override { return false; }
  SchedulerStats stats() const override {
    SchedulerStats out;
    out.painted = deps_.status.painted.load();
    return out;
  }
  void stop() override {}

 protected:
  void init_common() {
    const BoardView view = deps_.board.view();
    target_ = TargetBuilder{}.build(deps_.config, view.rules);
    width_ = target_.W;
    height_ = target_.H;
    c0_ = view.rules.cooldown_base;
    k_ = view.rules.cooldown_per_px;
    const std::size_t n = static_cast<std::size_t>(width_) * height_;
    done_.assign(n, 0);
    pending_.assign(n, 0);
    pool_.clear();
    for (IPainter* p : deps_.painters)
      if (p) pool_.push_back(p);
  }
  bool submit_op(IPainter* painter, std::uint32_t idx, Tick now) {
    PaintOp op;
    op.idx = idx;
    op.color = target_.pix[idx];
    op.group = painter->group();
    if (!painter->submit(op, now))
      return false;
    pending_[idx] = 1;
    return true;
  }

  SchedulerDeps deps_;
  Target target_;
  Tick c0_ = 0, k_ = 0;
  std::uint32_t width_ = 0, height_ = 0;
  std::vector<std::uint8_t> done_, pending_;
  std::vector<IPainter*> pool_;
};

class NaiveScheduler final : public EvalPoolSchedulerBase {
 public:
  explicit NaiveScheduler(SchedulerDeps deps)
      : EvalPoolSchedulerBase(deps) {}

  void prepare() override {
    init_common();
    route_.clear();
    for (std::uint32_t y = 0; y < height_; ++y)
      for (std::uint32_t x = 0; x < width_; ++x) {
        const std::uint32_t idx = y * width_ + x;
        if (idx < target_.known.size() && target_.known[idx])
          route_.push_back(idx);
      }
    cursor_.assign(pool_.size(), 0);
  }

  void step(Tick now) override {
    if (!target_.built || pool_.empty() || route_.empty())
      return;
    const std::size_t S = pool_.size();
    for (std::size_t p = 0; p < S; ++p) {
      IPainter* painter = pool_[p];
      const SlotView view = painter->view();
      if (!view.bound || view.want_bind || view.retired || view.inflight >= 1)
        continue;
      std::size_t& cur = cursor_[p];
      // 行序全局队列：第 pos 个像素按 p + k*S 分给槽位 p（RoundRobin 派发）。
      while (p + cur * S < route_.size() && done_[route_[p + cur * S]])
        ++cur;
      const std::size_t pos = p + cur * S;
      if (pos >= route_.size())
        continue;
      const std::uint32_t idx = route_[pos];
      if (pending_[idx])
        continue;
      if (!painter->ready_for(idx, now, c0_, k_, width_))
        continue;
      submit_op(painter, idx, now);
    }
  }

  void on_tick(const TickEvent& event) override {
    for (const TickResult& r : event.results) {
      const std::uint32_t idx = r.op.idx;
      if (idx >= pending_.size())
        continue;
      pending_[idx] = 0;
      if (r.status == PaintStatus::Ok && target_.known[idx] &&
          target_.pix[idx] == r.op.color)
        done_[idx] = 1;
    }
  }

 private:
  std::vector<std::uint32_t> route_;
  std::vector<std::size_t> cursor_;
};

// Hilbert 曲线序号：ref-go（zzwdsj 风格）用它给目标排序；只要求局部性。
std::uint32_t hilbert_index(std::uint32_t x, std::uint32_t y, int bits) {
  std::uint32_t d = 0;
  for (int s = 1 << (bits - 1); s > 0; s >>= 1) {
    const std::uint32_t side = static_cast<std::uint32_t>(s);
    const std::uint32_t rx = (x & side) ? 1u : 0u;
    const std::uint32_t ry = (y & side) ? 1u : 0u;
    d += side * side * ((3u * rx) ^ ry);
    if (ry == 0) {
      if (rx == 1) {
        x = side - 1 - x;
        y = side - 1 - y;
      }
      std::swap(x, y);
    }
  }
  return d;
}

// 参考仓库调度主干的共同形态：单池（所有槽位不分角色）+ 连续切片首遍 +
// 完成后切声呐密铺巡检 + 声呐 suspects 优先修复。两个参考实现只在两处不同：
//   ref-py（concertb/lgs-paintboard-2027-py）：蛇形刷路线；suspects 只修
//          96 格内最近者，附近有可疑点未冷却时原地等待；否则巡逻自己中心。
//   ref-go（zzwdsj/LGS-Paintboard-2027-GPT-plan）：Hilbert 序切片；修复走
//          全局最近（相当于其层内按 base+distance 的拍卖，扁平目标无分层）；
//          否则巡逻（侦察）自己的声呐中心。
// 注意：zzwdsj 的视觉权重/前后景交接/选址搬迁/尺寸自适应、concertb 的乐观冷却
// 与公共流连接未移植（合成单层 32x24 目标上多数不适用或需要协议扩展）。
class PoolRefScheduler : public EvalPoolSchedulerBase {
 public:
  PoolRefScheduler(SchedulerDeps deps, bool hilbert_route,
                   std::uint32_t max_jump)
      : EvalPoolSchedulerBase(deps),
        hilbert_route_(hilbert_route),
        max_jump_(max_jump) {}

  void prepare() override {
    init_common();
    route_.clear();
    if (hilbert_route_) {
      int bits = 0;
      while ((1u << bits) < std::max(width_, height_))
        ++bits;
      if (bits == 0)
        bits = 1;
      std::vector<std::pair<std::uint32_t, std::uint32_t>> keyed;
      keyed.reserve(target_.known_idx.size());
      for (std::uint32_t idx : target_.known_idx) {
        const std::uint32_t x = idx % width_;
        const std::uint32_t y = idx / width_;
        keyed.emplace_back(hilbert_index(x, y, bits), idx);
      }
      std::sort(keyed.begin(), keyed.end());
      for (const auto& kv : keyed)
        route_.push_back(kv.second);
    } else {
      for (std::uint32_t y = target_.bb_y0; y <= target_.bb_y1; ++y) {
        const bool rev = ((y - target_.bb_y0) & 1u) != 0;
        for (std::uint32_t i = 0; i <= target_.bb_x1 - target_.bb_x0; ++i) {
          const std::uint32_t x = rev ? target_.bb_x1 - i : target_.bb_x0 + i;
          const std::uint32_t idx = y * width_ + x;
          if (idx < target_.known.size() && target_.known[idx])
            route_.push_back(idx);
        }
      }
    }
    const std::size_t S = pool_.size();
    slice_begin_.resize(S);
    slice_end_.resize(S);
    cursor_.assign(S, 0);
    for (std::size_t p = 0; p < S; ++p) {
      slice_begin_[p] = route_.size() * p / S;
      slice_end_[p] = route_.size() * (p + 1) / S;
      cursor_[p] = slice_begin_[p];
    }
    done_count_ = 0;
  }

  void step(Tick now) override {
    if (!target_.built || pool_.empty())
      return;
    refresh_suspects();
    if (!guard_ && done_count_ >= target_.known_idx.size())
      enter_guard();
    if (!guard_) {
      for (std::size_t p = 0; p < pool_.size(); ++p) {
        IPainter* painter = pool_[p];
        const SlotView view = painter->view();
        if (!view.bound || view.want_bind || view.retired || view.inflight >= 1)
          continue;
        std::size_t& cur = cursor_[p];
        const std::size_t end = slice_end_[p];
        while (cur < end && done_[route_[cur]])
          ++cur;
        if (cur >= end)
          continue;
        const std::uint32_t idx = route_[cur];
        if (pending_[idx])
          continue;
        if (!painter->ready_for(idx, now, c0_, k_, width_))
          continue;
        submit_op(painter, idx, now);
      }
      return;
    }
    // ---- 守卫：suspects 优先（ref-py 限 96 格，ref-go 全局最近），否则巡逻 ----
    for (std::size_t p = 0; p < pool_.size(); ++p) {
      IPainter* painter = pool_[p];
      const SlotView view = painter->view();
      if (!view.bound || view.want_bind || view.retired || view.inflight >= 1)
        continue;
      const bool has_pos = view.has_projected || view.has_brush;
      const std::uint32_t from =
          view.has_projected ? view.projected_idx : view.brush_idx;
      std::uint32_t best = UINT32_MAX;
      std::uint32_t best_d = UINT32_MAX;
      bool near_unready = false;
      for (std::uint32_t s : suspects_) {
        if (s >= pending_.size() || pending_[s] || done_[s])
          continue;
        std::uint32_t d = 0;
        if (has_pos) {
          const int ax = static_cast<int>(from % width_);
          const int ay = static_cast<int>(from / width_);
          const int bx = static_cast<int>(s % width_);
          const int by = static_cast<int>(s / width_);
          d = static_cast<std::uint32_t>(std::abs(ax - bx) + std::abs(ay - by));
        }
        if (has_pos && max_jump_ != UINT32_MAX && d > max_jump_)
          continue;
        if (!painter->ready_for(s, now, c0_, k_, width_)) {
          near_unready = true;
          continue;
        }
        if (d < best_d) {
          best_d = d;
          best = s;
        }
      }
      if (best != UINT32_MAX) {
        submit_op(painter, best, now);
        continue;
      }
      if (near_unready)
        continue; // 附近有可疑点但还没冷却好：等待，不跑远巡
      if (tiling_.slot_centers.empty())
        continue;
      const auto& centers = tiling_.slot_centers[p % tiling_.slot_centers.size()];
      if (centers.empty())
        continue;
      std::size_t& gc = guard_cursor_[p];
      for (std::size_t tries = 0; tries < centers.size(); ++tries) {
        const std::uint32_t idx = centers[gc % centers.size()];
        if (pending_[idx]) {
          ++gc;
          continue;
        }
        if (!painter->ready_for(idx, now, c0_, k_, width_))
          break;
        if (submit_op(painter, idx, now)) {
          pending_[idx] = 1;
          ++gc;
        }
        break;
      }
    }
  }

  void on_tick(const TickEvent& event) override {
    for (const TickResult& r : event.results) {
      const std::uint32_t idx = r.op.idx;
      if (idx >= pending_.size())
        continue;
      pending_[idx] = 0;
      if (r.status == PaintStatus::Ok && target_.known[idx] &&
          target_.pix[idx] == r.op.color) {
        if (!done_[idx]) {
          done_[idx] = 1;
          ++done_count_;
        }
        suspects_.erase(idx);
      }
    }
  }

 private:
  void enter_guard() {
    guard_ = true;
    const std::uint32_t radius = deps_.board.view().rules.radius;
    tiling_ = build_sonar_tiling(target_, radius, pool_.size());
    guard_cursor_.assign(pool_.size(), 0);
    last_sonar_seen_ = 0;
    first_scan_ = true;
    suspects_.clear();
  }

  void refresh_suspects() {
    const SonarSnapshot snap = deps_.board.sonar_snapshot();
    if (snap.tick.size() < done_.size())
      return;
    std::uint64_t sum = 0;
    for (std::uint32_t p : target_.known_idx)
      sum += snap.tick[p];
    if (!first_scan_ && sum == last_sonar_seen_)
      return;
    first_scan_ = false;
    last_sonar_seen_ = sum;
    for (std::uint32_t p : target_.known_idx) {
      if (snap.tick[p] == 0)
        continue;
      if (snap.color[p] != target_.pix[p]) {
        suspects_.insert(p);
        if (done_[p]) {
          done_[p] = 0;
          if (done_count_)
            --done_count_;
        }
      } else {
        suspects_.erase(p);
      }
    }
  }

  bool hilbert_route_ = false;
  std::uint32_t max_jump_ = UINT32_MAX;
  bool guard_ = false;
  std::vector<std::uint32_t> route_;
  std::vector<std::size_t> slice_begin_, slice_end_, cursor_;
  std::vector<std::size_t> guard_cursor_;
  SonarTiling tiling_;
  std::unordered_set<std::uint32_t> suspects_;
  std::uint64_t last_sonar_seen_ = 0;
  bool first_scan_ = true;
  std::size_t done_count_ = 0;
};

class RefPyScheduler final : public PoolRefScheduler {
 public:
  explicit RefPyScheduler(SchedulerDeps deps)
      : PoolRefScheduler(deps, /*hilbert_route=*/false, /*max_jump=*/96) {}
};

class RefGoScheduler final : public PoolRefScheduler {
 public:
  explicit RefGoScheduler(SchedulerDeps deps)
      : PoolRefScheduler(deps, /*hilbert_route=*/true, /*max_jump=*/UINT32_MAX) {}
};

// chaos-guard：不依赖 token 初始位置分布的单池阈值恢复策略，按合法像素比例
// 在「全铺满」和「sonar+repair」两种模式间切换。
// chaos-guard-p02：在 chaos-guard 上落地 P0-2（zzwdsj Belief + attempted +
//   duty）：观测只接受 tick>=belTick 的记录；OK 结果乐观写入；duty 按目标/非
//   目标显示时间做 2min 半衰判定丢失（5s 下限、ratio 0.5）；阈值合法率改由
//   Belief 重建（未知按不合法），不再依赖 30s 轮询新鲜窗口。
// chaos-guard-v3：在 p02 上把“全铺满/恢复”的选点升级为动态软区域 + 尾部匹配：
//   * 动态软区域：按当前各 token 位置周期性（c0/5 ≈ 0.2s 等效）重算全图
//     Voronoi 归属 owner[idx]（无位置的槽位沿行序均匀取虚拟锚点）；槽位按
//     “本区 d、跨区 d+4+d/5” 的软代价选最近可画点（本区近点始终优先，本区
//     无可画点时可跨区抢占；每归属周期跨区次数上限 = 槽位数 S 仅作安全阀），
//     不写死静态分区。
//   * 尾部匹配：当剩余非 pending 候选 <= tail_k(默认2)×槽位数 时，构造槽位×
//     像素距离矩阵，按距离升序贪心匹配（每槽/每像素至多一次），最小化收尾
//     总跳距，避免多个 token 交叉抢跑与长距离收尾。
//   仍未改守卫模式（step_guard）与瓦片权重（后续 P1-1/P1-3）。
//   1) 初始/恢复模式（all-paint）：所有槽位都找离自己最近的未确认/不合法像素
//      重画；不预分配区域，token 位置散乱时也能工作。第一遍完成后进入守卫。
//   2) 守卫模式（sonar+repair）：所有槽位先修已知错误（suspects），没有错误时
//      轮流到声呐密铺中心重画取观测（每次 OK 落笔都会得到半径 R 的声呐）。
//   3) 实时合法像素比例（声呐快照：target-known 中在新鲜窗口内已观测且颜色
//      正确 / 全部 target-known；未观测或观测过期按不合法算）低于
//      K_ENTER(默认 60%) 时切回恢复模式全铺满，高于 K_EXIT(默认 65%，5%
//      回差防抖) 再回到守卫。默认新鲜窗口 30s 等效时间。
class ChaosGuardScheduler final : public EvalPoolSchedulerBase {
 public:
  explicit ChaosGuardScheduler(SchedulerDeps deps, bool p02 = false,
                               bool soft = false, bool soft_v4 = false)
      : EvalPoolSchedulerBase(deps),
        p02_(p02),
        soft_(soft),
        soft_v4_(soft_v4) {}

  void prepare() override {
    init_common();
    guard_ = false;
    recover_ = false;
    done_count_ = 0;
    lost_count_ = 0;
    first_scan_ = true;
    last_snap_sum_ = 0;
    legal_ratio_ = 0.0;
    suspects_.clear();
    bad_.clear();
    tiling_ = SonarTiling{};
    guard_cursor_.clear();
    enter_at_ = 0.60;
    exit_at_ = 0.65;
    last_event_tick_ = 0;
    fresh_ticks_ = 30 * static_cast<Tick>(deps_.board.view().rules.tps);
    if (const char* e = std::getenv("CHAOS_FRESH_S"))
      fresh_ticks_ = static_cast<Tick>(std::atof(e) *
                                      static_cast<double>(deps_.board.view().rules.tps));
    if (const char* e = std::getenv("CHAOS_K"))
      enter_at_ = std::atof(e);
    if (const char* e = std::getenv("CHAOS_EXIT"))
      exit_at_ = std::atof(e);
    else
      exit_at_ = std::max(enter_at_ + 0.05, enter_at_);
    if (p02_) {
      const std::size_t n = static_cast<std::size_t>(width_) * height_;
      bel_color_.assign(n, 0);
      bel_known_.assign(n, 0);
      bel_tick_.assign(n, 0);
      attempted_.assign(n, 0);
      duty_good_.assign(n, 0.0);
      duty_bad_.assign(n, 0.0);
      duty_match_.assign(n, 0);
      duty_at_.assign(n, 0);
      last_duty_us_ = 0;
      last_refreshed_now_ = 0;
    }
    if (soft_) {
      const std::size_t n = static_cast<std::size_t>(width_) * height_;
      owner_.assign(n, kNoOwner);
      x_of_.resize(n);
      y_of_.resize(n);
      for (std::size_t i = 0; i < n; ++i) {
        x_of_[i] = static_cast<std::uint16_t>(i % width_);
        y_of_[i] = static_cast<std::uint16_t>(i / width_);
      }
      Tick region_div = 5;
      if (const char* e = std::getenv("CHAOS_REGION_DIV"))
        region_div = static_cast<Tick>(
            std::max<long long>(1, std::atoll(e)));
      region_period_ = std::max<Tick>(1, c0_ / region_div);
      last_owner_now_ = 0;
      owners_ready_ = false;
      steals_epoch_ = 0;
      steal_budget_ = std::max<std::size_t>(4, pool_.size());
      if (const char* e = std::getenv("CHAOS_STEAL_BUDGET"))
        steal_budget_ = static_cast<std::size_t>(
            std::max<long long>(0, std::atoll(e)));
      tail_k_ = 2;
      if (const char* e = std::getenv("CHAOS_TAIL_K"))
        tail_k_ = static_cast<std::size_t>(
            std::max(0.0, std::atof(e)));
      steal_base_ = 4;
      steal_pct_ = 20;
      if (const char* e = std::getenv("CHAOS_STEAL_BASE"))
        steal_base_ = static_cast<std::uint32_t>(
            std::max<long long>(0, std::atoll(e)));
      if (const char* e = std::getenv("CHAOS_STEAL_PCT"))
        steal_pct_ = static_cast<std::uint32_t>(
            std::max<long long>(0, std::atoll(e)));
      // 守卫阶段的 suspect 修复也走软区域代价。仅 `chaos-guard-v4` 默认开启
      // （`chaos-guard-v3` 保持归档行为，可用 CHAOS_GUARD_SOFT=1 强制开）。
      guard_soft_ = soft_v4_;
      if (const char* e = std::getenv("CHAOS_GUARD_SOFT"))
        guard_soft_ = std::atoll(e) != 0;
      guard_soft_base_ = steal_base_;
      guard_soft_pct_ = steal_pct_;
      if (const char* e = std::getenv("CHAOS_GUARD_SOFT_BASE"))
        guard_soft_base_ = static_cast<std::uint32_t>(
            std::max<long long>(0, std::atoll(e)));
      if (const char* e = std::getenv("CHAOS_GUARD_SOFT_PCT"))
        guard_soft_pct_ = static_cast<std::uint32_t>(
            std::max<long long>(0, std::atoll(e)));
    }
  }

  void step(Tick now) override {
    if (!target_.built || pool_.empty())
      return;
    if (p02_) {
      // P0-2：Belief 已由 on_tick 的乐观 OK + 单调声呐维护；这里按 0.1s 等效
      // 节流采样 duty，并重建 suspects/bad/legal_ratio（不用 30s 轮询窗口）。
      last_refreshed_now_ = now;
      if (last_duty_us_ == 0 ||
          now - last_duty_us_ >= std::max<Tick>(1, c0_ / 10)) {
        last_duty_us_ = now;
        sample_duty(now);
      }
      refresh_belief();
    } else {
      refresh_snapshot();
    }
    if (!guard_ && done_count_ >= target_.known_idx.size())
      enter_guard();
    if (!guard_)
      step_fill(now);
    else {
      if (!recover_ && legal_ratio_ < enter_at_)
        set_mode(true, now);
      else if (recover_ && legal_ratio_ >= exit_at_)
        set_mode(false, now);
      if (recover_)
        step_recover(now);
      else
        step_guard(now);
    }
  }

  void on_tick(const TickEvent& event) override {
    if (p02_) {
      on_tick_p02(event);
      return;
    }
    if (event.tick > last_event_tick_) last_event_tick_ = event.tick;
    for (const TickResult& r : event.results) {
      const std::uint32_t idx = r.op.idx;
      if (idx >= pending_.size())
        continue;
      pending_[idx] = 0;
      if (r.status == PaintStatus::Ok && target_.known[idx] &&
          target_.pix[idx] == r.op.color) {
        if (!done_[idx]) {
          done_[idx] = 1;
          ++done_count_;
        }
        suspects_.erase(idx);
      }
    }
  }

 private:
  static bool has_pos(const SlotView& view) {
    return view.has_projected || view.has_brush;
  }
  static std::uint32_t pos_of(const SlotView& view) {
    return view.has_projected ? view.projected_idx : view.brush_idx;
  }
  std::uint32_t dist(std::uint32_t a, std::uint32_t b) const {
    const int ax = static_cast<int>(a % width_);
    const int ay = static_cast<int>(a / width_);
    const int bx = static_cast<int>(b % width_);
    const int by = static_cast<int>(b / width_);
    return static_cast<std::uint32_t>(std::abs(ax - bx) + std::abs(ay - by));
  }
  bool idle(const SlotView& view) const {
    return view.bound && !view.want_bind && !view.retired && view.inflight < 1;
  }

  void enter_guard() {
    guard_ = true;
    recover_ = false;
    tiling_ = build_sonar_tiling(target_, deps_.board.view().rules.radius,
                                 pool_.size());
    guard_cursor_.assign(pool_.size(), 0);
    if (std::getenv("CHAOS_DEBUG"))
      std::fprintf(stderr, "[chaos-%s] enter guard (legal=%.1f%% lost=%zu)\n",
                   dbg_tag(), legal_ratio_ * 100.0, lost_count_);
  }

  void set_mode(bool rec, Tick now) {
    if (recover_ == rec)
      return;
    recover_ = rec;
    if (std::getenv("CHAOS_DEBUG"))
      std::fprintf(stderr, "[chaos-%s] t=%.1fs -> %s (legal=%.1f%% lost=%zu)\n",
                   dbg_tag(), static_cast<double>(now) / 1e6,
                   rec ? "RECOVER(all-paint)" : "GUARD(sonar+repair)",
                   legal_ratio_ * 100.0, lost_count_);
  }

  // ---- P0-2（Belief + attempted + duty）----
  double sec() const {
    return static_cast<double>(std::max<Tick>(1, c0_));
  }

  bool needs_belief(std::uint32_t idx) const {
    return !bel_known_[idx] || bel_color_[idx] != target_.pix[idx];
  }

  bool px_lost(std::uint32_t idx) const {
    if (!attempted_[idx] || !needs_belief(idx)) return false;
    return duty_bad_[idx] >= 5.0 * sec() &&
           duty_good_[idx] < 0.5 * duty_bad_[idx];
  }

  void sample_duty(Tick now) {
    const double halfLife = 120.0 * sec();
    const double maxStep = 10.0 * sec();
    for (std::uint32_t idx : target_.known_idx) {
      if (!attempted_[idx]) continue;
      const bool cur = !needs_belief(idx);
      Tick& at = duty_at_[idx];
      if (at == 0) {
        at = now;
        duty_match_[idx] = cur ? 1 : 0;
        continue;
      }
      if (now <= at) continue;
      double dt = static_cast<double>(now - at);
      if (dt > maxStep) dt = maxStep;
      const double f = std::exp2(-dt / halfLife);
      duty_good_[idx] *= f;
      duty_bad_[idx] *= f;
      if (duty_match_[idx])
        duty_good_[idx] += dt;
      else
        duty_bad_[idx] += dt;
      at = now;
      duty_match_[idx] = cur ? 1 : 0;
    }
  }

  void on_tick_p02(const TickEvent& event) {
    if (event.tick > last_event_tick_) last_event_tick_ = event.tick;
    const std::size_t n = target_.known.size();

    for (const TickResult& r : event.results) {
      const std::uint32_t idx = r.op.idx;
      if (idx >= pending_.size()) continue;
      pending_[idx] = 0;
      if (r.status == PaintStatus::Ok && idx < n && target_.known[idx] &&
          r.op.color != 0) {
        // 与 zzwdsj client.go OK 分支一致：服务器已接受，乐观写入 Belief
        bel_color_[idx] = r.op.color;
        bel_known_[idx] = 1;
        if (event.tick > bel_tick_[idx]) bel_tick_[idx] = event.tick;
        attempted_[idx] = 1;
      }
    }
    // 声呐观测：接受 tick >= 本地 Belief 的记录（旧观测不倒退覆盖）
    const SonarSnapshot snap = deps_.board.sonar_snapshot();
    if (snap.width == width_ && snap.height == height_ &&
        snap.tick.size() == n && snap.color.size() == n) {
      for (std::uint32_t idx : target_.known_idx) {
        const Tick t = snap.tick[idx];
        if (t == 0 || t < bel_tick_[idx]) continue;
        const std::uint32_t col = snap.color[idx];
        if (col == 0) continue;
        if (bel_known_[idx] && bel_tick_[idx] == t && bel_color_[idx] == col)
          continue;
        bel_tick_[idx] = t;
        bel_color_[idx] = col;
        bel_known_[idx] = 1;
      }
    }
  }

  void refresh_belief() {
    std::size_t correct = 0, legal = 0, lost = 0;
    suspects_.clear();
    bad_.clear();
    bad_.reserve(target_.known_idx.size());
    for (std::uint32_t p : target_.known_idx) {
      const bool ok = !needs_belief(p);
      done_[p] = ok ? 1 : 0;
      if (ok) {
        ++correct;
        // 阈值仍需“新鲜且正确”：Belief 本身不设过期（zzwdsj 的 needsPixel
        // 只判已知颜色），但在持续覆盖下未再观测的旧正确值不可当实时合法，
        // 否则观测空档会让合法率虚高、60% 恢复阈值永远不触发。
        const bool fresh =
            last_event_tick_ != 0 && bel_tick_[p] != 0 &&
            last_event_tick_ >= bel_tick_[p] &&
            last_event_tick_ - bel_tick_[p] <= fresh_ticks_;
        if (fresh) {
          ++legal;
        } else {
          // 过期但 Belief 仍正确的像素也要进 bad_：否则大画布首遍耗时
          // > 新鲜窗口时合法率会跌破阈值进入 RECOVER，但 bad_ 里只有
          // 未知/错误像素、没有可执行任务，调度器永久空转（实测 64×48
          // 首遍 45s 时触发）。把过期像素当作“待重新观测”重画即可刷新
          // 新鲜度与声呐，恢复后合法率回升回 GUARD。
          bad_.push_back(p);
        }
      } else {
        bad_.push_back(p);
        if (bel_known_[p]) {
          suspects_.insert(p);
          if (px_lost(p)) ++lost;
        }
      }
    }
    done_count_ = correct;
    lost_count_ = lost;
    legal_ratio_ = target_.known_idx.empty()
                       ? 1.0
                       : static_cast<double>(legal) /
                             static_cast<double>(target_.known_idx.size());
  }

  // 刷新声呐快照：维护 suspects（已观测且错）、bad（未观测或错）、合法比例。
  void refresh_snapshot() {
    const SonarSnapshot snap = deps_.board.sonar_snapshot();
    if (snap.tick.size() < done_.size())
      return;
    std::uint64_t sum = 0;
    for (std::uint32_t p : target_.known_idx)
      sum += snap.tick[p];
    if (!first_scan_ && sum == last_snap_sum_)
      return;
    first_scan_ = false;
    last_snap_sum_ = sum;
    std::size_t legal = 0;
    suspects_.clear();
    bad_.clear();
    bad_.reserve(target_.known_idx.size());
    for (std::uint32_t p : target_.known_idx) {
      const bool seen = snap.tick[p] != 0;
      const bool fresh =
          !seen || last_event_tick_ == 0 ||
          (last_event_tick_ >= snap.tick[p] &&
           last_event_tick_ - snap.tick[p] <= fresh_ticks_);
      if (!seen || !fresh) {
        // 未观测或观测已过期：按“不合法/待重画”处理，避免陈旧声呐把
        // 已被覆盖的像素误判为合法。
        bad_.push_back(p);
        continue;
      }
      if (snap.color[p] == target_.pix[p]) {
        ++legal;
        suspects_.erase(p);
      } else {
        suspects_.insert(p);
        bad_.push_back(p);
        if (done_[p]) {
          done_[p] = 0;
          if (done_count_)
            --done_count_;
        }
      }
    }
    legal_ratio_ = target_.known_idx.empty()
                       ? 1.0
                       : static_cast<double>(legal) /
                             static_cast<double>(target_.known_idx.size());
  }

  // ---- 动态软区域 + 尾部匹配（v3）----
  bool ready_limit(const SlotView& v, Tick now, bool& bounded,
                   std::int64_t& max_d) const {
    // 与 TokenPainter::ready_for 等价：可画性随曼哈顿距离单调变差，因此
    // 当前只有 d <= max_d 的目标可立即提交（bounded=false 表示任意距离）。
    if (!v.bound || v.not_before > now) return false;
    if (!v.has_projected) {
      bounded = false;
      max_d = 0;
      return true;
    }
    if (now < v.projected_time) return false;
    const Tick elapsed = now - v.projected_time;
    if (elapsed < c0_) return false;
    if (k_ == 0) {
      bounded = false;
      max_d = 0;
      return true;
    }
    bounded = true;
    max_d = static_cast<std::int64_t>(elapsed - c0_) /
            static_cast<std::int64_t>(k_);
    return true;
  }

  std::uint32_t mdist(std::uint32_t ax, std::uint32_t ay,
                      std::uint32_t bx, std::uint32_t by) const {
    return static_cast<std::uint32_t>(std::abs(static_cast<int>(ax) -
                                               static_cast<int>(bx)) +
                                      std::abs(static_cast<int>(ay) -
                                               static_cast<int>(by)));
  }

  std::uint32_t pdist(std::uint32_t from, std::uint32_t idx) const {
    return mdist(x_of_[from], y_of_[from], x_of_[idx], y_of_[idx]);
  }

  // 没有位置的槽位（刚绑定/异常重绑）用沿行序均匀分布的虚拟锚点代替，
  // 避免所有槽位都堆在 (0,0) 导致归属退化。
  std::uint32_t anchor_pos(std::size_t p, const SlotView& v) const {
    if (has_pos(v)) return pos_of(v);
    const std::size_t n = x_of_.size();
    const std::size_t S = std::max<std::size_t>(1, pool_.size());
    if (n == 0) return 0;
    return static_cast<std::uint32_t>(((p * n) / S) % n);
  }

  void refresh_owners(Tick now, bool force) {
    if (!force && owners_ready_ && now >= last_owner_now_ &&
        now - last_owner_now_ < region_period_)
      return;
    const std::size_t n = owner_.size();
    owner_.assign(n, kNoOwner);
    struct Anchor {
      std::size_t slot;
      std::uint32_t pos;
    };
    std::vector<Anchor> anchors;
    anchors.reserve(pool_.size());
    for (std::size_t p = 0; p < pool_.size(); ++p) {
      const SlotView v = pool_[p]->view();
      if (!v.bound || v.want_bind || v.retired) continue;
      anchors.push_back({p, anchor_pos(p, v)});
    }
    owners_ready_ = true;
    last_owner_now_ = now;
    steals_epoch_ = 0;
    if (anchors.empty()) return;
    for (std::uint32_t idx : target_.known_idx) {
      const std::uint32_t ix = x_of_[idx];
      const std::uint32_t iy = y_of_[idx];
      std::uint32_t best_d = UINT32_MAX;
      std::size_t best_slot = 0;
      for (const Anchor& a : anchors) {
        const std::uint32_t d =
            mdist(ix, iy, x_of_[a.pos], y_of_[a.pos]);
        if (d < best_d || (d == best_d && a.slot < best_slot)) {
          best_d = d;
          best_slot = a.slot;
        }
      }
      owner_[idx] = static_cast<std::uint16_t>(best_slot);
    }
  }

  const char* dbg_tag() const {
    return soft_v4_ ? "v4" : (soft_ ? "v3" : (p02_ ? "p02" : "v1"));
  }

  std::uint32_t steal_cost(std::uint32_t d) const {
    // 软区域：跨区候选有效代价 = d + base + d*pct/100（默认 4 + 20%）。
    return d + steal_base_ + d * steal_pct_ / 100;
  }

  struct SoftSlot {
    std::size_t p;
    SlotView v;
    std::uint32_t from;
    bool has_from;
    bool can;
    bool bounded;
    std::int64_t max_d;
  };

  // 动态软区域派发（soft_）：优先本 Voronoi 区域最近可画点，否则跨区抢占；
  // 剩余候选 <= tail_k_×槽位数 时改用全局贪心匹配收尾。
  std::size_t soft_select_and_submit(
      Tick now, const std::vector<std::uint32_t>& cand,
      std::uint32_t steal_base = UINT32_MAX,
      std::uint32_t steal_pct = UINT32_MAX, bool use_tail = true) {
    if (cand.empty() || pool_.empty()) return 0;
    if (steal_base == UINT32_MAX) steal_base = steal_base_;
    if (steal_pct == UINT32_MAX) steal_pct = steal_pct_;
    refresh_owners(now, false);

    std::vector<SoftSlot> slots;
    slots.reserve(pool_.size());
    for (std::size_t p = 0; p < pool_.size(); ++p) {
      const SlotView v = pool_[p]->view();
      if (!idle(v)) continue;
      SoftSlot s;
      s.p = p;
      s.v = v;
      s.has_from = has_pos(v);
      s.from = s.has_from ? pos_of(v) : 0;
      bool bounded = false;
      std::int64_t max_d = 0;
      s.can = ready_limit(v, now, bounded, max_d);
      s.bounded = bounded;
      s.max_d = max_d;
      slots.push_back(s);
    }
    if (slots.empty()) return 0;
    std::size_t sent = 0;

    // ---- 尾部：全局贪心匹配（距离升序，每槽/每像素至多一次）----
    if (use_tail && tail_k_ > 0 && cand.size() <= tail_k_ * pool_.size()) {
      struct Pair {
        std::uint32_t d;
        std::uint32_t si;
        std::uint32_t idx;
      };
      std::vector<Pair> pairs;
      pairs.reserve(slots.size() * cand.size());
      for (std::size_t si = 0; si < slots.size(); ++si) {
        const SoftSlot& s = slots[si];
        if (!s.can) continue;
        for (std::uint32_t idx : cand) {
          if (pending_[idx]) continue;
          const std::uint32_t d = s.has_from ? pdist(s.from, idx) : idx;
          if (s.bounded && static_cast<std::int64_t>(d) > s.max_d) continue;
          pairs.push_back({d, static_cast<std::uint32_t>(si), idx});
        }
      }
      std::sort(pairs.begin(), pairs.end(),
                [](const Pair& a, const Pair& b) {
                  if (a.d != b.d) return a.d < b.d;
                  if (a.si != b.si) return a.si < b.si;
                  return a.idx < b.idx;
                });
      std::vector<std::uint8_t> used_slot(slots.size(), 0);
      // 像素已在本轮被匹配/已被看过的标记（cand 无重复）
      std::vector<std::uint8_t> taken(target_.known.size(), 0);
      for (const Pair& pr : pairs) {
        if (used_slot[pr.si] || taken[pr.idx] || pending_[pr.idx]) continue;
        IPainter* painter = pool_[slots[pr.si].p];
        if (!painter->ready_for(pr.idx, now, c0_, k_, width_)) continue;
        used_slot[pr.si] = 1;
        taken[pr.idx] = 1;
        if (submit_op(painter, pr.idx, now)) ++sent;
      }
      return sent;
    }

    // ---- 常规：软区域代价选择（本区 d，跨区 d + 惩罚），跨区预算作安全阀 ----
    for (const SoftSlot& s : slots) {
      if (!s.can) continue;
      std::uint32_t best = UINT32_MAX;
      std::uint32_t best_cost = UINT32_MAX;
      bool best_own = false;
      const bool can_steal = steals_epoch_ < steal_budget_;
      for (std::uint32_t idx : cand) {
        if (pending_[idx]) continue;
        const std::uint32_t d = s.has_from ? pdist(s.from, idx) : idx;
        if (s.bounded && static_cast<std::int64_t>(d) > s.max_d) continue;
        const bool own = static_cast<std::size_t>(owner_[idx]) == s.p;
        if (!own && !can_steal) continue;
        const std::uint32_t cost =
            own ? d : d + steal_base + d * steal_pct / 100;
        if (cost < best_cost || (cost == best_cost && own && !best_own)) {
          best_cost = cost;
          best = idx;
          best_own = own;
        }
      }
      if (best == UINT32_MAX) continue;
      IPainter* painter = pool_[s.p];
      if (painter->ready_for(best, now, c0_, k_, width_) &&
          submit_op(painter, best, now)) {
        ++sent;
        if (!best_own) ++steals_epoch_;
      }
    }
    return sent;
  }

  // 初始全铺满：每个槽位选离当前位置最近的未完成像素（不预分区）。
  void step_fill(Tick now) {
    if (soft_) {
      std::vector<std::uint32_t> cand;
      cand.reserve(target_.known_idx.size());
      for (std::uint32_t idx : target_.known_idx)
        if (!done_[idx] && !pending_[idx]) cand.push_back(idx);
      soft_select_and_submit(now, cand);
      return;
    }
    for (std::size_t p = 0; p < pool_.size(); ++p) {
      IPainter* painter = pool_[p];
      const SlotView view = painter->view();
      if (!idle(view)) continue;
      const bool hp = has_pos(view);
      const std::uint32_t from = hp ? pos_of(view) : 0;
      std::uint32_t best = UINT32_MAX;
      std::uint32_t best_d = UINT32_MAX;
      for (std::uint32_t idx : target_.known_idx) {
        if (done_[idx] || pending_[idx] || !target_.known[idx]) continue;
        const std::uint32_t d = hp ? dist(from, idx) : idx;
        if (best == UINT32_MAX || d < best_d) {
          best = idx;
          best_d = d;
        }
      }
      if (best == UINT32_MAX) continue;
      if (!painter->ready_for(best, now, c0_, k_, width_)) continue;
      submit_op(painter, best, now);
    }
  }

  // 恢复模式：所有槽位找最近的 bad 像素（未知/错误）重画。
  void step_recover(Tick now) {
    if (soft_) {
      std::vector<std::uint32_t> cand;
      cand.reserve(bad_.size());
      for (std::uint32_t idx : bad_)
        if (idx < done_.size() && target_.known[idx] && !pending_[idx])
          cand.push_back(idx);
      soft_select_and_submit(now, cand);
      return;
    }
    if (bad_.empty()) return;
    for (std::size_t p = 0; p < pool_.size(); ++p) {
      IPainter* painter = pool_[p];
      const SlotView view = painter->view();
      if (!idle(view)) continue;
      const bool hp = has_pos(view);
      const std::uint32_t from = hp ? pos_of(view) : 0;
      std::uint32_t best = UINT32_MAX;
      std::uint32_t best_d = UINT32_MAX;
      for (std::uint32_t idx : bad_) {
        if (pending_[idx] || idx >= done_.size() || !target_.known[idx])
          continue;
        if (!painter->ready_for(idx, now, c0_, k_, width_)) continue;
        const std::uint32_t d = hp ? dist(from, idx) : idx;
        if (best == UINT32_MAX || d < best_d) {
          best = idx;
          best_d = d;
        }
      }
      if (best == UINT32_MAX) continue;
      submit_op(painter, best, now);
    }
  }

  // 守卫模式：先修最近 suspect；没有 suspect 时到声呐密铺中心巡逻。
  void step_guard(Tick now) {
    bool any_suspect = false;
    for (std::uint32_t s : suspects_)
      if (s < pending_.size() && !pending_[s] && !done_[s]) {
        any_suspect = true;
        break;
      }
    // 试验：守卫的 suspect 修复也走软区域（本区 d / 跨区 d+惩罚），
    // 替代 v1 的「每槽纯最近 suspect」。仅当 CHAOS_GUARD_SOFT=1 时启用。
    if (soft_ && guard_soft_ && any_suspect) {
      std::vector<std::uint32_t> cand;
      cand.reserve(suspects_.size());
      for (std::uint32_t s : suspects_)
        if (s < pending_.size() && !pending_[s] && !done_[s]) cand.push_back(s);
      if (!cand.empty()) {
        soft_select_and_submit(now, cand, guard_soft_base_,
                               guard_soft_pct_, /*use_tail=*/false);
        // 有 suspect 时不跑远巡（保持 v1 语义）：本轮无可画就等待
        return;
      }
    }
    for (std::size_t p = 0; p < pool_.size(); ++p) {
      IPainter* painter = pool_[p];
      const SlotView view = painter->view();
      if (!idle(view)) continue;
      const bool hp = has_pos(view);
      const std::uint32_t from = hp ? pos_of(view) : 0;
      if (any_suspect) {
        std::uint32_t best = UINT32_MAX;
        std::uint32_t best_d = UINT32_MAX;
        for (std::uint32_t s : suspects_) {
          if (s >= pending_.size() || pending_[s] || done_[s]) continue;
          const std::uint32_t d = hp ? dist(from, s) : s;
          if (best == UINT32_MAX || d < best_d) {
            best = s;
            best_d = d;
          }
        }
        if (best != UINT32_MAX &&
            painter->ready_for(best, now, c0_, k_, width_)) {
          submit_op(painter, best, now);
          continue;
        }
        // 有 suspect 但在冷却中：等待，不跑远巡
        if (best != UINT32_MAX) continue;
      }
      if (tiling_.slot_centers.empty()) continue;
      const auto& centers =
          tiling_.slot_centers[p % tiling_.slot_centers.size()];
      if (centers.empty()) continue;
      std::size_t& gc = guard_cursor_[p];
      for (std::size_t tries = 0; tries < centers.size(); ++tries) {
        const std::uint32_t idx = centers[gc % centers.size()];
        if (pending_[idx]) {
          ++gc;
          continue;
        }
        if (!painter->ready_for(idx, now, c0_, k_, width_))
          break;
        if (submit_op(painter, idx, now)) {
          pending_[idx] = 1;
          ++gc;
        }
        break;
      }
    }
  }

  static constexpr std::uint16_t kNoOwner = 0xFFFF;
  bool p02_ = false;
  bool soft_ = false;
  bool soft_v4_ = false;
  bool guard_ = false;
  bool recover_ = false;
  std::size_t done_count_ = 0;
  std::size_t lost_count_ = 0;
  double legal_ratio_ = 0.0;
  double enter_at_ = 0.60;
  double exit_at_ = 0.65;
  std::uint64_t last_snap_sum_ = 0;
  Tick last_event_tick_ = 0;
  Tick fresh_ticks_ = 0;
  bool first_scan_ = true;
  SonarTiling tiling_;
  std::vector<std::size_t> guard_cursor_;
  std::unordered_set<std::uint32_t> suspects_;
  std::vector<std::uint32_t> bad_;

  // P0-2 状态：Belief(color,tick) + attempted + duty。下标为像素 idx。
  std::vector<std::uint32_t> bel_color_;
  std::vector<std::uint8_t> bel_known_;
  std::vector<Tick> bel_tick_;
  std::vector<std::uint8_t> attempted_;
  std::vector<double> duty_good_, duty_bad_;
  std::vector<std::uint8_t> duty_match_;
  std::vector<Tick> duty_at_;
  Tick last_duty_us_ = 0;
  Tick last_refreshed_now_ = 0;

  // v3 动态软区域 + 尾部匹配状态
  Tick region_period_ = 0;
  Tick last_owner_now_ = 0;
  bool owners_ready_ = false;
  std::size_t steals_epoch_ = 0;
  std::size_t steal_budget_ = 0;
  std::size_t tail_k_ = 2;
  std::uint32_t steal_base_ = 4;
  std::uint32_t steal_pct_ = 20;
  // 试验：守卫 suspect 修复走软区域（CHAOS_GUARD_SOFT=1 启用）
  bool guard_soft_ = false;
  std::uint32_t guard_soft_base_ = 4;
  std::uint32_t guard_soft_pct_ = 20;
  std::vector<std::uint16_t> owner_;
  std::vector<std::uint16_t> x_of_, y_of_;
};

// ===========================================================================
// full-go：zzwdsj/LGS-Paintboard-2027-GPT-plan 的完整调度层移植（测评专用）
//
// 与 ref-go 的区别：ref-go 只移植了“Hilbert 切片 + 单池 + 全局最近修复”。
// full-go 对应原仓库 internal/pb/sched.go 的 Engine：
//   * 双层目标：前景按 Hilbert 排、背景按到前景的 8 邻距离环排并按 block
//     轮转分给背景 token（BuildLayeredTarget / orderBackgroundByDistance）
//   * 前景按 6 条“笔画”做 6-seed k-means 聚类（每条线本地 Hilbert 序），
//     再切成工作区、通常每 token 一区；工作区 4 邻接成 workAdj，
//     rebuildAid 级联协防（aidMaxDepth=3、aidPerRegion=2、预算 n/3）
//   * 瓦片（bbox/10，≥4px）视觉权重 w = n + 2×描边像素；
//     damaged = 错误 ≥3 且 ≥20%；VisualScore = 完成比例 − 受损权重占比
//   * Belief（已知颜色 + 观测 tick）+ attempted + duty 衰减
//     （半衰 2min、bad ≥5s 且 good<0.5×bad 才判丢；用 c0_ 作 1s 等效缩放）
//   * desiredFGTokens：VisualScore 0.9→1 线性把 token 从前景交接给背景，
//     最少保留 10% 修前景；被覆盖时分数下降自动拉回
//   * choose：scout → aid 区 → 本区 → 受损瓦片拍卖（按权降序 + c0+k·d
//     选最便宜像素）→ 本层兜底（已知错色）；背景 token 走 chunk block 迭代，
//     块内最近优先；scout 巡检被争夺区；chooseSurvey / readyNearby /
//     readyVisibleForeground / survey loan 低槽位分支按原逻辑保留
//     （原 lowTokenPool 条件：分层且 token 数 ≥50，故 40 槽测评里不启用）
//   * 适配：原 fg/bg 来自 logo 轮廓，这里把 known 中的众数色当背景、其余为
//     前景（全一色退化单层 = BuildTarget）；caption 带 / place.go 选址搬迁 /
//     sizing.go 尺寸自适应属于 Bot 层、依赖可变目标或公共流，在固定离线目标
//     上不适用，未做（LongLosingRegions 所需的 lose_since/at 已记录）。
// ===========================================================================
class FullGoScheduler final : public EvalPoolSchedulerBase {
 public:
  explicit FullGoScheduler(SchedulerDeps deps) : EvalPoolSchedulerBase(deps) {}

  void prepare() override {
    init_common();
    const std::uint32_t W = width_, H = height_;
    const std::size_t n = static_cast<std::size_t>(W) * H;
    bel_.assign(n, 0);
    bel_known_.assign(n, 0);
    bel_tick_.assign(n, 0);
    order_.clear();
    pos_of_.assign(n, -1);
    fgN_ = 0;
    layered_ = false;

    // ---- 分层：known 中出现最多的颜色视作背景，其余是前景 ----
    std::unordered_map<std::uint32_t, std::size_t> counts;
    std::uint32_t bg_color = 0;
    std::size_t bg_count = 0;
    bool have = false;
    for (std::uint32_t idx : target_.known_idx) {
      const std::size_t c = ++counts[target_.pix[idx]];
      if (!have || c > bg_count) {
        have = true;
        bg_count = c;
        bg_color = target_.pix[idx];
      }
    }
    int pow2 = 0;
    while ((1u << pow2) < std::max(W, H)) ++pow2;
    if (pow2 == 0) pow2 = 1;
    auto hkey = [&](std::uint32_t idx) {
      return hilbert_index(idx % W, idx / W, pow2);
    };

    std::vector<std::uint32_t> fg, bg;
    for (std::uint32_t idx : target_.known_idx) {
      if (target_.pix[idx] == bg_color)
        bg.push_back(idx);
      else
        fg.push_back(idx);
    }
    layered_ = !fg.empty() && !bg.empty();
    if (!layered_) {
      fg.clear();
      bg.clear();
      for (std::uint32_t idx : target_.known_idx) fg.push_back(idx);
      std::sort(fg.begin(), fg.end(), [&](std::uint32_t a, std::uint32_t b) {
        const std::uint32_t ka = hkey(a), kb = hkey(b);
        return ka != kb ? ka < kb : a < b;
      });
      order_ = fg;
      fgN_ = order_.size();
    } else {
      std::sort(fg.begin(), fg.end(), [&](std::uint32_t a, std::uint32_t b) {
        const std::uint32_t ka = hkey(a), kb = hkey(b);
        return ka != kb ? ka < kb : a < b;
      });
      // 背景按到前景的 8 邻距离成环；被前景围住的 pocket 最先
      std::vector<std::uint8_t> is_bg(n, 0), reached(n, 0);
      for (std::uint32_t idx : bg) is_bg[idx] = 1;
      int bx0 = (int)W, by0 = (int)H, bx1 = -1, by1 = -1;
      for (std::uint32_t idx : bg) {
        const int x = idx % W, y = idx / W;
        bx0 = std::min(bx0, x); by0 = std::min(by0, y);
        bx1 = std::max(bx1, x); by1 = std::max(by1, y);
      }
      std::deque<int32_t> q;
      auto seed = [&](int x, int y) {
        if (x < 0 || y < 0 || x >= (int)W || y >= (int)H) return;
        const int32_t id = y * (int)W + x;
        if (!is_bg[id] || reached[id]) return;
        reached[id] = 1;
        q.push_back(id);
      };
      for (int x = bx0; x <= bx1; ++x) { seed(x, by0); seed(x, by1); }
      for (int y = by0; y <= by1; ++y) { seed(bx0, y); seed(bx1, y); }
      static const int d4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
      for (std::size_t head = 0; head < q.size(); ++head) {
        const int cx = q[head] % (int)W, cy = q[head] / (int)W;
        for (const auto& d : d4) seed(cx + d[0], cy + d[1]);
      }
      std::vector<int32_t> dist(n, -1);
      q.clear();
      for (std::uint32_t idx : fg)
        if (dist[idx] < 0) { dist[idx] = 0; q.push_back((int32_t)idx); }
      for (std::size_t head = 0; head < q.size(); ++head) {
        const int cx = q[head] % (int)W, cy = q[head] / (int)W;
        const int32_t nd = dist[q[head]] + 1;
        for (int dy = -1; dy <= 1; ++dy) {
          for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const int nx = cx + dx, ny = cy + dy;
            if (nx < 0 || ny < 0 || nx >= (int)W || ny >= (int)H) continue;
            const int32_t ni = ny * (int)W + nx;
            if (dist[ni] < 0) { dist[ni] = nd; q.push_back(ni); }
          }
        }
      }
      std::sort(bg.begin(), bg.end(), [&](std::uint32_t a, std::uint32_t b) {
        const int32_t ra = reached[a] ? dist[a] : -1;
        const int32_t rb = reached[b] ? dist[b] : -1;
        if (ra != rb) return ra < rb;
        const std::uint32_t ka = hkey(a), kb = hkey(b);
        return ka != kb ? ka < kb : a < b;
      });
      order_.reserve(fg.size() + bg.size());
      order_.insert(order_.end(), fg.begin(), fg.end());
      order_.insert(order_.end(), bg.begin(), bg.end());
      fgN_ = fg.size();
    }
    for (std::size_t pos = 0; pos < order_.size(); ++pos)
      pos_of_[order_[pos]] = (int32_t)pos;

    attempted_.assign(fgN_, 0);
    duty_good_.assign(fgN_, 0.0);
    duty_bad_.assign(fgN_, 0.0);
    duty_match_.assign(fgN_, 0);
    duty_at_.assign(fgN_, 0);
    regs_.clear();
    reg_order_.clear();
    pos_reg_.assign(fgN_, -1);
    for (auto& l : line_pos_) l.clear();
    line_of_.assign(fgN_, -1);
    pos_work_.assign(fgN_, -1);
    work_.clear();
    work_pos_all_.clear();
    work_quota_ = -1;
    survey_mature_ = false;
    survey_loan_at_ = 0;
    survey_check_at_ = 0;

    buildRegions();
    const int poolN = static_cast<int>(pool_.size());
    fg_tokens_ = poolN;
    last_n_ = poolN;
    score_ = 0.0;
    repartition();
    tiling_ = build_sonar_tiling(target_, deps_.board.view().rules.radius,
                                 pool_.size());

  }

  void step(Tick now) override {
    if (!target_.built || pool_.empty()) return;
    now_ = now;
    // 测评回环的 step 频率远高于线上 8ms 一拍：把 VisualScore/协防重算
    // 按 c0/10（0.1s 等效）节流，避免 exp2/分配开销把模拟时间拖慢。
    if (last_refresh_ == 0 ||
        now - last_refresh_ >= std::max<Tick>(1, c0_ / 10)) {
      last_refresh_ = now;
      refreshQuota();
    }
    const std::size_t n = pool_.size();
    const bool lowPool = lowTokenPool();
    const bool shortAssist = lowPool && survey_mature_ && score_ < 1.0;
    for (std::size_t p = 0; p < n; ++p) {
      IPainter* painter = pool_[p];
      if (!painter) continue;
      const SlotView view = painter->view();
      if (!view.bound || view.want_bind || view.retired || view.inflight >= 1)
        continue;
      if (view.not_before > now) continue;
      if (view.has_projected && now < view.projected_time + c0_) continue;
      std::int32_t pos = choose((int)p, view, now);
      if (pos < 0 && lowPool && role_[p].scout)
        pos = chooseSurvey((int)p, view, now);
      if (pos < 0 && shortAssist && view.has_projected &&
          role_[p].layer_start >= fgN_)
        pos = readyVisibleForeground((int)p, view, now);
      if (pos < 0 && lowPool && survey_mature_ &&
          scoutCrewSize((int)n) <= 3 && view.has_projected &&
          role_[p].layer_start >= fgN_ &&
          (survey_loan_at_ == 0 ||
           (now >= survey_loan_at_ && now - survey_loan_at_ >= 9 * c0_))) {
        pos = chooseSurvey((int)p, view, now);
        if (pos >= 0) survey_loan_at_ = now;
      }
      if (pos < 0) pos = patrolPick((int)p, painter, view, now);
      if (pos < 0) continue;
      std::uint32_t idx = order_[pos];
      if (!painter->ready_for(idx, now, c0_, k_, width_)) {
        // 原版只在低槽位池里用 readyNearby 换 2 格内可画的同层像素
        bool switched = false;
        if (lowPool && !role_[p].scout) {
          const std::int32_t near = readyNearby((int)p, view, now);
          if (near >= 0) {
            pos = near;
            idx = order_[pos];
            switched = true;
          }
        }
        if (!switched || !painter->ready_for(idx, now, c0_, k_, width_))
          continue;
      }
      if (pending_[idx]) continue;
      if (submit_op(painter, idx, now)) pending_[idx] = 1;
    }
  }

  void on_tick(const TickEvent& event) override {
    // 结果（OK 乐观写入 Belief；BAD/COOLING 原版也只计数/记 NotBefore）
    const std::size_t n = pos_of_.size();
    for (const TickResult& r : event.results) {
      const std::uint32_t idx = r.op.idx;
      if (idx >= n) continue;
      pending_[idx] = 0;
      if (r.status == PaintStatus::Ok && r.op.color != 0) {
        bel_[idx] = r.op.color;
        bel_known_[idx] = 1;
        if (event.tick > bel_tick_[idx]) bel_tick_[idx] = event.tick;
        const std::int32_t pos = pos_of_[idx];
        if (pos >= 0 && (std::size_t)pos < fgN_)
          attempted_[pos] = 1;
      }
    }
    // 声呐观测：与原 Board.ApplySonar 相同，跳过颜色 0（空画布/越界）
    const SonarSnapshot snap = deps_.board.sonar_snapshot();
    if (snap.width == width_ && snap.height == height_ &&
        snap.tick.size() == n && snap.color.size() == n) {
      for (std::uint32_t idx : target_.known_idx) {
        const Tick t = snap.tick[idx];
        if (t == 0 || t <= bel_tick_[idx]) continue;
        const std::uint32_t col = snap.color[idx];
        if (col == 0) continue;
        bel_tick_[idx] = t;
        bel_[idx] = col;
        bel_known_[idx] = 1;
      }
    }
  }

 private:
  // 对应 pb.Target 的排序视图：pos 0..fgN_-1 前景（Hilbert），其后背景（环序）
  std::vector<std::uint32_t> order_;
  std::vector<std::int32_t> pos_of_;
  std::size_t fgN_ = 0;
  bool layered_ = false;

  // 对应 pb.Board 的 Belief
  std::vector<std::uint32_t> bel_;
  std::vector<std::uint8_t> bel_known_;
  std::vector<Tick> bel_tick_;

  // 前景瓦片（对应 Engine.reg*：regN/regW/regBad/damaged/regOrder/regPos）
  struct FgTile {
    int n = 0, w = 0, bad = 0;
    bool damaged = false;
    std::vector<std::int32_t> pos;
  };
  std::vector<FgTile> regs_;
  std::vector<int> reg_order_;
  std::vector<int> pos_reg_;
  std::vector<std::uint8_t> attempted_; // fg pos -> 曾成功画过
  double score_ = 1.0;

  // duty 衰减（对应 dutyGood/dutyBad/dutyMatch/dutyAt）
  std::vector<double> duty_good_, duty_bad_;
  std::vector<std::uint8_t> duty_match_;
  std::vector<Tick> duty_at_;

  // 六条“笔画”与工作区（对应 lineOf/linePos、work*）
  std::array<std::vector<std::int32_t>, 6> line_pos_;
  std::vector<std::int8_t> line_of_;
  struct WorkRegion {
    std::vector<std::int32_t> pos;
    std::vector<int> adj;
    bool fast = false;
    int lost = 0;
    Tick lose_since = 0, lose_at = 0;
  };
  std::vector<WorkRegion> work_;
  std::vector<std::int16_t> pos_work_;
  std::vector<std::int32_t> work_pos_all_;
  int work_quota_ = -1;

  // token 调度字段（对应 pb.Token 的调度部分）
  struct Role {
    bool scout = false;
    int region = -1;
    int aid = -1;
    std::size_t layer_start = 0, layer_end = 0;
    std::size_t chunk_start = 0, chunk_end = 0;
    int chunk_block = 0, chunk_stride = 0;
  };
  std::vector<Role> role_;
  int fg_tokens_ = 0;
  int last_n_ = 0;
  Tick now_ = 0;
  Tick last_refresh_ = 0;
  bool survey_mature_ = false;
  Tick survey_check_at_ = 0, survey_loan_at_ = 0;
  // 测评适配：离线模拟服务端没有公共画面流，只有成功落笔才回传声呐；
  // zzwdsj 线上靠公共流发现覆盖，这里用“空闲时按声呐密铺中心重绘取声呐”等价
  SonarTiling tiling_;

  // ---- 时间换算：c0_ 在协议里是 1 秒等效（eval 按 scale 缩放） ----
  double sec() const {
    return static_cast<double>(std::max<Tick>(1, c0_));
  }

  bool needsPixel(std::int32_t pos) const {
    const std::uint32_t idx = order_[pos];
    return !bel_known_[idx] || bel_[idx] != target_.pix[idx];
  }

  bool lowTokenPool() const { return layered_ && pool_.size() >= 50; }

  int scoutCrewSize(int n) const {
    if (n < 8) return 0;
    int s = n / 16;
    if (s < 1) s = 1;
    if (s > 4) s = 4;
    return s;
  }

  // ---- 目标分层后的瓦片 / 六线 ----
  bool isStrokeEdge(std::int32_t pos) const {
    const std::uint32_t W = width_, H = height_;
    const std::uint32_t idx = order_[pos];
    const int x = idx % W, y = idx / W;
    const std::uint32_t want = target_.pix[idx];
    static const int d4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    for (const auto& d : d4) {
      const int nx = x + d[0], ny = y + d[1];
      if (nx < 0 || ny < 0 || nx >= (int)W || ny >= (int)H) return true;
      const std::uint32_t ni = (std::uint32_t)(ny * W + nx);
      const std::int32_t np = pos_of_[ni];
      if (np < 0 || (std::size_t)np >= fgN_ || target_.pix[ni] != want)
        return true;
    }
    return false;
  }

  void buildRegions() {
    if (fgN_ == 0) return;
    const std::uint32_t W = width_, H = height_;
    int x0 = (int)W, y0 = (int)H, x1 = -1, y1 = -1;
    for (std::size_t pos = 0; pos < fgN_; ++pos) {
      const std::uint32_t idx = order_[pos];
      const int x = idx % W, y = idx / W;
      x0 = std::min(x0, x); y0 = std::min(y0, y);
      x1 = std::max(x1, x); y1 = std::max(y1, y);
    }
    const int span = std::max(x1 - x0 + 1, y1 - y0 + 1);
    int tile = (span + 10 - 1) / 10;
    if (tile < 4) tile = 4;
    const int cols = (x1 - x0 + 1 + tile - 1) / tile;
    const int rows = (y1 - y0 + 1 + tile - 1) / tile;
    regs_.assign((std::size_t)cols * rows, FgTile{});
    pos_reg_.assign(fgN_, -1);
    for (std::size_t pos = 0; pos < fgN_; ++pos) {
      const std::uint32_t idx = order_[pos];
      const int x = idx % W, y = idx / W;
      int c = (x - x0) / tile;
      int r = (y - y0) / tile;
      if (c >= cols) c = cols - 1;
      if (r >= rows) r = rows - 1;
      const int id = r * cols + c;
      regs_[id].n += 1;
      regs_[id].w += 1;
      if (isStrokeEdge((std::int32_t)pos)) regs_[id].w += 2;
      regs_[id].pos.push_back((std::int32_t)pos);
      pos_reg_[pos] = id;
    }
    reg_order_.resize(regs_.size());
    for (std::size_t r = 0; r < regs_.size(); ++r) reg_order_[r] = (int)r;
    std::sort(reg_order_.begin(), reg_order_.end(), [&](int a, int b) {
      if (regs_[a].w != regs_[b].w) return regs_[a].w > regs_[b].w;
      if (regs_[a].n != regs_[b].n) return regs_[a].n > regs_[b].n;
      return a < b;
    });
    partitionLines(x0, y0, x1, y1);
  }

  void partitionLines(int x0, int y0, int x1, int y1) {
    line_of_.assign(fgN_, -1);
    for (auto& l : line_pos_) l.clear();
    if (fgN_ == 0) return;
    struct Pt {
      std::int32_t pos;
      int x, y;
    };
    std::vector<Pt> pts;
    pts.reserve(fgN_);
    double sx = 0, sy = 0;
    for (std::size_t pos = 0; pos < fgN_; ++pos) {
      const std::uint32_t idx = order_[pos];
      const int x = idx % width_, y = idx / width_;
      pts.push_back({(std::int32_t)pos, x, y});
      sx += x;
      sy += y;
    }
    const double cx = sx / pts.size(), cy = sy / pts.size();
    double span = (double)std::max(x1 - x0 + 1, y1 - y0 + 1);
    if (span < 1) span = 1;
    const double kTwoPi = 6.28318530717958647692;
    const double kPi = 3.14159265358979323846;
    double ccx[6], ccy[6];
    for (int i = 0; i < 6; ++i) {
      const double a = kTwoPi * i / 6.0;
      ccx[i] = cx + span * 0.32 * std::cos(a);
      ccy[i] = cy + span * 0.32 * std::sin(a);
    }
    std::vector<int> assign(pts.size(), 0);
    for (int iter = 0; iter < 12; ++iter) {
      double sumx[6] = {}, sumy[6] = {};
      int cnt[6] = {};
      for (std::size_t i = 0; i < pts.size(); ++i) {
        int best = 0;
        double bestD = 1e300;
        for (int l = 0; l < 6; ++l) {
          const double dx = pts[i].x - ccx[l], dy = pts[i].y - ccy[l];
          const double d = dx * dx + dy * dy;
          if (d < bestD) {
            bestD = d;
            best = l;
          }
        }
        assign[i] = best;
        sumx[best] += pts[i].x;
        sumy[best] += pts[i].y;
        cnt[best]++;
      }
      bool empty = false;
      for (int l = 0; l < 6; ++l) {
        if (cnt[l] == 0) {
          empty = true;
          break;
        }
        ccx[l] = sumx[l] / cnt[l];
        ccy[l] = sumy[l] / cnt[l];
      }
      if (empty) break;
    }
    int cnt[6] = {};
    for (int l : assign) cnt[l]++;
    bool empty = false;
    for (int l = 0; l < 6; ++l)
      if (cnt[l] == 0) empty = true;
    if (empty) {
      if (pts.size() < 6) {
        for (std::size_t i = 0; i < pts.size(); ++i)
          assign[i] = (int)(i % 6);
      } else {
        const double sector = kTwoPi / 6.0;
        for (std::size_t i = 0; i < pts.size(); ++i) {
          const double a =
              std::atan2(pts[i].y - cy, pts[i].x - cx) + kPi;
          int l = (int)(a / sector);
          if (l < 0) l = 0;
          if (l > 5) l = 5;
          assign[i] = l;
        }
      }
    }
    for (std::size_t i = 0; i < pts.size(); ++i) {
      const int l = assign[i];
      line_of_[pts[i].pos] = (std::int8_t)l;
      line_pos_[l].push_back(pts[i].pos);
    }
    for (int l = 0; l < 6; ++l) sortLineHilbert(l);
  }

  void sortLineHilbert(int l) {
    auto& ps = line_pos_[l];
    if (ps.size() < 2) return;
    int minX = width_, minY = height_, maxX = 0, maxY = 0;
    for (std::int32_t p : ps) {
      const std::uint32_t idx = order_[p];
      const int x = idx % width_, y = idx / width_;
      minX = std::min(minX, x);
      maxX = std::max(maxX, x);
      minY = std::min(minY, y);
      maxY = std::max(maxY, y);
    }
    int pow2 = 0;
    const int span = std::max(maxX - minX + 1, maxY - minY + 1);
    while ((1 << pow2) < span) ++pow2;
    std::vector<std::pair<std::uint32_t, std::int32_t>> keyed;
    keyed.reserve(ps.size());
    for (std::int32_t p : ps) {
      const std::uint32_t idx = order_[p];
      const int x = idx % width_ - minX, y = idx / width_ - minY;
      keyed.emplace_back(hilbert_index((std::uint32_t)x, (std::uint32_t)y,
                                       pow2),
                         p);
    }
    std::sort(keyed.begin(), keyed.end());
    for (std::size_t i = 0; i < ps.size(); ++i) ps[i] = keyed[i].second;
  }

  // ---- 工作区（layoutWork / buildWorkAdjacency，对应 sched.go 同名函数） ----
  void layoutWork(int conv) {
    work_.clear();
    pos_work_.assign(fgN_, -1);
    work_pos_all_.clear();
    if (conv <= 0 || fgN_ == 0) return;
    int count[6];
    int total = 0;
    std::vector<int> nonEmpty;
    for (int l = 0; l < 6; ++l) {
      count[l] = (int)line_pos_[l].size();
      total += count[l];
      if (count[l] > 0) nonEmpty.push_back(l);
    }
    if (total == 0) return;
    if (conv > total) conv = total;
    int regs[6] = {};
    const bool splitWhole = conv < (int)nonEmpty.size();
    if (!splitWhole) {
      for (int l : nonEmpty) regs[l] = 1;
      const int rem = conv - (int)nonEmpty.size();
      int used = 0;
      struct Share {
        int l;
        double frac;
      };
      std::vector<Share> shares;
      for (int l : nonEmpty) {
        const int num = rem * count[l];
        const int add = num / total;
        regs[l] += add;
        used += add;
        shares.push_back({l, (double)num / total - add});
      }
      std::sort(shares.begin(), shares.end(), [](const Share& a, const Share& b) {
        if (a.frac != b.frac) return a.frac > b.frac;
        return a.l < b.l;
      });
      for (int i = 0; i < rem - used && i < (int)shares.size(); ++i)
        regs[shares[i].l]++;
    }
    auto addRegion = [&](const std::vector<std::int32_t>& list, int s, int e) {
      const int r = (int)work_.size();
      work_.emplace_back();
      work_[r].pos.assign(list.begin() + s, list.begin() + e);
      for (std::int32_t p : work_[r].pos) pos_work_[p] = (std::int16_t)r;
    };
    if (splitWhole) {
      std::vector<std::int32_t> all;
      all.reserve(total);
      for (int l = 0; l < 6; ++l)
        all.insert(all.end(), line_pos_[l].begin(), line_pos_[l].end());
      for (int k = 0; k < conv; ++k) {
        const int s = (int)((std::size_t)k * all.size() / conv);
        const int e = (int)((std::size_t)(k + 1) * all.size() / conv);
        if (e <= s) continue;
        addRegion(all, s, e);
      }
    } else {
      for (int l = 0; l < 6; ++l) {
        if (regs[l] <= 0 || line_pos_[l].empty()) continue;
        const auto& list = line_pos_[l];
        for (int k = 0; k < regs[l]; ++k) {
          const int s = (int)((std::size_t)k * list.size() / regs[l]);
          const int e = (int)((std::size_t)(k + 1) * list.size() / regs[l]);
          if (e <= s) continue;
          addRegion(list, s, e);
        }
      }
    }
    for (auto& w : work_) work_pos_all_.insert(work_pos_all_.end(),
                                               w.pos.begin(), w.pos.end());
    work_quota_ = conv;
    buildWorkAdjacency();
  }

  void buildWorkAdjacency() {
    const int nreg = (int)work_.size();
    std::vector<std::vector<int>> adj(nreg);
    static const int d4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    for (std::size_t pos = 0; pos < fgN_; ++pos) {
      const int r = pos_work_[pos];
      if (r < 0) continue;
      const std::uint32_t idx = order_[pos];
      const int x = idx % width_, y = idx / width_;
      for (const auto& d : d4) {
        const int nx = x + d[0], ny = y + d[1];
        if (nx < 0 || ny < 0 || nx >= (int)width_ || ny >= (int)height_)
          continue;
        const std::int32_t np = pos_of_[ny * width_ + nx];
        if (np < 0 || (std::size_t)np >= fgN_) continue;
        const int r2 = pos_work_[np];
        if (r2 >= 0 && r2 != r) {
          adj[r].push_back(r2);
          adj[r2].push_back(r);
        }
      }
    }
    for (auto& a : adj) {
      std::sort(a.begin(), a.end());
      a.erase(std::unique(a.begin(), a.end()), a.end());
    }
    for (int r = 0; r < nreg; ++r) {
      work_[r].adj = adj[r];
      work_[r].fast = false;
      work_[r].lost = 0;
      work_[r].lose_since = 0;
      work_[r].lose_at = 0;
    }
  }

  bool regionNeedsWork(int r) const {
    if (r < 0 || r >= (int)work_.size()) return false;
    for (std::int32_t pos : work_[r].pos)
      if (needsPixel(pos)) return true;
    return false;
  }

  // ---- 分数 / duty / 协防 ----
  void sampleDuty(Tick now) {
    const double halfLife = 120.0 * sec();
    const double maxStep = 10.0 * sec();
    for (std::size_t pos = 0; pos < fgN_; ++pos) {
      if (!attempted_[pos]) continue;
      const bool cur = !needsPixel((std::int32_t)pos);
      Tick& at = duty_at_[pos];
      if (at == 0) {
        at = now;
        duty_match_[pos] = cur ? 1 : 0;
        continue;
      }
      if (now <= at) continue;
      double dt = (double)(now - at);
      if (dt > maxStep) dt = maxStep;
      const double f = std::exp2(-dt / halfLife);
      duty_good_[pos] *= f;
      duty_bad_[pos] *= f;
      if (duty_match_[pos])
        duty_good_[pos] += dt;
      else
        duty_bad_[pos] += dt;
      at = now;
      duty_match_[pos] = cur ? 1 : 0;
    }
  }

  bool pxLost(std::int32_t pos) const {
    if (pos < 0 || (std::size_t)pos >= fgN_) return false;
    if (!attempted_[pos] || !needsPixel(pos)) return false;
    return duty_bad_[pos] >= 5.0 * sec() &&
           duty_good_[pos] < 0.5 * duty_bad_[pos];
  }

  void refreshWorkFast(Tick now) {
    for (auto& w : work_) {
      w.fast = false;
      w.lost = 0;
    }
    for (std::size_t pos = 0; pos < fgN_; ++pos) {
      const int r = pos_work_[pos];
      if (r < 0) continue;
      if (pxLost((std::int32_t)pos)) {
        work_[r].fast = true;
        work_[r].lost++;
      }
    }
    for (auto& w : work_) {
      if (w.fast && w.lost > 0) {
        if (w.lose_since == 0) w.lose_since = now;
        w.lose_at = now;
      } else if (w.lose_since != 0 &&
                 now - w.lose_at > 30 * c0_) {
        w.lose_since = 0;
        w.lose_at = 0;
      }
    }
  }

  void rebuildAid() {
    const int nreg = (int)work_.size();
    for (auto& r : role_)
      if (r.region >= 0) r.aid = -1;
    if (nreg == 0) return;
    std::vector<int> tokOf(nreg, -1);
    for (int i = 0; i < (int)role_.size(); ++i) {
      const int r = role_[i].region;
      if (r >= 0 && r < nreg && tokOf[r] < 0) tokOf[r] = i;
    }
    std::vector<int> contested;
    for (int r = 0; r < nreg; ++r)
      if (work_[r].fast && work_[r].lost > 0) contested.push_back(r);
    if (contested.empty()) return;
    std::sort(contested.begin(), contested.end(), [&](int a, int b) {
      if (work_[a].lost != work_[b].lost)
        return work_[a].lost > work_[b].lost;
      return a < b;
    });
    std::vector<std::uint8_t> busy(nreg, 0);
    for (int r = 0; r < nreg; ++r) busy[r] = regionNeedsWork(r) ? 1 : 0;
    int budget = std::max(1, nreg / 3);
    auto neighbourhood = [&](int from, int maxDepth) {
      std::vector<std::pair<int, int>> out;
      std::vector<std::uint8_t> seen(nreg, 0);
      seen[from] = 1;
      std::vector<int> frontier{from};
      for (int depth = 1; depth <= maxDepth && !frontier.empty(); ++depth) {
        std::vector<int> next;
        for (int v : frontier) {
          for (int u : work_[v].adj) {
            if (seen[u]) continue;
            seen[u] = 1;
            out.emplace_back(u, depth);
            next.push_back(u);
          }
        }
        frontier = std::move(next);
      }
      return out;
    };
    std::vector<std::uint8_t> used(role_.size(), 0);
    auto pick = [&](const std::vector<std::pair<int, int>>& cands,
                    int& outRegion, int& outDepth) -> bool {
      for (int pass = 0; pass < 2; ++pass) {
        for (const auto& c : cands) {
          const int u = c.first;
          if (work_[u].fast) continue;
          const int ti = tokOf[u];
          if (ti < 0 || used[ti]) continue;
          if (pass == 0 && busy[u]) continue;
          used[ti] = 1;
          outRegion = u;
          outDepth = c.second;
          return true;
        }
      }
      return false;
    };
    std::vector<std::pair<int, int>> holes;
    std::vector<int> got(nreg, 0);
    for (int round = 0; round < 2 && budget > 0; ++round) {
      for (int c : contested) {
        if (budget <= 0) break;
        if (got[c] != round) continue;
        const auto cands = neighbourhood(c, 3);
        int region = -1, depth = 0;
        if (!pick(cands, region, depth)) continue;
        role_[tokOf[region]].aid = c;
        --budget;
        ++got[c];
        holes.emplace_back(region, depth);
      }
    }
    for (std::size_t i = 0; i < holes.size() && budget > 0; ++i) {
      const int hr = holes[i].first;
      const int hd = holes[i].second;
      if (hd >= 3) continue;
      const auto cands = neighbourhood(hr, 3 - hd);
      int region = -1, depth = 0;
      if (!pick(cands, region, depth)) continue;
      role_[tokOf[region]].aid = hr;
      --budget;
      holes.emplace_back(region, hd + depth);
    }
  }

  void refreshDamage(Tick now) {
    sampleDuty(now);
    int totalPx = 0, totalW = 0;
    for (const auto& r : regs_) {
      totalPx += r.n;
      totalW += r.w;
    }
    int missing = 0, damagedW = 0;
    for (std::size_t ri = 0; ri < regs_.size(); ++ri) {
      FgTile& r = regs_[ri];
      int overrun = 0;
      for (std::int32_t pos : r.pos) {
        if (!needsPixel(pos)) continue;
        ++missing;
        if (attempted_[pos]) ++overrun;
      }
      r.bad = overrun;
      r.damaged = (overrun >= 3 && overrun * 100 >= r.n * 20);
      if (r.damaged) damagedW += r.w;
    }
    refreshWorkFast(now);
    rebuildAid();
    if (totalPx == 0 || totalW == 0) {
      score_ = 1.0;
      return;
    }
    double s = (double)(totalPx - missing) / totalPx -
               (double)damagedW / totalW;
    if (s < 0) s = 0;
    if (s > 1) s = 1;
    score_ = s;
  }

  int desiredFGTokens() const {
    const int n = (int)pool_.size();
    if (n == 0 || !layered_) return n;
    const double handoff = 0.9;
    if (score_ <= handoff) return n;
    int minFg = n / 10;
    if (n >= 2 && minFg < 1) minFg = 1;
    if (n < 2) minFg = 0;
    const double frac = (score_ - handoff) / (1.0 - handoff);
    int fg = n - (int)std::lround(frac * (n - minFg));
    if (fg < minFg) fg = minFg;
    if (fg > n) fg = n;
    return fg;
  }

  void refreshQuota() {
    refreshDamage(now_);
    const int n = (int)pool_.size();
    const int q = desiredFGTokens();
    if (q != fg_tokens_ || n != last_n_) {
      fg_tokens_ = q;
      last_n_ = n;
      repartition();
    }
  }

  // ---- token 分区（对应 Repartition） ----
  void repartition() {
    const int n = (int)pool_.size();
    role_.assign(n, Role{});
    if (n == 0) return;
    if (!layered_) {
      fg_tokens_ = n;
      for (int i = 0; i < n; ++i) {
        Role& R = role_[i];
        R.layer_start = 0;
        R.layer_end = fgN_;
        R.chunk_start = (std::size_t)i * fgN_ / n;
        R.chunk_end = (std::size_t)(i + 1) * fgN_ / n;
        R.chunk_block = 0;
        R.chunk_stride = 0;
      }
      return;
    }
    int fq = fg_tokens_;
    if (fq < 0) fq = 0;
    if (fq > n) fq = n;
    const int bc = n - fq;
    const std::size_t bgN = order_.size() - fgN_;
    int bgBlock = 128;
    if (bc > 0 && bgN < (std::size_t)bc * 128) {
      bgBlock = (int)((bgN + bc - 1) / bc);
      if (bgBlock < 1) bgBlock = 1;
    }
    int scouts = scoutCrewSize(n);
    int conv = fq;
    if (scouts > conv - 1) scouts = conv - 1;
    if (scouts < 0) scouts = 0;
    int workN = conv - scouts;
    if (workN < 1 && conv >= 1) {
      workN = 1;
      scouts = conv - 1;
    }
    if (workN != work_quota_ || !lowTokenPool()) layoutWork(workN);
    const int regions = (int)work_.size();
    for (int i = 0; i < n; ++i) {
      Role& R = role_[i];
      if (i < fq) {
        R.layer_start = 0;
        R.layer_end = fgN_;
        const int k = i;
        if (k < scouts) {
          R.scout = true;
          R.chunk_start = R.chunk_end = 0;
          R.chunk_block = 0;
          R.chunk_stride = 0;
          continue;
        }
        const int r = k - scouts;
        if (regions > 0) {
          R.region = r % regions;
          R.chunk_start = 0;
          R.chunk_end = 0;
        }
        R.chunk_block = 0;
        R.chunk_stride = 0;
      } else {
        const int k = i - fq;
        R.layer_start = fgN_;
        R.layer_end = order_.size();
        R.chunk_start = fgN_ + (std::size_t)k * bgBlock;
        R.chunk_end = order_.size();
        R.chunk_block = bgBlock;
        R.chunk_stride = bc * bgBlock;
      }
    }
  }

  // ---- 选择（对应 choose / chooseRegion / chooseScout / repairDamaged /
  //      chooseLayer / chooseSurvey / readyNearby / readyVisibleForeground） ----
  static std::uint32_t distBetween(std::uint32_t a, std::uint32_t b,
                                   std::uint32_t w) {
    const int ax = a % w, ay = a / w;
    const int bx = b % w, by = b / w;
    return (std::uint32_t)(std::abs(ax - bx) + std::abs(ay - by));
  }

  std::int32_t chooseRegion(int r, const SlotView& view) const {
    if (r < 0 || r >= (int)work_.size()) return -1;
    std::int32_t best = -1;
    std::uint32_t bestDist = 0;
    for (std::int32_t pos : work_[r].pos) {
      const std::uint32_t idx = order_[pos];
      if (pending_[idx]) continue;
      if (!needsPixel(pos)) continue;
      const bool hasPos = view.has_projected || view.has_brush;
      if (!hasPos) return pos;
      const std::uint32_t from =
          view.has_projected ? view.projected_idx : view.brush_idx;
      const std::uint32_t d = distBetween(from, idx, width_);
      if (best < 0 || d < bestDist) {
        best = pos;
        bestDist = d;
      }
    }
    return best;
  }

  std::int32_t repairDamaged(const SlotView& view) const {
    const bool hasPos = view.has_projected || view.has_brush;
    const std::uint32_t from =
        view.has_projected ? view.projected_idx : view.brush_idx;
    for (int r : reg_order_) {
      if (!regs_[r].damaged) continue;
      std::int32_t bestPos = -1;
      std::uint64_t bestCost = UINT64_MAX;
      for (std::int32_t pos : regs_[r].pos) {
        const std::uint32_t idx = order_[pos];
        if (pending_[idx]) continue;
        if (!needsPixel(pos)) continue;
        std::uint64_t cost = c0_;
        if (hasPos)
          cost += k_ * distBetween(from, idx, width_);
        if (cost < bestCost) {
          bestCost = cost;
          bestPos = pos;
        }
      }
      if (bestPos >= 0) return bestPos;
    }
    return -1;
  }

  std::int32_t chooseScout(const SlotView& view) const {
    std::int32_t best = -1;
    std::uint32_t bestDist = 0;
    const bool hasPos = view.has_projected || view.has_brush;
    const std::uint32_t from =
        view.has_projected ? view.projected_idx : view.brush_idx;
    auto scan = [&](int r, std::int32_t& out, std::uint32_t& outDist) -> bool {
      bool found = false;
      for (std::int32_t pos : work_[r].pos) {
        const std::uint32_t idx = order_[pos];
        if (pending_[idx]) continue;
        if (!needsPixel(pos)) continue;
        if (!hasPos) {
          out = pos;
          return true;
        }
        const std::uint32_t d = distBetween(from, idx, width_);
        if (out < 0 || d < outDist) {
          out = pos;
          outDist = d;
          found = true;
        }
      }
      return found;
    };
    for (int r = 0; r < (int)work_.size(); ++r) {
      if (work_[r].fast && scan(r, best, bestDist)) return best;
    }
    if (best >= 0) return best;
    for (int r = 0; r < (int)work_.size(); ++r) {
      if (!work_[r].fast && scan(r, best, bestDist)) return best;
    }
    return best;
  }

  std::int32_t chooseLayer(const Role& R, const SlotView& view) const {
    const std::size_t total = order_.size();
    const std::size_t start = std::min(R.layer_start, total);
    const std::size_t end = std::min(R.layer_end, total);
    const bool hasPos = view.has_projected || view.has_brush;
    const std::uint32_t from =
        view.has_projected ? view.projected_idx : view.brush_idx;
    std::int32_t bestPos = -1;
    std::uint64_t bestCost = UINT64_MAX;
    for (std::size_t pos = start; pos < end; ++pos) {
      const std::uint32_t idx = order_[pos];
      if (pending_[idx]) continue;
      if (!bel_known_[idx] || bel_[idx] == target_.pix[idx]) continue;
      std::uint64_t cost = c0_;
      if (hasPos) cost += k_ * distBetween(from, idx, width_);
      if (cost < bestCost) {
        bestCost = cost;
        bestPos = (std::int32_t)pos;
      }
    }
    return bestPos;
  }

  std::vector<std::int32_t> chunkPositions(const Role& R) const {
    std::vector<std::int32_t> out;
    if (R.chunk_end <= R.chunk_start) return out;
    if (R.chunk_block > 0 && R.chunk_stride > 0) {
      std::size_t bs = R.chunk_start;
      while (bs < R.chunk_end) {
        const std::size_t be =
            std::min(R.chunk_end, bs + (std::size_t)R.chunk_block);
        for (std::size_t q = bs; q < be; ++q)
          out.push_back((std::int32_t)q);
        bs += (std::size_t)R.chunk_stride;
      }
    } else {
      for (std::size_t q = R.chunk_start; q < R.chunk_end; ++q)
        out.push_back((std::int32_t)q);
    }
    return out;
  }

  std::int32_t choose(int p, const SlotView& view, Tick now) const {
    const Role& R = role_[p];
    if (R.scout) return chooseScout(view);
    if (R.region >= 0) {
      if (R.aid >= 0 && R.aid != R.region) {
        const std::int32_t pos = chooseRegion(R.aid, view);
        if (pos >= 0) return pos;
      }
      {
        const std::int32_t pos = chooseRegion(R.region, view);
        if (pos >= 0) return pos;
      }
      {
        const std::int32_t pos = repairDamaged(view);
        if (pos >= 0) return pos;
      }
      return chooseLayer(R, view);
    }
    // Legacy chunk（背景 token / 单层目标）
    const auto chunk = chunkPositions(R);
    if (view.has_projected || view.has_brush) {
      const bool hasProj = view.has_projected || view.has_brush;
      const std::uint32_t from =
          view.has_projected ? view.projected_idx : view.brush_idx;
      std::int32_t bestPos = -1;
      std::uint32_t bestDist = 0;
      if (hasProj) {
        for (std::int32_t pos : chunk) {
          const std::uint32_t idx = order_[pos];
          if (pending_[idx]) continue;
          if (!needsPixel(pos)) continue;
          const std::uint32_t d = distBetween(from, idx, width_);
          if (bestPos < 0 || d < bestDist) {
            bestPos = pos;
            bestDist = d;
          }
        }
      }
      if (bestPos >= 0) return bestPos;
    } else {
      for (std::int32_t pos : chunk) {
        const std::uint32_t idx = order_[pos];
        if (pending_[idx]) continue;
        if (needsPixel(pos)) return pos;
      }
    }
    if (R.layer_start < fgN_) {
      const std::int32_t pos = repairDamaged(view);
      if (pos >= 0) return pos;
    }
    (void)now;
    return chooseLayer(R, view);
  }

  std::int32_t chooseSurvey(int p, const SlotView& view, Tick now) {
    if (work_pos_all_.empty()) return -1;
    const Tick minInterval = (Tick)(30.0 * sec());
    if (view.has_projected &&
        (now < view.projected_time ||
         now - view.projected_time < minInterval))
      return -1;
    if (!survey_mature_) {
      if (now < survey_check_at_) return -1;
      survey_check_at_ = now + c0_;
      const std::size_t fg = fgN_;
      const std::size_t bgN = order_.size() - fg;
      const std::size_t missingMax = bgN / 20;
      std::size_t missing = 0;
      bool ok = true;
      for (std::size_t pos = fg; pos < order_.size(); ++pos) {
        if (needsPixel((std::int32_t)pos)) {
          ++missing;
          if (missing > missingMax) {
            ok = false;
            break;
          }
        }
      }
      if (!ok) return -1;
      survey_mature_ = true;
    }
    const bool hasPos = view.has_projected || view.has_brush;
    const std::uint32_t from =
        view.has_projected ? view.projected_idx : view.brush_idx;
    std::int32_t best = -1;
    Tick oldest = 0;
    std::uint32_t bestDist = 0;
    const std::size_t start =
        hasPos ? 0 : ((std::size_t)p * 997 % work_pos_all_.size());
    for (std::size_t i = 0; i < work_pos_all_.size(); ++i) {
      const std::int32_t pos =
          work_pos_all_[(start + i) % work_pos_all_.size()];
      const std::uint32_t idx = order_[pos];
      if (pending_[idx] || needsPixel(pos)) continue;
      std::uint32_t d = 0;
      if (hasPos) {
        d = distBetween(from, idx, width_);
        if (d > 14) continue;
        if (now < view.projected_time + c0_ + k_ * d) continue;
      }
      const Tick seen = bel_tick_[idx];
      if (best < 0 || seen < oldest || (seen == oldest && d < bestDist)) {
        best = pos;
        oldest = seen;
        bestDist = d;
      }
    }
    return best;
  }

  std::int32_t patrolPick(int p, IPainter* painter, const SlotView& view,
                          Tick now) {
    (void)p;
    (void)view;
    if (tiling_.all_centers.empty()) return -1;
    std::int32_t bestPos = -1;
    std::uint32_t bestIdx = 0;
    Tick bestTick = UINT64_MAX;
    for (std::uint32_t c : tiling_.all_centers) {
      const std::int32_t pos = pos_of_[c];
      if (pos < 0 || pending_[c]) continue;
      const Tick t = bel_tick_[c];
      if (bestPos < 0 || t < bestTick) {
        bestPos = pos;
        bestIdx = c;
        bestTick = t;
      }
    }
    if (bestPos < 0) return -1;
    // 与 ref 的巡逻一致：认准最久未观测的中心后等待冷却/赶路，不因暂时
    // 不可达就改画身边的点，否则 token 会困在局部、远处永远没人观测。
    if (!painter->ready_for(bestIdx, now, c0_, k_, width_)) return -1;
    return bestPos;
  }

  std::int32_t readyNearby(int p, const SlotView& view, Tick now) const {
    if (k_ == 0 || !view.has_projected) return -1;
    if (now < view.projected_time + c0_) return -1;
    const std::uint32_t W = width_, H = height_;
    const int cx = (int)(view.projected_idx % W);
    const int cy = (int)(view.projected_idx / W);
    const std::uint64_t reach =
        std::min<std::uint64_t>(2, (now - view.projected_time - c0_) / k_);
    const Role& R = role_[p];
    for (int d = 0; d <= (int)reach; ++d) {
      for (int dy = -d; dy <= d; ++dy) {
        const int y = cy + dy;
        if (y < 0 || y >= (int)H) continue;
        const int dx = d - std::abs(dy);
        for (int sx : {cx - dx, cx + dx}) {
          if (sx < 0 || sx >= (int)W) continue;
          const std::uint32_t idx = (std::uint32_t)(y * W + sx);
          const std::int32_t pos = pos_of_[idx];
          if (pos < 0) continue;
          if ((std::size_t)pos < R.layer_start ||
              (std::size_t)pos >= R.layer_end)
            continue;
          if (pending_[idx]) continue;
          if (needsPixel(pos)) return pos;
        }
      }
    }
    (void)now;
    return -1;
  }

  std::int32_t readyVisibleForeground(int p, const SlotView& view,
                                      Tick now) const {
    (void)p;
    if (!view.has_projected) return -1;
    const std::uint32_t W = width_, H = height_;
    const int cx = (int)(view.projected_idx % W);
    const int cy = (int)(view.projected_idx / W);
    int reach = 8;
    if (k_ > 0) {
      if (now < view.projected_time + c0_) return -1;
      const std::uint64_t r = (now - view.projected_time - c0_) / k_;
      reach = (int)std::min<std::uint64_t>(8, r);
    }
    for (int d = 0; d <= reach; ++d) {
      for (int dy = -d; dy <= d; ++dy) {
        const int y = cy + dy;
        if (y < 0 || y >= (int)H) continue;
        const int dx = d - std::abs(dy);
        for (int sx : {cx - dx, cx + dx}) {
          if (sx < 0 || sx >= (int)W) continue;
          const std::uint32_t idx = (std::uint32_t)(y * W + sx);
          const std::int32_t pos = pos_of_[idx];
          if (pos < 0 || (std::size_t)pos >= fgN_) continue;
          if (pending_[idx]) continue;
          if (bel_known_[idx] && bel_[idx] != target_.pix[idx]) return pos;
        }
      }
    }
    return -1;
  }
};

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
