# scheduler-eval 版本化数据

每个版本一个子目录，各自保留该版本完整的 `seed_*.csv`；升级调度器时**不要覆盖旧版本**，开一个新版本目录并重跑全部参评调度器（同 seed 集合）。

```
docs/scheduler-eval/
  v1/seed_20261217.csv ...   # 2026-12-19：7 策略（classic / newsch1122 / ref-py / ref-go / full-go / chaos-guard / naive）
  v2/seed_20261217.csv ...   # 2026-12-20：8 策略（v1 + chaos-guard-p02，即 P0-2 状态模型）
  v3/seed_20261217.csv ...   # 2026-12-20：9 策略（v2 + chaos-guard-v3，动态软区域 + 尾部匹配）
  hard/seed_20261217.csv ... # 2026-12-21：硬配置高区分度 5 场景 × 9 策略（48×36，24/32/8 + collapse 8/8/4/120s，fill/attack/hotspot/collapse/burst）
  hard-v4/seed_20261217.csv ... # 2026-12-22：硬配置 5 场景 × 10 策略（+ chaos-guard-v4，守卫 suspect 修复也走软区域）；hard/ 保留为 v3 口径对照
```

排行榜脚本把每个版本作为一栏输出「版本记录」，主榜单取传入的 CSV（通常是最新版本）：

```bash
python3 tools/scheduler_leaderboard.py docs/scheduler-eval/v3/seed_*.csv \
  --history-dir docs/scheduler-eval \
  --html scheduler_leaderboard.html --width 32 --height 24
```

复用已有代码时只跑测评、不重跑全部策略也可以，但**组内 median/MAD 归一化随候选集变化**；跨版本比较请看原始指标（`docs/scheduler-benchmark.md` §6 与页面原始指标对照）。

## 硬配置高区分度测试（`docs/scheduler-eval/hard/`）

默认三场景（32×24）下前 5 名挤在 1.3 分内、CI 重叠；为拉开区分度另建独立硬配置套件（不覆盖 v1/v2/v3，也不混入版本记录）：
`./scheduler-eval --preset hard` = 48×36、常规槽位 24/32/8、corrupt 25 px/s、attack 60 s、事件窗口 70 s/周期 15 s、burst 30 px、
热点方块 10×10；新增 **collapse** 重创恢复（开局一次性静默覆盖 45% known 像素、槽位 8/8/4、独立 120 s 窗口，触发 `chaos-guard` 的 60% 阈值 RECOVER）；
场景 `fill/attack/hotspot/collapse/burst`，权重 `fill 10% + attack 35% + hotspot 20% + collapse 20% + burst 15%`（`scheduler_leaderboard.py --suite hard`）。
7 seeds 重测（20261217–20261223，2026-12-22）结果：ref-go 67.3±1.3 > ref-py 66.9±1.8 > chaos-guard 65.6±1.3 > chaos-guard-p02 65.4±1.2 >
chaos-guard-v3 65.1±1.7 > full-go 54.1±1.6 > newsch1122 9.9 > classic 5.6 > naive 0.3；top5 平均 CI 1.44、top5 内 CI 非重叠 0/10，
bootstrap #1 ref-go 62% / ref-py 28%，top3 ref-go 99% / ref-py 91%；collapse 场景 v1 74.3 / p02 74.3 / v3 74.1 / ref-py 68.8 / ref-go 65.5 / full-go 46.1（6 家 7/7 全部完成）。
详细设计、方案对比、原始指标、`hotspot`/`wipe` 用法与 64×48 下发现的 P0-2 `RECOVER` 空转修复见 **`hard/README.md`**；
复现：`python3 tools/run_hard_suite.py --jobs 4`。

### hard-v4：守卫 suspect 修复接入软区域（`chaos-guard-v4`，2026-12-22）

v3 的软区域只覆盖 `step_fill`/`step_recover`，守卫 `step_guard` 仍是 v1 的「每槽纯最近 suspect」，而 attack 35% 权重正落在该路径。
7 seeds 归因排除「卡冷却」（守卫窗口内 ops 1568 vs ref 1582、`cooling=0`），确认是移动代价（守卫 hop 5.65 vs ref-py 5.15）。
`chaos-guard-v4` 把守卫 suspect 修复也接入软区域代价（复用 `soft_select_and_submit`，`use_tail=false`），`fill`/`recover` 与 v3 逐位一致；
`CHAOS_GUARD_SOFT=1/0` 可在任意 chaos 变体强制开/关，`CHAOS_GUARD_SOFT_BASE/PCT` 调跨区惩罚。
`hard-v4/`（10 策略 × 7 seeds）结果：**v4 68.9±0.8 #1** > v3 65.3±1.2 > v1 65.2±1.3 > ref-go 64.7±1.7 > p02 64.0±0.8 > ref-py 63.1±2.0 >
full-go 50.6±1.2 > newsch1122 1.8 > classic 0.8 > naive 0.2；bootstrap **#1 = v4 100%**、留一场景 top1 **5/5 全为 v4**；
原始指标 attack repair_mean 7351 / p95 21165 优于 ref-go 7851 / 23929（首个在 attack 原始修复延迟上低于 ref 系的 chaos 变体），fill/collapse 逐位不变。
⚠️ 跨目录不可直接比综合分（ref-go 在 `hard/` 67.3、在 `hard-v4/` 64.7 是稳健 Z 组内相对效应，非变差），详见 **`hard-v4/README.md`**。

## v3 变更：动态软区域 + 尾部匹配（`chaos-guard-v3`）

在 `chaos-guard-p02`（v2）上把全铺满/恢复模式的选点从“纯全局最近”改为两项机制（守卫 `step_guard` 未改）：

1. **动态软区域（Voronoi 归属，不写死静态分区）**
   - 每 `c0/5`（≈0.2s 等效）按各 bound 槽位当前位置（`projected_idx`；刚绑定无位置时沿行序均匀取虚拟锚点）重算全图 `owner[idx]`；
   - 选点采用**软代价**：本区候选代价 `d`，跨区候选 `d + 4 + d/5`（约 +20%+4 格），在可画候选里取最小代价（同代价优先本区）；
   - 每个归属周期跨区次数上限 = 槽位数 S（仅作安全阀，不限制正常调度）。实现中曾把上限设为 `S/4`（≈每 0.2s 仅 4 次跨区），当本区最近像素已被 `pending` 占用而邻区有 1 格近点时会被迫等待/走远，导致 fill 53.9s→55.1s、hop 1.31→1.50；改成 S 后恢复中性。
   - 所有可画性判断用与 `TokenPainter::ready_for` 等价的 `ready_limit()`（先由快照算 `max_d = (now - projected_time - c0)/k`），利用“冷却时间随距离单调增加”过滤候选，避免对每个候选加锁调用 `ready_for`；提交前再调一次 `ready_for` 做最终校验。
2. **尾部匹配**
   - 当剩余非 pending 候选数 `<= tail_k(默认2) × 槽位数` 时，构造“空闲槽位 × 候选像素”距离矩阵（仅保留 `d <= max_d` 的可画对），按距离升序贪心匹配（每槽/每像素至多一次），再逐个提交；
   - 用 `CHAOS_TAIL_K` 可调（0 关闭），用于削减收尾交叉抢跑与长距离跳转。
3. 其他可调环境变量：`CHAOS_STEAL_BASE`（默认 4）、`CHAOS_STEAL_PCT`（默认 20）、`CHAOS_STEAL_BUDGET`（默认 S）、`CHAOS_REGION_DIV`（默认 5，归属周期 = `c0/div`）。

### v3 默认三场景对比（同批 v3 数据 3 seeds，`chaos-guard-p02` vs `chaos-guard-v3`）

| 指标 | chaos-guard-p02 (v2) | chaos-guard-v3 |
|---|---:|---:|
| fill 铺满 / t50 / t90 | 53.94s / 25.3 / 47.9 | 53.92s / 25.3 / 47.9 |
| fill hop / 吞吐 | 1.31 / 14.24 | 1.31 / 14.24 |
| attack 首遍 | 22.8s | 22.8s |
| attack 修复均值 / p95 / n | 4.48s / 16.8s / 515 | 4.19s / 16.2s / 521 |
| attack 末端脏像素 / 均值 | 51 / 44.0 | 49 / 42.7 |
| attack 空转 / hop | 38.5% / 4.01 | 38.0% / 4.04 |
| burst 恢复均值 / 最大 / 未恢复 | 9.3s / 10.9s / 1 | 7.9s / 9.0s / 1 |
| 综合指数（v3 榜单） | 57.4 ± 2.9 | 60.9 ± 2.1 |

- **结论：默认场景与 v2 基本等价（方向略好，主要差异在 CI/时序抖动内）**。32×24 上贪心最近本身已接近 hop 1.31；软区域在均匀铺满时几乎没有额外代价（惩罚 0~8/0~50% 在无预算限制下实测结果完全一致），尾部匹配只覆盖最后 ≤2S 个像素，因此对 fill 影响 <0.1%。
- **高覆盖 cr90 attack（3 seeds）也基本同档**：v2 vs v3 = `ok/s 33.75 vs 33.74`、`hop 1.83 vs 1.85`、`dirty_end 465 vs 471`、`dirty_avg 415.4 vs 412.5`、`repair_n 2008 vs 2011`、`p95 29.6s vs 27.9s`（吞吐相同，延迟差异在抖动内）。
- **大画布抽测（64×48 / 40 paint 槽 / fill 单 seed）**：v2 88.90s hop 1.52 vs v3 88.58s hop 1.52，同样基本持平。
- 价值定位：v3 把“当前位置 → 动态区域归属 → 软代价选点 → 尾部全局匹配”骨架搭好，为后续把 `lost_count_` / 瓦片损伤权重接入 **修复优先级**、以及按区域做巡检配额（P1-1/P1-3）提供落点；在当前默认指标上它不是提分项。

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
