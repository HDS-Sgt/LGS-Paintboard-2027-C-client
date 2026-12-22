# 硬配置高区分度测试（`--preset hard`）

目标：让 9 个调度器在**同一口径**下拉开差距，并且尽量让评分对 seed 抖动稳健。默认 32×24 / 16·20·4 场景里前 5 名挤在
1.3 分内（CI 互相重叠），top-1/top-2 只差 0.1 分；本套件把画布、槽位、损坏强度与损坏形态同时加难，并用
`collapse`（重创恢复）考察大面积损坏后的恢复能力，触发 `chaos-guard` 系列的 60% 阈值 RECOVER 分支。

## 配置（`./scheduler-eval --preset hard`）

| 项 | 默认（`docs/scheduler-eval/v3/`） | 硬配置（本目录） |
|---|---|---|
| 画布 | 32×24（768 px） | **48×36（1728 px，2.25×）** |
| 槽位 paint/repair/sonar | 16/20/4（attack 池 40） | **24/32/8（attack 池 64；fill 只用 paint 24）；collapse 专用 8/8/4** |
| 持续覆盖 `attack` | 10 px/s，60 s | **25 px/s，60 s** |
| 定时事件窗口 / 周期 | 60 s / 20 s | **70 s / 15 s**（`collapse` 独立 **120 s**） |
| `burst` | 每 20 s 覆盖 30 px | **每 15 s 覆盖 30 px** |
| `hotspot` | — | **每 15 s 随机覆盖 10×10 方块（~100 px）** |
| `collapse`（新增） | — | **开局一次性静默覆盖 45% known 像素（~778 px），之后不再注入；槽位 8/8/4；120 s 窗口测全图重新正确的恢复时间与整窗脏像素积分** |
| 时间加速 | scale 0.05（20×） | scale 0.05（20×） |

`--preset hard` 把 `--scenarios` 设为 `fill,attack,hotspot,collapse,burst`；`wipe`（周期性 `--wipe-frac` 的大面积随机覆盖）与
`--hotspot-side` / `--wipe-frac` / `--collapse-frac` / `--collapse-slots P/R/S` / `--collapse-ms N` 也可单独通过 CLI 使用，但未纳入硬配置主榜。

两个 `collapse` 设计点是关键：
- **槽位 8/8/4**：24/32/8 时重创在 70 s 内全员 23–31 s 恢复、`legal` 估算始终 >60%，`chaos-guard` 的阈值分支从不触发；
  8/8/4 下守卫进入时 `legal≈35%`，chaos 三代切入 `RECOVER(all-paint)`（`CHAOS_DEBUG=1` 可见
  `legal=35.0% -> RECOVER`，随后 `legal=65% -> GUARD`），ref-go/ref-py 继续 sonar+repair，重创场景才有区分度。
- **120 s 窗口**：恢复时长集中在 51–77 s，若窗口取 70 s，ref-py/full-go 会 1/3 seed 踩线超时，综合分 CI 被放大到
  ±8–12（见下文方案对比）；开足 120 s 后所有能恢复的策略都自然完成，评分改用连续恢复时长 + 脏像素均值，不再有边界截断效应。

## 评分（`--suite hard`）

按当前口径定义：`attack` 持续抗扰 35%，三种事件型维护场景（`hotspot` 20%、`collapse` 20%、`burst` 15%）合计 55%，`fill` 首遍 10%：

```
综合指数 = fill 10% + attack 35% + hotspot 20% + collapse 20% + burst 15%
```

各场景内部维度仍使用 `tools/scheduler_report.py` 的反对数稳健 Z 归一化（v2）；`collapse` 维度：
重创恢复率（2.4）、恢复时长（1.4，乘覆盖因子）、恢复上限（0.6）、未恢复重创（1.2）、重创脏像素均值（1.2），
通用维度吞吐 0.4 / 冷却 0.1 / 空转 0.2 / 局部性 0.2。

顺带修正（`scheduler_report.py` 聚合）：`burst_mean_ms`/`burst_max_ms` 只统计 `burst_n>0` 的 run、
`repair_*` 只统计 `repair_n>0` 的 run，避免未恢复/未修复 run 的 0 值混入均值把失败算成“更快”。

## 方案选择：窗口取 120 s，权重按当前口径

同一份 3 seeds 数据上比较了多种口径（top6 竞争组；bootstrap 为 3 seeds 有放回重采样 3000 次）：

| 方案 | top6 平均 CI | CI 非重叠对数 | bootstrap #1 | 去任一场景 top1 翻转 | 评价 |
|---|---:|---:|---|---|---|
| 70s 窗口，10/40/5/30/15 | 4.65 | 3/15 | v3 72% / ref-py 28% | 是（去 collapse→ref-py） | 截断噪声大 + collapse 30% 过度放大机制匹配 |
| 不计 collapse，10/45/30/15 | 1.68 | 8/15 | ref-py 97% | 是（去 attack→ref-go） | 最稳但完全不考重创 |
| 120s 窗口，10/40/5/30/15 | 1.70 | 7/15 | ref-py 100% | 是（去 burst→v3） | 窗口干净，collapse 仍占 30% |
| 70s 窗口，collapse 15% | 3.07 | 3/15 | v3 60% / ref-py 40% | 是（2 次翻转） | 截断噪声仍在 |
| 120s 窗口，collapse 15%（10/45/15/15/15） | 1.26 | 9/15 | ref-go 74% / v1 26%，top3 锁定 96–100% | top1 仅去 attack→v3，top3 集合 5/5 不变 | 窗口干净、CI 最小，attack 权重 45% |
| 120s 窗口，attack 65%（10/65/5/5/15） | 1.26 | 8/15 | ref-go 97% / v1 3%；top3 ref-go,v1 100% | top1 4/5 不变（仅去 fill→full-go），full-go 升回第 4 | attack 主导，full-go 受益 |
| **120s 窗口，10/35/20/20/15（本方案，7 seeds）** | **1.48**（top6）/ **1.44**（top5） | **5/15**（top6）/ 0/10（top5） | **ref-go 62% / ref-py 28% / v3 5% / v1 2% / p02 2%；top3 ref-go 99% / ref-py 91% / v1 53%** | top1 4/5 ref-go（仅去 attack→ref-py） | top5 CI 仍重叠（1.3 分内），但 top5→top6 差 11.5 |
| 五场景均权 20% | 3.22 | 5/15 | v3 60% / ref-py 40% | 是 | 截断噪声仍在且 fill 权重过高 |

旧方案（70s+30%）的截断噪声明显更大；当前口径（120s + 10/35/20/20/15）在 2026-12-22 的 **7 seeds** 重测中 top5 平均 CI 1.44、
top5 CI 相互重叠（0/10），但 top5 与 full-go 之间完全分开（top6 平均 CI 1.48、非重叠 5/15）。bootstrap #1 为 ref-go 62% / ref-py 28% / v3 5% / v1 2% / p02 2%，
top3 概率 ref-go 99% / ref-py 91% / v1 53%；留一场景 top1 4/5 为 ref-go（仅去 attack 时→ref-py）。
前五排名：ref-go 67.3 > ref-py 66.9 > chaos-guard v1 65.6 > p02 65.4 > v3 65.1；**chaos 三兄弟分差 0.5 以内，属于同一档**。

## 7 seeds 结果（20261217–20261223，2026-12-22 重测，全部 9 调度器）

| 排名 | 调度器 | 综合 ±95%CI | fill | attack | hotspot | collapse | burst |
|---|---|---:|---:|---:|---:|---:|---:|
| 1 | ref-go | **67.3 ± 1.3** | 65.6 | **65.7** | **74.5** | 65.5 | **64.7** |
| 2 | ref-py | 66.9 ± 1.8 | 67.2 | 63.2 | 73.5 | 68.8 | 63.9 |
| 3 | chaos-guard (v1) | 65.6 ± 1.3 | 60.1 | 60.8 | 72.5 | 74.3 | 60.0 |
| 4 | chaos-guard-p02 | 65.4 ± 1.2 | 60.1 | 60.8 | 71.5 | 74.3 | 59.4 |
| 5 | chaos-guard-v3 | 65.1 ± 1.7 | 60.3 | 59.3 | 70.5 | **74.1** | 62.8 |
| 6 | full-go | 54.1 ± 1.6 | 27.4 | 74.5 | 38.4 | 46.1 | 56.1 |
| 7 | newsch1122 | 9.9 ± 0.1 | 66.7 | 8.4 | 0.2 | 0.3 | 1.2 |
| 8 | classic | 5.6 ± 0.1 | 46.5 | 1.9 | 0.2 | 0.1 | 1.2 |
| 9 | naive | 0.3 ± 0.0 | 1.2 | 0.1 | 0.2 | 0.1 | 0.9 |

3 seeds 原始指标均值（`collapse` 恢复均值只统计成功恢复的 run；未恢复见 `unrec`）：

| 调度器 | fill(ms / hop) | attack dirty_avg / end / p95 | hotspot 均值 / unrec | collapse 恢复 / unrec / dirty_avg | burst 均值 / unrec |
|---|---|---|---|---|---|
| ref-go | 79.3s / 1.02 | **177 / 220 / 22.2s** | 4.4s / 0 | 65.5s / 0 / 170.0 | 8.5s / 0.4 |
| ref-py | 78.1s / 1.00 | 181 / 221 / 24.2s | 4.6s / 0 | 63.3s / 0 / 165.1 | 8.6s / 0.4 |
| chaos-guard | 81.4s / 1.32 | 183 / 224 / 24.9s | 4.6s / 0 | 57.4s / 0 / 162.2 | 9.4s / 0.4 |
| chaos-guard-p02 | 81.4s / 1.32 | 183 / 225 / 25.6s | 4.6s / 0 | 57.1s / 0 / 162.4 | 9.3s / 0.4 |
| chaos-guard-v3 | 81.3s / 1.32 | 186 / 232 / 25.2s | 4.7s / 0 | **58.1s** / 0 / **160.4** | 9.0s / 0.1 |
| full-go | 104.1s / 3.35 | 151 / 166 / 15.6s | 6.8s / 0 | 76.8s / 0 / 202.7 | 9.1s / 0 |
| newsch1122 | 78.4s / 1.00 | 487 / 873 / 39.0s | – / 3 | – / 1 / 740.8 | – / 4 |
| classic | 90.6s / 1.37 | 561 / 980 / 30.4s | – / 3 | 未完成首遍* | – / 4 |
| naive | – / 24.49 | 572 / 1004 / – | – / 3 | 未完成首遍* | – / 4 |

\* `collapse` 槽位 8/8/4 下 classic/naive 在 240 s 首遍上限内铺不满（`completed=0`），未进入重创阶段，重创维度记 0。

## 区分度与结论

- **`collapse` 连续恢复时间**：chaos 三代 57.1–58.1 s（dirty_avg 160–162）< ref-py 63.3 s < ref-go 65.5 s < full-go 76.8 s（dirty_avg 202.7）；
  场景得分 v1/p02 74.3、v3 74.1 / ref-py 68.8 / ref-go 65.5 / full-go 46.1。6 家可恢复策略 7/7 seed 全部完成。
- **综合分**：ref-go 67.3±1.3 #1、ref-py 66.9±1.8 #2、v1 65.6±1.3 #3、p02 65.4±1.2 #4、v3 65.1±1.7 #5、full-go 54.1±1.6 #6；
  top5 区间 65.1–67.3（跨度 2.2）CI 仍两两重叠，chaos 三兄弟仅差 0.5 属于同档；ref-go/ref-py 领先 chaos 约 1.3–2.2 分，bootstrap #1 ref-go 62% / ref-py 28%，
  top3 概率 ref-go 99% / ref-py 91% / v1 53%。#5→#6 差 11.0，#6→#7 差 44.2。
- **各策略定位**：ref-go 三项第一（attack 65.7 / hotspot 74.5 / burst 64.7）且 fill/collapse 不拖后腿；ref-py fill 第一（67.2）；
  chaos 三代靠 collapse 74.1–74.3 维持中游，但 fill（60.1–60.3）与 attack（59.3–60.8）均低于 ref 系；full-go attack 74.5（p95 15.6s）仍与 ref-go 并列第一，
  但 fill 27.4 / hotspot 38.4 / collapse 46.1 三项短板将其挡在第 6。
- **稳定性**：7 seeds top5 平均 CI 1.44、top5 内部非重叠 0/10（说明 #1–#5 顺序仍不能完全说死，但 bootstrap 给出 ref-go/ref-py 明显占优）；
  留一场景 top1 4/5 为 ref-go（仅去 attack→ref-py）。7 seeds 中每策略单次范围：ref-go 65.1–70.7、ref-py 63.2–70.8、v1 63.5–68.2、p02 63.5–68.2、v3 62.4–68.6。
- **口径说明**：`attack` 持续覆盖 25 px/s / 60 s 在 48×36 上累计破坏约 1500 px（≈0.87 个画布），稳态脏像素约 10%（153–190 px）；若实际“大面积”指并发脏像素比例更高（如 40–60 px/s），需调整 `--corrupt-rate` 并重跑。
- **注意**：默认三场景（v3 榜）与版本记录不受硬配置影响；`discover_versions` 已跳过 `hard/`。

## 顺带修复：P0-2 大画布 RECOVER 空转

把画布加到 64×48（fill≈45s > 30s 新鲜窗口）测试时发现 `chaos-guard-p02`/v3 在进入守卫后立即掉入 RECOVER 并卡死：
- `refresh_belief()` 的 `legal_ratio` 把“Belief 正确但观测超过 30s 新鲜窗口”的像素算不合法；
- 但 `bad_` 只收“未知/错色”像素，**不含过期但正确的像素**；
- 于是 legal<60% 触发 `RECOVER`，而 `step_recover()` 只从 `bad_` 选点，没有任务 → 全部空闲，无新声呐 → 合法率永不回升。

修复：`refresh_belief()` 把“过期但 Belief 正确”的像素也放入 `bad_`（作为“待重新观测”目标重画刷新声呐与新鲜度），
`legal_ratio` 定义不变。默认 32×24 的 attack/burst 首遍 22.7s < 30s，不触发该路径，v1/v2/v3 归档数据不受影响（`CHAOS_DEBUG=1` 确认仅 enter guard legal=100%）。
在 64×48/82 槽位下修复后 p02 attack 从 dirty_avg≈845 恢复为 ≈396、hotspot 从 0 次恢复变为 mean≈5.4s。

## 新增/变更 CLI

```bash
./scheduler-eval --preset hard --scenarios collapse --scheduler chaos-guard-v3 --seed 20261217
./scheduler-eval --preset hard --scenarios collapse --collapse-frac 0.45 --collapse-slots 8/8/4 --collapse-ms 120000 --scheduler ref-go
./scheduler-eval --help   # 场景：fill,attack,burst,hotspot,wipe,collapse（all 含 6 个）
```

`collapse` 复用 `burst_n / burst_mean_ms / burst_max_ms / burst_unrecovered` 字段（一次事件），并照常输出
`dirty_avg / dirty_max / dirty_end / corruptions / repair_*`。

## 复现

```bash
make scheduler-eval
# 单个硬配置场景：
./scheduler-eval --preset hard --scenarios collapse --scheduler chaos-guard-v3 --seed 20261217
# 全套 3 seeds（并行 4 进程，约 4.5 分钟；写 docs/scheduler-eval/hard/seed_*.csv + scheduler_leaderboard_hard.html）：
python3 tools/run_hard_suite.py --jobs 4
# 或手动生成页面：
python3 tools/scheduler_leaderboard.py docs/scheduler-eval/hard/seed_*.csv \
  --suite hard --width 48 --height 36 --html scheduler_leaderboard_hard.html
```

页面快照：根目录 `scheduler_leaderboard_hard.html`；原始 CSV：`docs/scheduler-eval/hard/seed_2026121{7,8,9}.csv`。
