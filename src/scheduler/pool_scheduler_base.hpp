#pragma once

#include "paintboard/board.hpp"
#include "paintboard/config.hpp"
#include "paintboard/paint_queue.hpp"
#include "paintboard/painter.hpp"
#include "paintboard/scheduler.hpp"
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

class PoolSchedulerBase : public IScheduler {
 public:
  explicit PoolSchedulerBase(SchedulerDeps deps) : deps_(deps) {}
  void on_all_bound() override {}
  void on_disconnect(std::vector<PaintOp> pending) override {
    for (const PaintOp& op : pending)
      if (op.idx < pending_.size()) pending_[op.idx] = 0;
  }
  bool done() const override {
    // 与 ClassicScheduler 同语义：常驻 / paint-loop 不自己退出；带 repair 或
    // sonar 槽的会话保持值守（目标画完也不退），纯 paint 组才按完成收尾。
    if (deps_.config.daemon || deps_.config.paint_loop_ms > 0) return false;
    for (IPainter* p : deps_.painters)
      if (p && p->group() != Group::Paint) return false;
    return all_done();
  }
  SchedulerStats stats() const override {
    SchedulerStats out;
    out.painted = deps_.status.painted.load();
    return out;
  }
  void stop() override {}

 protected:
  // 子类若维护 done_ 向量（naive / ref-* / chaos-guard）即可直接复用；
  // full-go 用 belief 记完成度，单独覆盖。
  virtual bool all_done() const {
    if (done_.size() != target_.pix.size()) return false;
    for (std::uint32_t idx : target_.known_idx)
      if (!done_[idx]) return false;
    return true;
  }
  // 生产端 --limit 与统计依赖 status.painted，子类 on_tick 收到 OK 时调用。
  void note_paint_ok(const TickResult& r) {
    if (r.status == PaintStatus::Ok) ++deps_.status.painted;
  }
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

}  // namespace paintboard
