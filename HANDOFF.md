# 交接摘要（2026-12-21，开新会话用）

> 本文件 + `AGENTS.md` + `docs/ONBOARDING.md` 是入口；不凭记忆猜代码。
> 本轮完成状态、评测口径与遗留项以此为准；最新提交哈希看 `git log -1`。

## 0. 一分钟状态

- 仓库：`HDS-Sgt/LGS-Paintboard-2027-C-client`，分支 `main`，remote `origin`（HTTPS）。2026-12-23 已把 `44526f0`（v4）/`d955dc7`（迁入生产）/`f6070d3`（绑定失败原因）/`f75ec7f`（失败槽位全量打印 + dry-run 清理）推送到 main；2026-12-24 默认调度器切到 `chaos-guard-v4`（见变更记录 20）。
- 工作区数据：`docs/scheduler-eval/` 为**版本目录 + 硬配置套件**——`v1/` 7 策略基线、`v2/` 8 策略（P0-2）、`v3/` 9 策略（+ `chaos-guard-v3`）、`hard/` 硬配置 5 场景 × 9 策略、`hard-v4/` 硬配置 5 场景 × 10 策略（+ `chaos-guard-v4`，v3 口径基线保留在 `hard/`）（`fill/attack/hotspot/collapse/burst`，48×36，常规 24/32/8、collapse 8/8/4 + 120s 窗口）。`scheduler_leaderboard.html`、`scheduler_leaderboard_hard.html`、`scheduler_leaderboard_hard_v4.html` 已入库；编译产物仍忽略。
- 调度器：10 个策略 `classic / newsch1122 / ref-py / ref-go / full-go / chaos-guard / chaos-guard-p02 / chaos-guard-v3 / chaos-guard-v4 / naive`。**2026-12-22 起全部迁入 `src/scheduler/` 并接入生产 `./main --scheduler <name>`**；**2026-12-24 起生产默认改为 `chaos-guard-v4`**（原默认 `newsch1122`）；`testfiles/scheduler_eval.cpp` 复用同一份实现。
- 默认三场景排行榜（v3，fill 10/attack 65/burst 25，3 seeds）：`ref-py` 62.1±2.6 / `chaos-guard` 61.0±3.0 / `full-go` 60.9±0.5 / `chaos-guard-v3` 60.9±2.1 / `ref-go` 60.8±3.7 / `chaos-guard-p02` 57.4±2.9 / `newsch1122` 14.8 / `classic` 6.6 / `naive` 1.8（top5 挤在 1.3 分内）。
- **新增硬配置高区分度测试（collapse 120s + 10/35/20/20/15 权重，2026-12-22 补到 7 seeds：20261217–20261223）**：
  1. `ref-go` 67.3 ± 1.3（attack 65.7 / hotspot 74.5 / burst 64.7 均第一）
  2. `ref-py` 66.9 ± 1.8（fill 67.2 第一）
  3. `chaos-guard` (v1) 65.6 ± 1.3
  4. `chaos-guard-p02` 65.4 ± 1.2
  5. `chaos-guard-v3` 65.1 ± 1.7（collapse 74.1）
  6. `full-go` 54.1 ± 1.6（attack 74.5 并列第一，但 fill 27.4 / hotspot 38.4 / collapse 46.1 拖累）
  7. `newsch1122` 9.9 ± 0.1
  8. `classic` 5.6 ± 0.1
  9. `naive` 0.3 ± 0.0
  权重 fill 10% + attack 35% + hotspot 20% + collapse 20% + burst 15%；collapse 槽位 8/8/4 + 120s 窗口使 `legal≈35%` 触发 `chaos-guard` RECOVER（恢复 v1 57.4 / p02 57.1 / v3 58.1 / ref-py 63.3 / ref-go 65.5 / full-go 76.8 s，6 家 7/7 全部完成）。7 seeds top5 平均 CI 1.44、top5 内部非重叠 0/10，bootstrap #1 ref-go 62% / ref-py 28%、top3 ref-go 99% / ref-py 91% / v1 53%，留一场景 top1 4/5 为 ref-go（去 attack→ref-py）。**3 seeds 曾出现 p02 65.3 #1、ref-go 64.6 #4 的翻转，扩到 7 seeds 后回到 ref-go/ref-py 前二，chaos 三兄弟 65.1–65.6 同档**。详见 `docs/scheduler-eval/hard/README.md`。
- 排行榜「版本记录」：`--history-dir docs/scheduler-eval` 会把 v1/v2/v3 各算一栏；硬配置独立页面不混入版本记录（`discover_versions` 跳过 `hard` 与 `hard-*`）。
- **v4 新增（2026-12-22）：`chaos-guard-v4` 硬配置 7 seeds 登顶**：把守卫 `step_guard` 的 suspect 修复选点也接入软区域代价（v3 的软区域只覆盖 fill/recover，而 attack 35% 权重落在未优化的守卫路径）。`hard-v4/` 10 策略结果：**v4 68.9 ± 0.8 #1** > v3 65.3 ± 1.2 > v1 65.2 ± 1.3 > ref-go 64.7 ± 1.7 > p02 64.0 ± 0.8 > ref-py 63.1 ± 2.0 > full-go 50.6 ± 1.2 > newsch1122 1.8 > classic 0.8 > naive 0.2；bootstrap **#1 = v4 100%**、留一场景 top1 **5/5 全为 v4**；原始指标 attack repair_mean 7351 / p95 21165 优于 ref-go 7851 / 23929（**首个在 attack 原始修复延迟上低于 ref 系的 chaos 变体**），fill 与 collapse 逐位不变。⚠️ ref-go 在 `hard/` 是 67.3、在 `hard-v4/` 是 64.7，这是稳健 Z 的组内相对效应（加入更强的 v4 后中位数上移），**不是 ref-go 变差**；跨目录比较请用原始指标。详见 `docs/scheduler-eval/hard-v4/README.md`。

## 0.5 下一个人先做（5 分钟）

```bash
cd ~/桌面/tcsmgg/paintboard
git status --short
git log --oneline -3
make -j4 && make scheduler-eval

# 核心自测（14 个；均应 rc=0）
for t in protocol_test tick_selftest board_test queue_test fake_transport_test \
         classic_target_test classic_scheduler_test new_sch1122_test \
         new_sch1122_paint_test new_sch1122_sonar_test new_sch1122_repair_test \
         sonar_tiling_test cli_test alternate_scheduler_test; do
  ./testfiles/$t || echo "FAIL $t"
done

make test-fake-server

# 重新生成排行榜（最新版本 + 版本记录；输入已入库）
python3 tools/scheduler_leaderboard.py docs/scheduler-eval/v3/seed_*.csv \
  --history-dir docs/scheduler-eval \
  --html scheduler_leaderboard.html --width 32 --height 24

# 硬配置高区分度测试（3 seeds × 9 调度器 × 5 场景，并行 4 进程，约 4 分钟）
python3 tools/run_hard_suite.py --jobs 4
```

`make -q` 无输出且 rc=0 表示二进制最新；mtime 异常先 `make fix-mtime`。

## 1. 项目是什么

对接 **2027 协议**的 C++20 像素画板客户端：
- 公共流 `wss://<host>/ws?public=1`：`RULES` / `SNAPSHOT` / `PUBLIC`（实机公共画面延迟 60s）。
- 工作流 `wss://<host>/ws?public=0`：绑定槽位、发 `BATCH`、收 `TICK`（结果/画笔/声呐/释放槽位）。
- 分层：`Board`（画面）、`PaintQueue`、`TokenPainter`、`WorkConnection`、`IScheduler`、`Engine`。
- 目标图 PNG/JPG/PPM；`--draw`、`--paint-loop`、`--daemon`。
- 本地开发资产：`fake-server`（理想网络 + TUI + 实时画布网页）、`scheduler-eval`（真实客户端栈 + 模拟服务端离线测评）、`tools/scheduler_report.py` / `scheduler_leaderboard.py`（归一化评分与排行榜）。

协议权威 `repo/ikapb/docs/protocol.md`（本地克隆，不入库）；字节表 `ikapb_protocol.md`。

## 2. 自 2026-11-22 以来的主要完成项

1. **Token 生命周期与回收**：`BAD_PAINT_TOKEN`（结果 3）让 `TokenPainter` 永久 `retired`，不再重绑；`WorkConnection` 把其 outbox 以 `BadToken` 回收给调度器；`SlotInvalid`（结果 2）重新 `want_bind`；retired 槽不参与后续 bind/flush。
2. **关闭码与重连策略**：`websock.hpp` 解析 Close 帧关闭码；`TcpTransport::recv` 抛 `WebSocketClosed(code)`；`Engine` 对 `4005` 停止（返回 2），对 `4000/4002` 长退避（30s 起封顶 300s），其余指数退避；`public_client` 同步处理关闭码。
3. **fake-server 理想网络化**：公共流改事件驱动即时推送（`public_wake_` 唤醒管道，帧版本一变立即推），零延迟/有序/无限流/无竞争者；工作连接关闭码注入并等 Close 握手。
4. **fake-server 实时画布网页**：`--frame-port` 下 `GET /` 仅 `<canvas>`；`/frame.ws` WebSocket 推送（16B 头 `w u32/h u32/version u64` 小端 + RGBA）；保留 `/frame.raw`（带版本 304）与 `/frame.bmp`；浏览器 WS 失败自动回退轮询；TUI 截图 `fake_server_tui.png`。
5. **NewSch1122 绑定 repair 槽修正**：不再无条件重画中心点，只按中心菱形覆盖区最新声呐修 damaged/stale 像素，每槽每轮最多 1 笔并轮转。
6. **scheduler-eval 与基准**：新增加测评程序（真实 `WorkConnection/Board/TokenPainter` + `SimServer ITransport`），三场景 `fill/attack/burst`、可扫描槽位/scale/seed/覆盖速率，输出 CSV；`tools/scheduler_report.py` 做归一化 + HTML 报告；`tools/scheduler_leaderboard.py` 做 AA 风格排行榜；`docs/scheduler-benchmark.md` 对比四参考仓库、指标与实测。
7. **参考调度器移植**：`ref-py`（concertb 单池蛇形+96 格 suspects）、`ref-go`（zzwdsj 主干 Hilbert+全局最近）、`full-go`（zzwdsj `sched.go` 完整 Engine 层：双层目标/六线工作区+协防/瓦片权重 VisualScore/Belief/duty/0.9→1 前后景交接/拍卖/scout）。`full-go` 在合成四象限目标上的适配与未迁移 Bot 项见 `docs/scheduler-benchmark.md` §6。
8. **归一化 v2（反对数稳健 Z）**：cost/gain 取方向化对数 → 组内 median + MAD/IQR 为尺度（下限 0.15）→ 截断 ±2.5 → sigmoid；百分比/比例/次数保留绝对映射；同值记 1、缺失记 0；修复延迟保留覆盖因子。
9. **维护导向权重**：综合指数 fill 10% / attack 65% / burst 25%；`attack` 维度覆盖：恢复率 3.0、修复均值/p95 各 1.5、修复产出 0.4、覆盖 0.3，通用维度降为吞吐 0.4 / 冷却 0.1 / 空转 0.3 / 局部性 0.2。
10. **chaos-guard（chaosGuard）正式固化**：本仓库新增单池阈值恢复策略（`testfiles/scheduler_eval.cpp`，`--scheduler chaos-guard`/`chaosGuard`，`all` 列表包含）；已重跑 3 seeds、更新 `docs/scheduler-eval/`、`scheduler_leaderboard.html`、`README.md`、`docs/scheduler-benchmark.md`、`testfiles/README.md`、`tools/*` 显示名/配色/方法说明；`scheduler_leaderboard.html` 取消忽略并入库。
11. **文档**：重写 `AGENTS.md` 与 `HANDOFF.md` 为当前状态；保留协议/连接/调度不变量与操作注意事项。
14. **硬配置高区分度测试 + P0-2 RECOVER 空转修复（2026-12-20）**：`scheduler-eval` 新增 `--preset hard`（48×36、24/32/8、corrupt 25、attack 60s、事件窗口 70s/周期 15s、burst 30、hotspot 10×10）、场景 `hotspot`/`wipe`、`--hotspot-side`/`--wipe-frac`；`tools/scheduler_leaderboard.py` 支持 `--suite hard`（fill 10/attack 45/hotspot 30/burst 15，0–100）与 hotspot 列；`tools/scheduler_report.py` 补 hotspot/wipe 维度；新增 `tools/run_hard_suite.py` 并行跑 3 seeds 并写 `docs/scheduler-eval/hard/` + `scheduler_leaderboard_hard.html`。发现并修复 `chaos-guard-p02/v3` 在 fill > 30s 新鲜窗口的大画布（64×48）进入 RECOVER 后因 `bad_` 不含过期正确像素而永久空转：`refresh_belief` 把过期正确像素也放入 `bad_` 重新观测。硬配置结果 ref-go 68.6±0.5 > v3 64.8 > v1 64.5±3.6 > p02 63.2 > ref-py 62.9±3.9 > full-go 55.7±0.8 > newsch1122 10.8 > classic 5.3 > naive 0.3。
13. **v3 动态软区域 + 尾部匹配（2026-12-20）**：`chaos-guard-v3` 在 p02 上加入动态 Voronoi 归属（每 `c0/5` 按当前位置重算，软代价本区 `d` / 跨区 `d+4+d/5`，跨区上限 S/周期）+ 尾部全局贪心匹配（剩余候选 ≤2×槽位）；`docs/scheduler-eval/v3/` 3 seeds × 9 策略；默认三场景与 v2 基本等价（fill 53.92s vs 53.94s、cr90 ok/s 33.74 vs 33.75），综合分 60.9 vs 57.4 在 CI 内；`scheduler_leaderboard.html`（含 v1/v2/v3 版本记录）、README/AGENTS/benchmark/docs/scheduler-eval 同步。
12. **P0-2 状态模型 + 版本化榜单（2026-12-20）**：`chaos-guard-p02` 落 `Belief(color,tick)`（只接受 `tick>=belTick`）、OK 乐观写入、`attempted`、duty 衰减判丢（2min 半衰 / bad≥5s / ratio 0.5，按 `c0` 等效秒）；阈值合法率改为 Belief + 30s 新鲜度（纯 Belief 在 cr90 下因未见覆盖而合法率虚高、60% 阈值不触发，评估时发现并修正）。`docs/scheduler-eval/` 按 `v1/`、`v2/` 留档，`scheduler_leaderboard.py` 新增 `--history-dir` 输出每版本一栏「版本记录」；`tools/scheduler_report.py` 配色、`DISPLAY_NAME`、README/AGENTS/benchmark/SCHEDULER-EVAL README 同步。
15. **collapse 重创场景 + 最终权重 10/35/20/20/15（2026-12-21）**：`scheduler-eval` 新增 `collapse` 场景（开局一次性静默覆盖 `--collapse-frac` 默认 0.45 的 known 像素，槽位 `--collapse-slots` 默认 8/8/4，窗口 `--collapse-ms` 默认 120000，复用 `burst_*` 字段；`all` 含 6 场景）；`--preset hard` 改为 `fill,attack,hotspot,collapse,burst`；`scheduler_report.py` 新增 collapse 维度与聚合修复（`burst_*` 只统计 `burst_n>0`、`repair_*` 只统计 `repair_n>0`）；`scheduler_leaderboard.py --suite hard` 最终权重 fill 10%/attack 35%/hotspot 20%/collapse 20%/burst 15%（120s 窗口让 6 家可恢复策略 3/3 全部完成；top6 平均 CI 1.30、CI 非重叠 9/15、bootstrap #1 ref-go 63%/v1 37%、top3 锁定 ref-go/v3/v1）；`discover_versions` 跳过 `hard/`；重跑 3 seeds 新榜 ref-go 67.2±1.3 > v3 66.9±0.6 > v1 66.9±1.6 > ref-py 64.4±1.8 > p02 63.4±0.8 > full-go 52.3±1.8 > newsch1122 10.0 > classic 5.3 > naive 0.3；文档同步。
16. **2026-12-22 重测硬配置全套**：回退 fill Hilbert/陈旧度巡逻等试验后，重跑 `run_hard_suite.py --seeds 20261217,20261218,20261219` 并重生成 `docs/scheduler-eval/hard/seed_*.csv`、`scheduler_leaderboard_hard.html` 与各文档；结果 p02 65.3 > v1 65.0 ≈ v3 65.0 > ref-go 64.6 > ref-py 64.2 > full-go 55.2（与上一轮 ref-go 67.2 #1 翻转，3 seeds 噪声大，top6 平均 CI 1.74、CI 非重叠 5/15）。
17. **2026-12-22 硬配置补到 7 seeds（20261217–20261223）**：重跑 63 个任务（9 策略 × 7 seeds × 5 场景，约 9.5 分钟），重生成 `docs/scheduler-eval/hard/seed_*.csv`、`scheduler_leaderboard_hard.html`；结果 ref-go 67.3±1.3 > ref-py 66.9±1.8 > chaos-guard 65.6±1.3 > p02 65.4±1.2 > v3 65.1±1.7 > full-go 54.1±1.6；top5 平均 CI 1.44、内部非重叠 0/10，bootstrap #1 ref-go 62% / ref-py 28%、top3 ref-go 99% / ref-py 91%；说明 3 seeds 的 p02 #1 是噪声，7 seeds 下 ref-go/ref-py 明显占优、chaos 三兄弟同档且 collapse 仍最强。文档同步。
18. **v4 守卫软区域（2026-12-22）**：诊断出 v3 的软区域只覆盖 `step_fill`/`step_recover`，守卫 `step_guard` 仍是 v1 的「每槽纯最近 suspect」，而 attack 35% 权重正落在该路径；7 seeds 归因排除「卡冷却」（守卫窗口内 ops 1568 vs ref 1582、`cooling=0`），确认是移动代价（hop 5.65 vs ref-py 5.15）。新增 `chaos-guard-v4`（别名 `chaosGuard-v4` / `chaosguard-v4` / `chaosGuardV4` / `chaos-guard-guardsoft`）：守卫 suspect 修复也走软区域代价，复用 `soft_select_and_submit`（`use_tail=false`），`fill`/`recover` 与 v3 逐位一致；`CHAOS_GUARD_SOFT=1/0` 可在任意 chaos 变体强制开/关，`CHAOS_GUARD_SOFT_BASE/PCT` 调跨区惩罚。`soft_select_and_submit` 改为返回提交数、跨区代价参数化（不影响 v3 行为）。`discover_versions` 扩展为跳过 `hard` 与 `hard-*`；`run_hard_suite.py` 纳入 v4；leaderboard/report 补显示名与配色。新增 `docs/scheduler-eval/hard-v4/`（10 策略 × 7 seeds × 5 场景，70 任务约 10 分钟）与 `scheduler_leaderboard_hard_v4.html`：**v4 68.9±0.8 #1** > v3 65.3±1.2 > v1 65.2±1.3 > ref-go 64.7±1.7 > p02 64.0±0.8 > ref-py 63.1±2.0 > full-go 50.6±1.2；bootstrap #1 v4 100%、留一场景 top1 5/5 全为 v4；原始指标 attack repair_mean 7351 / p95 21165 优于 ref-go 7851 / 23929，fill/collapse 逐位不变。`hard/`（v3 口径）保留为对照基线。

19. **全部调度器迁入生产端（2026-12-22）**：把 `testfiles/scheduler_eval.cpp` 里匿名命名空间的 6 组调度器（`EvalPoolSchedulerBase`/`NaiveScheduler`/`PoolRefScheduler`+`RefPy`+`RefGo`/`ChaosGuardScheduler`/`FullGoScheduler` 与 `hilbert_index`）原样切到 `src/scheduler/`（`pool_scheduler_base.hpp` 改名 `PoolSchedulerBase`，另 4 个头文件），eval 改为 include 复用、删掉内联副本（文件从 3714 降到 ~1406 行）；`config.hpp` `SchedulerKind` 加 8 项、`cli.cpp` `parse_scheduler`/usage 支持全部名称与别名、`engine.cpp` 加 `make_scheduler()`/`scheduler_kind_name()` 分派；补生产语义缺口：`PoolSchedulerBase::done()`（沿用 Classic 的常驻/值守/纯 paint 收尾语义，full-go 覆盖为按 Belief 判定）与 `note_paint_ok()`（OK 计入 `status.painted`，否则 `--limit` 失效、统计恒 0）。假服务端闭环验证 10/10 调度器：`target_10.png`（150 px）均可画满并自然退出，`--limit 20` 生效；`full-go` 单 token 反复重绘、8 token 收敛。README/AGENTS/HANDOFF/eval 注释同步。

20. **默认调度器切换到 chaos-guard-v4 + README 重点改版（2026-12-24）**：`SchedulerKind` 默认从 `NewSch1122` 改为 `ChaosGuardV4`（`config.hpp`），CLI `--help` 与 `cli_test` 同步；README 重写「调度器」章节：以「默认调度器：chaos-guard-v4」开篇，给出五阶段（fill/guard/RECOVER 三态）、v1→v4 演进（阈值恢复 / P0-2 Belief+duty / 动态 Voronoi 软区域+尾部匹配 / 守卫也走软区域）、硬配置 10 策略 × 7 seeds 榜单（v4 68.9±0.8 #1，bootstrap 100%，留一场景 5/5，attack repair_mean 7351 vs ref-go 7851）、调参环境变量、单池使用注意（三组 token 统一池 / 需要固定角色改用 newsch1122）；同步更新使用示例、参数表、评测与榜单入口、目录结构；QUICKSTART/AGENTS/HANDOFF 默认描述同步。

21. **绑定失败诊断与坏 token 清理（2026-12-22~23，f6070d3 / f75ec7f）**：`PaintStatus` 新增 `Banned`/`Closed`/`IpLimit`（4/5/6 不再混入 Error），`WorkConnection` 累计 `bind_fail_breakdown`，engine 打印全量失败槽位与原因分解；`--dry-run` + `IKAPB_BIND_WAIT` 可只绑定不绘画用于清理 tokens。实际清理 `tokens.json`：182 个 `bad_token`（槽位 2,46,866–1042,1258,3042,3212）删掉后 unique 3231→3049；`tokens.backup.json` 备份；复测 3049/3049 全绑定。生产调度器（chaos-guard-v4）23 日线上实测 painted 增长正常（`passes=0` 只是迁移调度器不维护 `status.passes`，仅显示）。

## 3. 最新评测结果（v2，3 seeds，32×24，槽位 16/20/4，维护导向）

| 排名 | 调度器 | 综合 ±95%CI | fill | attack | burst |
|---|---|---:|---:|---:|---:|
| 1 | ref-py | 62.1 ± 2.6 | 67.2 | 66.0 | 49.8 |
| 2 | chaos-guard（v1） | 61.0 ± 3.0 | 60.1 | 65.3 | 50.4 |
| 3 | full-go | 60.9 ± 0.5 | 32.8 | 71.6 | 44.4 |
| 4 | chaos-guard-v3 | 60.9 ± 2.1 | 60.2 | 64.9 | 50.7 |
| 5 | ref-go | 60.8 ± 3.7 | 64.4 | 64.8 | 48.8 |
| 6 | chaos-guard-p02（v2） | 57.4 ± 2.9 | 60.2 | 61.7 | 45.2 |
| 7 | newsch1122 | 14.8 ± 0.2 | 67.1 | 11.9 | 1.2 |
| 8 | classic | 6.6 ± 0.1 | 46.7 | 2.5 | 1.2 |
| 9 | naive | 1.8 ± 0.0 | 15.1 | 0.1 | 1.0 |

v3 vs v2 原始指标（同批 3 seeds）：fill 53.92s vs 53.94s（hop 均 1.31）；attack p95 16.2s vs 16.8s、均值 4.19s vs 4.48s、repair_n 521 vs 515、dirty_avg 42.7 vs 44.0、dirty_end 49 vs 51、noop 38.0% vs 38.5%、hop 4.04 vs 4.01；burst 恢复均值 7.9s vs 9.3s、最大 9.0s vs 10.9s、未恢复均 1。**默认场景基本等价**（差异在 CI/时序抖动内）。cr90 高覆盖（3 seeds）同档：ok/s 33.74 vs 33.75、hop 1.85 vs 1.83、dirty_end 471 vs 465、repair_n 2011 vs 2008、p95 27.9s vs 29.6s。大画布 64×48/40 paint 槽 fill 单 seed：88.58s vs 88.90s（hop 均 1.52）。实现注意：跨区上限最初设 S/4 会让 fill 慢到 55.1s/hop 1.50，改为 S（仅安全阀）后中性。

重要：**组内 median/MAD 归一化随候选集变化**，v1（7 策略）/v2（8 策略）/v3（9 策略）绝对分不能直接比；跨版本请看原始指标。v1：ref-py 63.6 / full-go 61.8 / ref-go 61.7 / chaos-guard 58.6 / newsch1122 15.1 / classic 7.0 / naive 1.8；v2：ref-py 61.7 / ref-go 60.8 / full-go 60.8 / chaos-guard 59.9 / chaos-guard-p02 59.6 / newsch1122 15.6 / classic 7.1 / naive 1.8。

## 4. 调度器与测评口径要点

- 生产调度：`src/scheduler/new_sch1122.cpp`（默认），`classic_scheduler.cpp`（基线）。其余 8 个（`ref-py`/`ref-go`/`full-go`/`chaos-guard` 系列/`naive`）已迁入 `src/scheduler/` 并可用 `./main --scheduler <name>` 直接绘制：
  `pool_scheduler_base.hpp`（共用基类：`init_common`/`submit_op`/`done()`/`note_paint_ok`）、`naive_scheduler.hpp`、`ref_schedulers.hpp`、`full_go_scheduler.hpp`、`chaos_guard_scheduler.hpp`；
  `config.hpp` 的 `SchedulerKind` 扩为 10 项，`cli.cpp` 的 `parse_scheduler` 接受全部名称与别名，`engine.cpp` 用 `make_scheduler()` 分派。
  测试命令：`./fake-server --port 18630 --width 32 --height 32 &` 然后 `./main --fake --fake-port 18630 --scheduler chaos-guard-v4 --image target_10.png`（10 个调度器实测均可画满并自然退出；`full-go` 需多 token 才收敛）。
- `chaos-guard` 状态机：初始/恢复全铺满（最近未完成像素）→ 第一遍后全部 sonar+repair（suspect 优先、无 suspect 到声呐密铺中心巡逻）→ 用带 30s 新鲜窗口的声呐快照估算合法像素率（未观测/过期按不合法），`<K_ENTER=0.60` 回恢复、`>K_EXIT=0.65` 回守卫。环境变量 `CHAOS_K` / `CHAOS_EXIT` / `CHAOS_FRESH_S` 可调，`CHAOS_DEBUG=1` 打切换日志。
- `chaos-guard-p02`：在 v1 上加 `Belief(color,tick)`（`tick>=belTick` 单调接受 + OK 乐观写入）、`attempted`（仅 OK）、duty（2min 半衰、bad≥5s 且 good<0.5×bad 判丢、`c0` 等效秒）；阈值合法率=Belief 正确且 `belTick` 在 30s 新鲜窗口内（unknown/过期/错色算不合法）。`lost_count_` 目前只做状态/调试，未接入修复优先级。
- `chaos-guard-v3`：在 p02 上把全铺满/恢复选点改为动态软区域（每 `c0/5≈0.2s` 按 bound 槽位当前位置重算全图 Voronoi `owner`，无位置用行序均匀虚拟锚点；本区代价 `d`、跨区 `d+4+d/5`；每归属周期跨区上限 S 仅安全阀）+ 尾部匹配（剩余非 pending 候选 ≤2×槽位时按距离升序贪心匹配，每槽/像素至多一次）。`ready_limit()` 等价于 `ready_for` 并用单调距离过滤；`step_guard` 未改。
- 默认 attack 场景脏像素远低于 40%，合法率不会跌破 60%，因此 chaos-guard 当前实际是 ref-go 类似的单池守卫轨迹；高覆盖（如 `--corrupt-rate 90`）才会触发恢复分支。
- 评分/权重固化在 `tools/scheduler_report.py`（`COMMON_DIMS`、`SCENARIO_DIMS`、`SCENARIO_WEIGHT_OVERRIDES`、`LOG_FLOOR`/`Z_CLIP`/`LOGIT_K`）与 `tools/scheduler_leaderboard.py`（`WEIGHTS`、`DISPLAY_NAME`、`PALETTE`）。改权重要同步更新文档和榜单。

## 5. 已知限制 / 建议下一步

1. **chaos-guard 的阈值效果还没在真实压力场景证明**：默认三场景不触发 `<60%`；cr90 压力下 v1/p02 都能触发恢复但与不切换对照的净收益仍小（两模式共享全部槽位，区别只是是否重画未见/坏像素）。下一步应把 `lost_count_` 接入修复优先级/巡检配额，并做“阈值切换 vs 不切换”的正式 A/B。

2. **合法像素率的数据来源**：离线只能用声呐快照 + 新鲜窗口近似；线上若有公共画面/服务端统计，应替换 `refresh_snapshot()` 里的估算，避免陈旧声呐把被覆盖像素误判合法（或过短窗口把未重访像素算非法）。
3. **chaos-guard 更适合固定角色模型**：`NewSch1122` 在守卫阶段只有 20 repair + 4 sonar 工作、16 paint 易闲置；把 `<K` 时全部槽位切换为全铺满才会带来真实容量增益。已随 2026-12-22 的迁移接入生产 `Engine`/CLI（`--scheduler chaos-guard`）。
4. **full-go 首遍长尾**：两层目标 + 0.9→1 渐变交接导致 fill 65s（ref 51.7s），在维护导向权重下综合排第 2、attack 第 1；如要对齐实际 zzwdsj 目标，应改用带 logo/背景语义的目标图和分层指标（前景完成时间/VisualScore 曲线）。
5. **评分模型**：归一化 v2 以组内中位数为中心，候选集变化会改变绝对分；当前 3 seeds 的 CI 仍有重叠（尤其前 3 名）。若做正式对外榜单，建议增加 seeds 数并固定参评集合。
6. **未做的生产项**：线上长跑/408/4005 等关闭码的真实环境回归；`scheduler_eval` 尚未计算按槽均衡/分段延迟/时序脏像素等 E 指标；`full-go` 的 caption/选址/尺寸自适应属 Bot 层未迁移。
7. **环境**：旧笔记中的代理限制仍适用——本机国际 IPv4 到 Cloudflare 可能超时，优先用用户已运行的 `127.0.0.1:7890` 代理，**不要自行启动 Clash**；直连才用 `IKAPB_HOST_IP`，不要写死 `/etc/hosts`。

## 6. 快速定位

- 协议/网络：`src/protocol/wire.cpp`、`src/net/{transport,work_connection,public_client}.cpp`、`src/board/board.cpp`、`src/app/engine.cpp`、`websock.hpp`。
- 调度：`src/scheduler/new_sch1122.cpp`、`classic_scheduler.cpp`、`sonar_tiling.cpp`、`target_builder.cpp`、`result_handler.cpp`。
- 测评：`testfiles/scheduler_eval.cpp`（九策略 + fill/attack/burst/hotspot/wipe/collapse + `--preset hard` + CSV）、`tools/scheduler_report.py`、`tools/scheduler_leaderboard.py`（`--suite hard`）、`tools/run_hard_suite.py`、`docs/scheduler-eval/`（`v1/`、`v2/`、`v3/`、`hard/`、README.md）、`scheduler_leaderboard.html`、`scheduler_leaderboard_hard.html`、`docs/scheduler-benchmark.md` §6/§7。
- fake-server：`fake_server/fake_server.hpp`、`fake_server/main.cpp`、`fake_server/tui.*`、`testfiles/fake_server_test.cpp`。
- 测试入口：`testfiles/README.md`、`Makefile`；`AGENTS.md` 有完整不变量与协作约定。

## 7. 接手清单

1. `git status --short`、`git log --oneline -3`；确认工作区干净（除被忽略的本地数据/产物）。
2. `make -q || make -j4`，`make scheduler-eval`；跑 §0.5 的 14 个自测与 `make test-fake-server`。
3. 读 `AGENTS.md` §3/§4 的不变量与评分口径，再改 `src/scheduler/` 或 `scheduler_eval.cpp`。
4. 若重跑评测：用 `./scheduler-eval --scheduler all --seed <seed> --csv ...` 跑 3 seeds，写入**新版本目录** `docs/scheduler-eval/v4/`（不覆盖旧版本），再 `python3 tools/scheduler_leaderboard.py docs/scheduler-eval/v4/seed_*.csv --history-dir docs/scheduler-eval --html scheduler_leaderboard.html --width 32 --height 24`，同步 `docs/scheduler-benchmark.md` §6 / `docs/scheduler-eval/README.md` / `README.md`。
5. 改完至少跑受影响测试；有 `.protocol/` 时加离线回归；提交前确认不包含 token/凭据。
