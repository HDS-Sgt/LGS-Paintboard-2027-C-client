# scheduler-eval 版本化数据

每个版本一个子目录，各自保留该版本完整的 `seed_*.csv`；升级调度器时**不要覆盖旧版本**，开一个新版本目录并重跑全部参评调度器（同 seed 集合）。

```
docs/scheduler-eval/
  v1/seed_20261217.csv ...   # 2026-12-19：7 策略（classic / newsch1122 / ref-py / ref-go / full-go / chaos-guard / naive）
  v2/seed_20261217.csv ...   # 2026-12-20：8 策略（v1 + chaos-guard-p02，即 P0-2 状态模型）
```

排行榜脚本把每个版本作为一栏输出「版本记录」，主榜单取传入的 CSV（通常是最新版本）：

```bash
python3 tools/scheduler_leaderboard.py docs/scheduler-eval/v2/seed_*.csv \
  --history-dir docs/scheduler-eval \
  --html scheduler_leaderboard.html --width 32 --height 24
```

复用已有代码时只跑测评、不重跑全部策略也可以，但**组内 median/MAD 归一化随候选集变化**；跨版本比较请看原始指标（`docs/scheduler-benchmark.md` §6 与页面原始指标对照）。

## v2 变更：P0-2 状态模型（`chaos-guard-p02`）

在 `chaos-guard`（v1）上落地 `reference.md` P0-2（zzwdsj `Belief + attempted + duty`）：

- `Belief(color, tick)`：OK 结果乐观写入；声呐观测只接受 `tick >= belTick`，不倒退覆盖。
- `attempted`：只对成功落笔（OK）的 known 像素置位。
- `duty`：目标/非目标显示时间双向指数衰减（半衰 2min、`bad>=5s` 且 `good<0.5*bad` 判丢、单步上限 10s，按 `c0` 等效秒缩放）。
- 阈值合法率改由 Belief 重建，但**保留“新鲜”条件**（`belTick` 在新鲜窗口内且颜色正确）；`unknown` / 过期 / 观测错都算不合法。纯 Belief（不看过期）在 `--corrupt-rate 90` 下会把未被再次观测到的已覆盖像素长期当合法，导致合法率虚高、60% 恢复阈值不触发，这是实现期间发现并修正的问题。

### 默认三场景（v2 同批 3 seeds，`chaos-guard` 对比 `chaos-guard-p02`）

| 指标 | chaos-guard (v1) | chaos-guard-p02 |
|---|---:|---:|
| fill 首遍 | 53.9s | 53.9s |
| fill hop / ok/s | 1.31 / 14.2 | 1.31 / 14.2 |
| attack 首遍 | 22.8s | 22.8s |
| attack 修复 p95 | 16.4s | 16.9s |
| attack 修复均值 | 4.2s | 4.3s |
| attack 末端脏像素 | 52 | 45 |
| attack 脏像素均值 | 42.4 | 41.8 |
| attack repair_n | 514 | 524 |
| attack 空转 / hop | 38.1% / 3.99 | 37.1% / 4.02 |
| burst 修复 p95 | 7.5s | 7.0s |
| burst 恢复均值 / 未恢复 | 8.9s / 1 | 10.1s / 1 |
| 综合指数（v2 榜单） | 59.9 ± 2.3 | 59.6 ± 2.0 |

结论：**默认场景评分中性**（差距在 CI 内）；末端脏像素与空转略好、p95/burst 均值略差，首遍完全不变。P0-2 的价值是状态语义正确（观测单调、乐观确认、可判定 sustained lost），不是直接提分。

复跑核对（同日另一次 3 seeds，仅跑这两策略）：p02 的 attack `dirty_end` 47 vs v1 52、burst 恢复均值 8.6s vs 9.3s（更好），attack p95 18.4s vs 16.3s（更差）；说明上面的综合分差主要是墙钟驱动的 p95/burst 抽样抖动（`--scale 0.05` 下调度循环按真实墙钟推进），不是 P0-2 回退。默认三场景不触发恢复分支，P0-2 只改状态记录、尚未改变修复/巡检决策，所以本来也不该期待提分；要转化为收益需把 `lost_count_` 接入瓦片优先级/巡检配额。

### 高覆盖压力（`--corrupt-rate 90 --attack-ms 60000`，3 seeds）

| 指标 | chaos-guard (v1) | chaos-guard-p02 |
|---|---:|---:|
| ok/s | 33.4 | 33.8 |
| 末端脏像素 | 478 | 472 |
| 脏像素均值 | 416.9 | 414.2 |
| 修复 p95 | 28.4s | 30.7s |
| repair_n | 1981 | 2018 |
| hop | 1.94 | 1.79 |

单 seed 日志（seed 20261217）两者都在 `legal=59.9%` 触发 RECOVER、`65.1%` 回 GUARD；P0-2 额外记录 `lost=8` / `lost=20`。`lost_count_` 目前只用于状态/调试，尚未接入修复优先级或巡检配额，是后续 P1-1/P1-3 的接口。
