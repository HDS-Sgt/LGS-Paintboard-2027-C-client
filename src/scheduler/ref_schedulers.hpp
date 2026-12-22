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


// 参考仓库调度主干的共同形态：单池（所有槽位不分角色）+ 连续切片首遍 +
// 完成后切声呐密铺巡检 + 声呐 suspects 优先修复。两个参考实现只在两处不同：
//   ref-py（concertb/lgs-paintboard-2027-py）：蛇形刷路线；suspects 只修
//          96 格内最近者，附近有可疑点未冷却时原地等待；否则巡逻自己中心。
//   ref-go（zzwdsj/LGS-Paintboard-2027-GPT-plan）：Hilbert 序切片；修复走
//          全局最近（相当于其层内按 base+distance 的拍卖，扁平目标无分层）；
//          否则巡逻（侦察）自己的声呐中心。
// 注意：zzwdsj 的视觉权重/前后景交接/选址搬迁/尺寸自适应、concertb 的乐观冷却
// 与公共流连接未移植（合成单层 32x24 目标上多数不适用或需要协议扩展）。
class PoolRefScheduler : public PoolSchedulerBase {
 public:
  PoolRefScheduler(SchedulerDeps deps, bool hilbert_route,
                   std::uint32_t max_jump)
      : PoolSchedulerBase(deps),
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

}  // namespace paintboard
