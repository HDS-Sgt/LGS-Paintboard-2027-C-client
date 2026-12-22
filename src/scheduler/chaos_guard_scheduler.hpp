#pragma once

#include "paintboard/board.hpp"
#include "paintboard/config.hpp"
#include "paintboard/paint_queue.hpp"
#include "paintboard/painter.hpp"
#include "paintboard/scheduler.hpp"
#include "scheduler/pool_scheduler_base.hpp"
#include "scheduler/sonar_tiling.hpp"
#include "scheduler/target_builder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace paintboard {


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
class ChaosGuardScheduler final : public PoolSchedulerBase {
 public:
  explicit ChaosGuardScheduler(SchedulerDeps deps, bool p02 = false,
                               bool soft = false, bool soft_v4 = false)
      : PoolSchedulerBase(deps),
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
      note_paint_ok(r);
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
      note_paint_ok(r);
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

}  // namespace paintboard
