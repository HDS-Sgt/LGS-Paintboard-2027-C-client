#pragma once

#include "paintboard/config.hpp"
#include "paintboard/painter.hpp"
#include "paintboard/types.hpp"
#include "net/transport.hpp"

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace paintboard {

// 一条 public=0 的工作连接：拥有 socket、绑定/绘画的发送顺序、TICK 的路由。
// 它不知道队列策略，也不知道哪些像素还没画；只把结果送回各自的 TokenPainter。
class WorkConnection {
 public:
  WorkConnection(std::vector<IPainter*> painters,
                 std::unique_ptr<ITransport> transport, const Config& config,
                 RuntimeStatus& status, Logger& log);

  void connect();
  void request_all_binds();
  void flush();
  std::optional<TickEvent> poll(std::chrono::milliseconds timeout);
  void close();

  Rules rules() const;
  bool all_bound() const;
  // 首轮绑定是否已“落定”：没有待回执的 bind，且没有 painter 还想重绑。
  // 允许存在失败 token——调用方可以带着成功绑定的子集继续跑。
  bool binds_settled() const;
  std::size_t bind_fail_count() const { return bind_fail_count_; }
  // 绑定失败原因分解（与 bind_fail_count 同步累计，顺序同上）。
  struct BindFailBreakdown {
    std::size_t bad_token = 0; // 3 = token 失效/未申领
    std::size_t banned = 0;    // 4 = token 的 uid 被封
    std::size_t ip_limit = 0;  // 6 = 每 IP paint token 上限
    std::size_t closed = 0;    // 5 = 活动窗口外
    std::size_t other = 0;     // 其它/未知
  };
  BindFailBreakdown bind_fail_breakdown() const { return bind_fail_; }
  // 服务器时钟（微秒），与 TICK 里的 brush.t / cooling 值同一时间域。
  Tick now() const { return clock_.now(); }

  // 断线时把已发出但没等到结果的绘画交回调度器；bind 不计入。
  std::vector<PaintOp> take_pending();
  std::size_t pending_paint_count() const;

 private:
  struct Pend {
    bool bind = false;
    SlotId slot = 0;
    PaintOp op;
  };

  IPainter* find(SlotId slot) const;
  void handle_tick(TickEvent& event);
  static std::size_t group_index(Group group);

  std::vector<IPainter*> painters_;
  std::unique_ptr<ITransport> transport_;
  Config config_;
  RuntimeStatus& status_;
  Logger& log_;

  Rules rules_{};
  ServerClock clock_;
  std::deque<Pend> pend_;
  std::set<SlotId> bind_pending_;
  std::size_t bind_fail_count_ = 0;
  BindFailBreakdown bind_fail_{};
};

} // namespace paintboard
