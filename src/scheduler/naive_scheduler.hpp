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

class NaiveScheduler final : public PoolSchedulerBase {
 public:
  explicit NaiveScheduler(SchedulerDeps deps)
      : PoolSchedulerBase(deps) {}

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
      note_paint_ok(r);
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

}  // namespace paintboard
