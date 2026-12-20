# 交接摘要（2026-12-20，开新会话用）

> 本文件 + `AGENTS.md` + `docs/ONBOARDING.md` 是入口；不凭记忆猜代码。
> 本轮完成状态、评测口径与遗留项以此为准；最新提交哈希看 `git log -1`。

## 0. 一分钟状态

- 仓库：`HDS-Sgt/LGS-Paintboard-2027-C-client`，分支 `main`，remote `origin`（HTTPS）。2026-12-20 改动（P0-2/版本化榜单）**尚未提交**；历史提交 `2ff807b` 已推送（以 `git log -1` / `git status` 为准）。
- 工作区数据：`docs/scheduler-eval/` 改为**版本目录**——`v1/` 保留 2026-12-19 的 7 策略基线（不覆盖），`v2/` 为 2026-12-20 的 8 策略快照（新增 `chaos-guard-p02`）。`scheduler_leaderboard.html` 已入库；编译产物 `./main`、`./fake-server`、`./scheduler-eval`、测试二进制仍忽略。
- 调度器：生产默认 `NewSch1122`；`ClassicScheduler` 可 `--scheduler classic` 切回；测评侧 8 个策略 `classic / newsch1122 / ref-py / ref-go / full-go / chaos-guard / chaos-guard-p02 / naive`。
- 最新排行榜（v2，维护导向权重，3 seeds，`docs/scheduler-eval/v2/seed_*.csv`，8 候选）：
  1. `ref-py` 61.7 ± 2.2
  2. `ref-go` 60.8 ± 5.0
  3. `full-go` 60.8 ± 1.5（attack 71.3，全场最高）
  4. `chaos-guard` (v1) 59.9 ± 2.3
  5. `chaos-guard-p02` (v2) 59.6 ± 2.0
  6. `newsch1122` 15.6 ± 0.7
  7. `classic` 7.1 ± 0.3
  8. `naive` 1.8 ± 0.0
- 排行榜新增「版本记录」：`--history-dir docs/scheduler-eval` 会把每个版本目录算一栏（v1/v2）；P0-2 评估见 `docs/scheduler-eval/README.md` 与 `docs/scheduler-benchmark.md` §6。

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
python3 tools/scheduler_leaderboard.py docs/scheduler-eval/v2/seed_*.csv \
  --history-dir docs/scheduler-eval \
  --html scheduler_leaderboard.html --width 32 --height 24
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
12. **P0-2 状态模型 + 版本化榜单（2026-12-20）**：`chaos-guard-p02` 落 `Belief(color,tick)`（只接受 `tick>=belTick`）、OK 乐观写入、`attempted`、duty 衰减判丢（2min 半衰 / bad≥5s / ratio 0.5，按 `c0` 等效秒）；阈值合法率改为 Belief + 30s 新鲜度（纯 Belief 在 cr90 下因未见覆盖而合法率虚高、60% 阈值不触发，评估时发现并修正）。`docs/scheduler-eval/` 按 `v1/`、`v2/` 留档，`scheduler_leaderboard.py` 新增 `--history-dir` 输出每版本一栏「版本记录」；`tools/scheduler_report.py` 配色、`DISPLAY_NAME`、README/AGENTS/benchmark/SCHEDULER-EVAL README 同步。

## 3. 最新评测结果（v2，3 seeds，32×24，槽位 16/20/4，维护导向）

| 排名 | 调度器 | 综合 ±95%CI | fill | attack | burst |
|---|---|---:|---:|---:|---:|
| 1 | ref-py | 61.7 ± 2.2 | 67.1 | 64.5 | 52.4 |
| 2 | ref-go | 60.8 ± 5.0 | 64.2 | 63.7 | 51.9 |
| 3 | full-go | 60.8 ± 1.5 | 33.5 | 71.3 | 44.6 |
| 4 | chaos-guard（v1） | 59.9 ± 2.3 | 60.2 | 64.1 | 48.7 |
| 5 | chaos-guard-p02（v2） | 59.6 ± 2.0 | 60.1 | 64.7 | 46.2 |
| 6 | newsch1122 | 15.6 ± 0.7 | 66.9 | 13.3 | 1.2 |
| 7 | classic | 7.1 ± 0.3 | 47.0 | 3.2 | 1.2 |
| 8 | naive | 1.8 ± 0.0 | 15.1 | 0.1 | 1.0 |

P0-2 vs v1 原始指标（同批 3 seeds）：fill 53.9s 完全一致（hop 1.31）；attack p95 16.4→16.9s、均值 4.2→4.3s、repair_n 514→524、dirty_avg 42.4→41.8、dirty_end 52→45、noop 38.1→37.1%；burst p95 7.5→7.0s、恢复均值 8.9→10.1s、未恢复均 1。**结论：默认场景评分中性（CI 重叠），末端脏像素略好、p95/burst 均值略差；价值在状态语义正确，不在提分**。高覆盖 cr90（3 seeds）v1/p02：ok/s 33.4 vs 33.8、dirty_end 478 vs 472、p95 28.4 vs 30.7s，两者均正常触发恢复分支。

重要：**组内 median/MAD 归一化随候选集变化**，v1 归档（7 策略）与 v2（8 策略）绝对分不能直接比；跨版本请看原始指标。v1 归档分数为 ref-py 63.6 / full-go 61.8 / ref-go 61.7 / chaos-guard 58.6 / newsch1122 15.1 / classic 7.0 / naive 1.8。

## 4. 调度器与测评口径要点

- 生产调度：`src/scheduler/new_sch1122.cpp`（默认），`classic_scheduler.cpp`（基线）。
- 测评对照和新增策略只在 `testfiles/scheduler_eval.cpp`，不接入生产 `Engine`/CLI。
- `chaos-guard` 状态机：初始/恢复全铺满（最近未完成像素）→ 第一遍后全部 sonar+repair（suspect 优先、无 suspect 到声呐密铺中心巡逻）→ 用带 30s 新鲜窗口的声呐快照估算合法像素率（未观测/过期按不合法），`<K_ENTER=0.60` 回恢复、`>K_EXIT=0.65` 回守卫。环境变量 `CHAOS_K` / `CHAOS_EXIT` / `CHAOS_FRESH_S` 可调，`CHAOS_DEBUG=1` 打切换日志。
- `chaos-guard-p02`：在 v1 上加 `Belief(color,tick)`（`tick>=belTick` 单调接受 + OK 乐观写入）、`attempted`（仅 OK）、duty（2min 半衰、bad≥5s 且 good<0.5×bad 判丢、`c0` 等效秒）；阈值合法率=Belief 正确且 `belTick` 在 30s 新鲜窗口内（unknown/过期/错色算不合法）。`lost_count_` 目前只做状态/调试，未接入修复优先级。
- 默认 attack 场景脏像素远低于 40%，合法率不会跌破 60%，因此 chaos-guard 当前实际是 ref-go 类似的单池守卫轨迹；高覆盖（如 `--corrupt-rate 90`）才会触发恢复分支。
- 评分/权重固化在 `tools/scheduler_report.py`（`COMMON_DIMS`、`SCENARIO_DIMS`、`SCENARIO_WEIGHT_OVERRIDES`、`LOG_FLOOR`/`Z_CLIP`/`LOGIT_K`）与 `tools/scheduler_leaderboard.py`（`WEIGHTS`、`DISPLAY_NAME`、`PALETTE`）。改权重要同步更新文档和榜单。

## 5. 已知限制 / 建议下一步

1. **chaos-guard 的阈值效果还没在真实压力场景证明**：默认三场景不触发 `<60%`；cr90 压力下 v1/p02 都能触发恢复但与不切换对照的净收益仍小（两模式共享全部槽位，区别只是是否重画未见/坏像素）。下一步应把 `lost_count_` 接入修复优先级/巡检配额，并做“阈值切换 vs 不切换”的正式 A/B。

2. **合法像素率的数据来源**：离线只能用声呐快照 + 新鲜窗口近似；线上若有公共画面/服务端统计，应替换 `refresh_snapshot()` 里的估算，避免陈旧声呐把被覆盖像素误判合法（或过短窗口把未重访像素算非法）。
3. **chaos-guard 更适合固定角色模型**：`NewSch1122` 在守卫阶段只有 20 repair + 4 sonar 工作、16 paint 易闲置；把 `<K` 时全部槽位切换为全铺满才会带来真实容量增益。当前只固化在测评侧，未改生产 `Engine`/CLI。
4. **full-go 首遍长尾**：两层目标 + 0.9→1 渐变交接导致 fill 65s（ref 51.7s），在维护导向权重下综合排第 2、attack 第 1；如要对齐实际 zzwdsj 目标，应改用带 logo/背景语义的目标图和分层指标（前景完成时间/VisualScore 曲线）。
5. **评分模型**：归一化 v2 以组内中位数为中心，候选集变化会改变绝对分；当前 3 seeds 的 CI 仍有重叠（尤其前 3 名）。若做正式对外榜单，建议增加 seeds 数并固定参评集合。
6. **未做的生产项**：线上长跑/408/4005 等关闭码的真实环境回归；`scheduler_eval` 尚未计算按槽均衡/分段延迟/时序脏像素等 E 指标；`full-go` 的 caption/选址/尺寸自适应属 Bot 层未迁移。
7. **环境**：旧笔记中的代理限制仍适用——本机国际 IPv4 到 Cloudflare 可能超时，优先用用户已运行的 `127.0.0.1:7890` 代理，**不要自行启动 Clash**；直连才用 `IKAPB_HOST_IP`，不要写死 `/etc/hosts`。

## 6. 快速定位

- 协议/网络：`src/protocol/wire.cpp`、`src/net/{transport,work_connection,public_client}.cpp`、`src/board/board.cpp`、`src/app/engine.cpp`、`websock.hpp`。
- 调度：`src/scheduler/new_sch1122.cpp`、`classic_scheduler.cpp`、`sonar_tiling.cpp`、`target_builder.cpp`、`result_handler.cpp`。
- 测评：`testfiles/scheduler_eval.cpp`（八策略 + 场景 + CSV）、`tools/scheduler_report.py`、`tools/scheduler_leaderboard.py`、`docs/scheduler-eval/`（`v1/`、`v2/`、README.md）、`scheduler_leaderboard.html`、`docs/scheduler-benchmark.md` §6。
- fake-server：`fake_server/fake_server.hpp`、`fake_server/main.cpp`、`fake_server/tui.*`、`testfiles/fake_server_test.cpp`。
- 测试入口：`testfiles/README.md`、`Makefile`；`AGENTS.md` 有完整不变量与协作约定。

## 7. 接手清单

1. `git status --short`、`git log --oneline -3`；确认工作区干净（除被忽略的本地数据/产物）。
2. `make -q || make -j4`，`make scheduler-eval`；跑 §0.5 的 14 个自测与 `make test-fake-server`。
3. 读 `AGENTS.md` §3/§4 的不变量与评分口径，再改 `src/scheduler/` 或 `scheduler_eval.cpp`。
4. 若重跑评测：用 `./scheduler-eval --scheduler all --seed <seed> --csv ...` 跑 3 seeds，写入**新版本目录** `docs/scheduler-eval/v3/`（不覆盖旧版本），再 `python3 tools/scheduler_leaderboard.py docs/scheduler-eval/v3/seed_*.csv --history-dir docs/scheduler-eval --html scheduler_leaderboard.html --width 32 --height 24`，同步 `docs/scheduler-benchmark.md` §6 / `docs/scheduler-eval/README.md` / `README.md`。
5. 改完至少跑受影响测试；有 `.protocol/` 时加离线回归；提交前确认不包含 token/凭据。
