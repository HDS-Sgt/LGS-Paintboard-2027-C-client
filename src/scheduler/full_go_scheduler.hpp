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

// ===========================================================================
// full-go：zzwdsj/LGS-Paintboard-2027-GPT-plan 的完整调度层移植（参考实现，可作生产候选）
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
class FullGoScheduler final : public PoolSchedulerBase {
 public:
  explicit FullGoScheduler(SchedulerDeps deps) : PoolSchedulerBase(deps) {}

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
      note_paint_ok(r);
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
  // full-go 不维护 done_，完成度看 Belief：所有 known 像素都已知且颜色正确。
  bool all_done() const override {
    if (bel_.size() != target_.pix.size()) return false;
    for (std::uint32_t idx : target_.known_idx)
      if (!bel_known_[idx] || bel_[idx] != target_.pix[idx]) return false;
    return true;
  }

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

}  // namespace paintboard
