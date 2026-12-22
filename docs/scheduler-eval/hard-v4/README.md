# 硬配置 v4（`chaos-guard-v4`）

配置与 `docs/scheduler-eval/hard/` 完全一致（`./scheduler-eval --preset hard`：48×36、常规槽位 24/32/8、
corrupt 25、attack 60s、事件窗口 70s/周期 15s、burst 30px、hotspot 10×10、collapse 45% + 槽位 8/8/4 + 120s 窗口；
权重 fill 10% + attack 35% + hotspot 20% + collapse 20% + burst 15%），**唯一变量是新增 `chaos-guard-v4` 调度器**。
`hard/`（v3 口径 9 策略）保留不动，作为对照基线。

## v4 相对 v3 改了什么

v3 的动态软区域只覆盖 `step_fill`（首遍）与 `step_recover`（阈值恢复），守卫 `step_guard` 仍是 v1 的
「每槽纯最近 suspect」。**`attack` 场景 35% 权重正好落在这条未优化的守卫路径上**。

v4 把守卫模式的 suspect 修复选点也接入软区域代价（本区 `d` / 跨区 `d+4+d/5`），复用已有
`soft_select_and_submit` 骨架，`use_tail=false`（守卫不启用尾部匹配）。`fill` / `recover` 路径与 v3 逐位一致；
有 suspect 时仍不跑远巡（保持 v1 语义）。

```bash
# v4 行为；CHAOS_GUARD_SOFT=0 可退回 v3 行为，=1 可在 v3 上强制开启
./scheduler-eval --preset hard --scheduler chaos-guard-v4 --seed 20261217
CHAOS_GUARD_SOFT_BASE / CHAOS_GUARD_SOFT_PCT   # 守卫跨区惩罚，默认沿用 4 / 20
```

## 7 seeds 结果（20261217–20261223，10 调度器）

| 排名 | 调度器 | 综合 ±95%CI | fill | attack | hotspot | collapse | burst |
|---|---|---:|---:|---:|---:|---:|---:|
| 1 | **chaos-guard-v4** | **68.9 ± 0.8** | 60.2 | 67.7 | 72.0 | 73.1 | 71.4 |
| 2 | chaos-guard-v3 | 65.3 ± 1.2 | 60.2 | 59.1 | 71.0 | 71.3 | 69.6 |
| 3 | chaos-guard (v1) | 65.2 ± 1.3 | 60.0 | 63.4 | 73.2 | 71.4 | 57.3 |
| 4 | ref-go | 64.7 ± 1.7 | 66.4 | 60.4 | 74.2 | 60.3 | 65.4 |
| 5 | chaos-guard-p02 | 64.0 ± 0.8 | 60.0 | 59.9 | 71.8 | 71.1 | 58.0 |
| 6 | ref-py | 63.1 ± 2.0 | 68.1 | 55.4 | 72.9 | 63.1 | 62.5 |
| 7 | full-go | 50.6 ± 1.2 | 27.9 | 72.8 | 36.5 | 42.1 | 54.0 |
| 8 | newsch1122 | 1.8 ± 0.0 | 67.6 | 7.9 | 0.2 | 0.3 | 1.1 |
| 9 | classic | 0.8 ± 0.0 | 45.0 | 1.7 | 0.2 | 0.1 | 1.1 |
| 10 | naive | 0.2 ± 0.0 | 1.2 | 0.1 | 0.2 | 0.1 | 0.9 |

v4 单次范围 67.0–70.5，**与第 2 名 v3（63.2–68.6）的区间几乎不重叠**；bootstrap（3000 次有放回）
**#1 = chaos-guard-v4 100%**，top3 = v4 100% / v3 88% / v1 76% / ref-go 31%；留一场景 top1 **5/5 全部为 v4**。

## 原始指标（与归一化无关，可直接对比）

| 场景 | 指标 | ref-go | ref-py | v3 | **v4** |
|---|---|---:|---:|---:|---:|
| attack | repair_mean | 7851 | 8221 | 7767 | **7351** |
| attack | repair_p95 | 23929 | 25557 | 24464 | **21165** |
| attack | dirty_avg | 177.3 | 185.9 | 180.2 | **165.4** |
| attack | hop | 5.10 | 5.15 | 5.65 | 5.56 |
| hotspot | repair_mean | 2646 | 2727 | 2766 | 2707 |
| burst | burst_mean | 9211 | 9352 | 8887 | **7908** |
| burst | repair_p95 | 7509 | 7678 | 7418 | **6774** |
| collapse | burst_mean | 65071 | 63682 | 57263 | **55603** |
| collapse | dirty_avg | 169.8 | 165.3 | 160.3 | **160.1** |
| fill | fill_ms / hop | 79335 / 1.02 | 78118 / 1.00 | 81306 / 1.32 | 81318 / 1.32 |

`fill` 与 `collapse` 几乎逐位不变（fill 81306→81318、collapse dirty 160.3→160.1），符合预期：v4 只改守卫分支。
**v4 是首个在 attack 原始修复延迟上低于 ref-go/ref-py 的 chaos 变体**（7351 / 21165 vs 7851 / 23929）。

## 归因：为什么 v3 之前落后

7 seeds 归因排除了「卡冷却」这一猜测——守卫窗口内 ops 数 v3 与 ref 几乎相同（1568 vs 1582）、`cooling = 0`。
真正差异是**移动代价**：v3 守卫 hop 5.65 vs ref-py 5.15。首遍 fill 阶段 v3 hop 1.32（ref-py 1.00）使 token
落点更分散，进一步放大守卫阶段的跳距。软区域把守卫选点也约束在本区，直接压低跳距与修复延迟。

## 口径说明：为什么 ref-go 从 67.3 变成 64.7

`hard/`（9 策略）里 ref-go 67.3 #1，本目录（10 策略）里 64.7 #4——**这不是 ref-go 变差**，
而是反对数稳健 Z 以组内中位数为中心的相对评分：加入一个更强的 v4 后中位数与 MAD 尺度上移，
所有策略的绝对分被同向压低。原始指标可以佐证：ref-go 的 attack repair_mean 7851 / dirty_avg 177.3
与 `hard/` 归档的 7577 / 176.7 属同一水平（run-to-run 抖动）。**跨目录比较请用原始指标，不要直接比综合分。**

## 复现

```bash
make scheduler-eval
python3 tools/run_hard_suite.py \
  --seeds 20261217,20261218,20261219,20261220,20261221,20261222,20261223 \
  --jobs 4 --out-dir docs/scheduler-eval/hard-v4 \
  --html scheduler_leaderboard_hard_v4.html
```

`discover_versions` 已跳过 `hard` 与 `hard-*`，本目录不混入默认版本记录。

## 未做的后续项

- **fill 阶段区域内连续遍历**（方案 B）：v4 的 fill hop 仍是 1.32（ref-py 1.00），fill 60.2 vs ref-py 68.1
  仍是短板。先前「固定 Hilbert 切片」试验让 collapse 51.3→59.7s 已回退；需用「保留 Voronoi 归属 + 区域内
  Hilbert 序」规避，尚未验证。
- **`lost_count_` 接入修复优先级（P1-1）**：仍只用于调试。
- **守卫巡逻配额（P1-3）**：守卫无 suspect 时仍按固定声呐密铺中心顺序巡逻，未按区域最旧观测选点。
