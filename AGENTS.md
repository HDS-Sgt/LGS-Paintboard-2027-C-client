# AGENTS.md — LGS Paintboard 2027 C++ 客户端

本文件是 agent / 新协作者的入口：**先读这里，再按需读专题文档**。
- 第一次接手：`docs/ONBOARDING.md`（10 分钟路径、旧名映射、改哪里跑什么）
- 快速跑通：`QUICKSTART.md`
- 跨会话状态 / 最近改动 / 待办：`HANDOFF.md`
- 协议逐字节：`ikapb_protocol.md`；实现手册：`ikapb_impl_guide.md`；TLS/WS：`websock_guide.md`

只记录长期有效的约定与结构；流水账写 `HANDOFF.md` 或每日工作日志，不要堆到这里。

## 0. 权威来源与边界

- 本项目只对接 **2027 协议**。协议权威是 `repo/ikapb/docs/protocol.md`（2027 分支；`repo/` 为本地参考克隆，不入库）。
- `repo/ikapb` 的 `origin/2026` 分支是旧版后端，线与 2027 不兼容，**禁止当 2027 参考**。
- 数值优先级：**实机 `RULES` / `GET /api/meta` > 官方文档 > 本地笔记**。默认值不要硬编码。
- 本地副本 `.protocol/`（抓包/回归基准）与 `repo/` 都不入库；`.deps/stb` 与 `.deps/zstd-dev` 头文件供离线编译。
- **凭据**：`tokens.json`、`tokens*.json`、`*_token_bk.json`、`.env*` 已被 `.gitignore` 忽略，**绝不要提交**。测试 token 只放本地，或用 `--token` / `IKAPB_TOKEN`。

## 1. 项目结构

C++20 分层客户端：

```
include/paintboard/  公共接口（types/config/board/paint_queue/painter/scheduler/engine）
src/
  base/              时钟、日志
  protocol/wire.cpp  RULES/TICK/BATCH 编解码 + 单帧 zstd
  board/board.cpp    Board：SNAPSHOT/PUBLIC/声呐应用、RGB 导出
  paint/             PaintQueue、TokenPainter
  net/               transport(TLS/WS 帧)、work_connection、public_client
  scheduler/         ClassicScheduler、NewSch1122、sonar_tiling、target_builder、result_handler、round_robin
  app/               cli / engine / main
fake_server/         独立假服务端（TLS/WS/zstd、严格 BATCH、画布/冷却/声呐、公共流）
  fake_server.hpp    共用服务端实现；main.cpp 入口；tui.* 终端界面
  /frame-port       127.0.0.1 只读画布网页：/、/frame.ws(WebSocket 实时 RGBA)、/frame.raw、/frame.bmp
testfiles/           测试、探针、scheduler_eval.cpp；清单见 testfiles/README.md
tools/               scheduler_report.py（评分/HTML 报告）、scheduler_leaderboard.py（AA 风格排行榜）
docs/                ONBOARDING.md、scheduler-benchmark.md、scheduler-eval/（固化 3 seeds CSV）
scheduler_leaderboard.html   已固化的排行榜快照（入库）
legacy/main_legacy.cpp       旧单文件实现，仅历史对照，不参与构建
```

核心数据流：`WorkConnection` 维护绑定槽位与发送顺序，把 `TICK` 结果/画笔/声呐交给 `Board` 与调度器；`IScheduler::step(now)` 决定下一次落笔并 `submit` 给 `TokenPainter`；`Engine` 管理连接生命周期与重连；`PublicClient` 跑 `public=1` 公共流。

## 2. 构建与验证

```bash
make -j4                    # ./main
make test                   # 只构建测试，不自动运行
make fake-server            # ./fake-server（自签证书在仓库根目录，已忽略）
make test-fake-server       # fake-server 状态机 + 公共流 + NewSch1122 端到端
make scheduler-eval         # ./scheduler-eval（测评程序）
make eval-scheduler         # 直接跑默认组合

# 14 个核心自测（均应 rc=0）
for t in protocol_test tick_selftest board_test queue_test fake_transport_test \
         classic_target_test classic_scheduler_test new_sch1122_test \
         new_sch1122_paint_test new_sch1122_sonar_test new_sch1122_repair_test \
         sonar_tiling_test cli_test alternate_scheduler_test; do
  ./testfiles/$t || echo "FAIL $t"
done
```

可选离线回归（`.protocol/` 本地快照存在时，改协议/板/调度后必跑）：

```bash
./testfiles/replay_main .protocol/t_snap.zst .protocol/t_delta.zst /tmp/replay.ppm
cmp /tmp/replay.ppm .protocol/ref_t.ppm && echo REPLAY_MATCH
./testfiles/pub_apply .protocol/snap_full.zst .protocol/catchup.zst /tmp/board.ppm
cmp /tmp/board.ppm .protocol/public_board.ppm && echo PUB_APPLY_MATCH
```

- `zstd.h` 来自 `.deps/zstd-dev/usr/include`，运行时链接系统 `/lib/x86_64-linux-gnu/libzstd.so.1`。
- `stb_image.h` 在 `.deps/stb/`，由 `target_builder.cpp` 相对包含。
- `testfiles/` 下的二进制被 `.gitignore` 忽略；只提交源文件与说明。

## 3. 必须保持的不变量 / 踩坑速查

### 协议与连接

- **线格式**：每条消息恰好一个完整 zstd frame；载荷 `[0]=type, [1]=version(1)` 后按列排布；小端；u8/u16 列按 4 字节对齐；长度必须与头部计数一致。
- **颜色**：u32 小端字节序为 `R,G,B,A`（`R | G<<8 | B<<16 | 0xFF000000`），alpha 必须 255，否则整条 BATCH 格式错误。
- **上行只有 BATCH**（`0x01`）：先全部 bind 再全部 paint；**没有请求 id**，第 k 条记录对应第 k 个结果。`WorkConnection::pend_` 结果不足时保留到下个 TICK，不要清空。
- **实时观测**：每条 OK 绘画结果附带的声呐（菱形顺序，`A=2R²+2R+1`）才是实时视野；绑定成功没有声呐。**公共画面是延迟的**（`public_delay_ms` 实机 60000），不能用 `/api/board` 验证刚画的像素。
- **时间域**：TICK 的 `brush.t` / cooling 值与调度器 `now` 都是服务器时间；`step` 必须用 `WorkConnection::now()`，不能混用 `mono_us()`。
- **发送失败不丢 op**：`flush` 先 `outbox_snapshot()`，`send` 成功后才 `take_outbox()`；失败时 op 留在 painter，重连重发。
- **绑定与 token 生命周期**：`WorkConnection` 等 `binds_settled()` 后启动生产者；失败/坏 token 不阻塞其他槽位。`BAD_PAINT_TOKEN`（结果码 3）现在让 `TokenPainter` **永久 `retired`**，不再每 50ms 重绑；outbox 由连接层以 `BadToken` 交回调度器回收。SlotInvalid（结果码 2）重新 `want_bind`。
- **token 去重**：同一 uid 绑两个槽位会触发 `lost→重绑` 风暴；加载 `tokens.json` 时按 16 字节去重。
- **关闭码**：`4000` malformed / `4002` too_large / `4003` backlog / `4004` heartbeat / `4005` ip_banned。`websock.hpp` 解析 Close 帧到 `close_code`；`TcpTransport::recv` 抛 `WebSocketClosed(code)`。`Engine`：`4005` 停止（退出码 2）；`4000/4002` 长退避（30s 起，封顶 300s）；其余指数退避。
- **PUBLIC**：`from == since` 才可应用，否则重连；`PUBLIC` 断链用旧 `since` 续传。`RULES` 可重发热调（宽高变时重建 Board）。
- **不要用 `recvbin()` 收工作连接**：会卡在 Ping 上；`TcpTransport` 使用 `try_recvbin` 切完整帧。

### 调度核心

- `Plan::claim` 对 `done_` 像素返回 false；**repair 必须用 `Plan::claim_repair`**（只查 `enq_`）。
- NewSch1122：paint 矩形分块+块内蛇形+affinity；sonar 菱形密铺 `sonar_tiling.cpp`（中心必须 known，漏覆盖补射）；repair 末尾 16 自由槽扫全局 damaged/stale，其余绑定声纳中心只修 damaged/stale（不再无条件重画中心）。
- 冷却 `COOLING`（结果码 1）必须重试同一像素并保留占位；不能丢弃后换更远像素，否则连接会在“发送→冷却→丢弃”上空转。
- 队列计数只在真正消费/过滤丢弃时减少；重排 `requeue` 不动计数，重连用 `recount`。
- 外部竞争者写入只能改服务端画布，**不能作为 `TICK` 返回给客户端**（TICK 结果必须与客户端 BATCH 一一对应）；覆盖只能通过后续声呐或延迟公共画面被观察。

### fake-server

- 理想网络：零延迟、有序、无限流、无竞争者；公共流事件驱动即时推送（`public_wake_` 管道）；`/frame.ws` 帧格式 = 16B 头 `w u32/h u32/version u64` 小端 + RGBA。
- `ssl_write_all` 必须所有路径 `return true`（曾缺 return 导致 UB）；工作连接关断注入关闭码后要等服务端 Close 握手或超时。
- 修改 fake-server 后跑 `make test-fake-server`（含 4000/4005 关闭码、`/frame.raw` 304、`/frame.ws` 测试）。

## 4. 调度器测评与排行榜（scheduler-eval）

`scheduler_eval.cpp` 用**真实客户端栈**（`WorkConnection` + `Board` + `TokenPainter` + 调度器），只把传输层换成进程内 `SimServer`（同协议 RULES/TICK/BATCH、按 uid 冷却、声呐菱形、随机覆盖注入）。它不联网、不需要 fake-server 进程，可重复扫描。

```bash
./scheduler-eval                                        # 9 个调度器 × fill/attack/burst
./scheduler-eval --scheduler chaos-guard --scenarios attack --corrupt-rate 40
./scheduler-eval --scheduler chaos-guard-p02 --scenarios attack --corrupt-rate 90
./scheduler-eval --scheduler chaos-guard-v3 --scenarios attack --corrupt-rate 90
./scheduler-eval --preset hard --scheduler ref-go                 # 硬配置 5 场景（fill/attack/hotspot/collapse/burst）
python3 tools/run_hard_suite.py --jobs 4                          # 硬配置 3 seeds × 9 策略 + 硬排行榜
./scheduler-eval --scheduler full-go --seed 20261217 --csv /tmp/full.csv
./scheduler-eval --help
```

调度器列表（`--scheduler all` 全部包含）：
- 全部调度器实现都在 `src/scheduler/`（`testfiles/scheduler_eval.cpp` 复用，不再各存一份），生产端 `./main --scheduler <name>` 与 `scheduler-eval --scheduler <name>` 可选同一批名字：
  `classic`、`newsch1122`、`ref-py`、`ref-go`、`full-go`、`chaos-guard`、`chaos-guard-p02`、`chaos-guard-v3`、`chaos-guard-v4`（默认）、`naive`
`ref-py`（concertb 主干）、`ref-go`（zzwdsj 主干）、`full-go`（zzwdsj 完整 Engine 层）、`naive`（正确冷却的行序轮询基线）
- 本仓库新增阈值恢复：`chaos-guard`（v1，别名 `chaosGuard` / `chaosguard`）——单池不预分区，初始/恢复所有槽位重画最近未完成/不合法像素，第一遍后全转 sonar+repair（suspect 优先 + 密铺中心巡逻）；30s 新鲜声呐快照估算合法像素率，`<K_ENTER`（默认 0.60）进恢复、`>K_EXIT`（默认 0.65）回守卫；环境变量 `CHAOS_K` / `CHAOS_EXIT` / `CHAOS_FRESH_S` 可调，`CHAOS_DEBUG=1` 打印切换。
- 本仓库 P0-2 状态模型：`chaos-guard-p02`（v2，别名 `chaosGuard-p02` / `chaos-guard-v2`）——Belief(`color,tick`) 只接受 `tick>=belTick` + OK 乐观写入 + `attempted`（仅 OK）+ duty 判丢（2min 半衰、`bad>=5s` 且 `good<0.5*bad`，按 `c0` 等效秒缩放）；阈值合法率必须 **Belief 正确且 `belTick` 新鲜**（纯 Belief 不判过期会在 cr90 下漏触发恢复）。默认三场景综合分与 v1 持平（中性），详细评估见 `docs/scheduler-eval/README.md`。
- 本仓库 v3：`chaos-guard-v3`（别名 `chaosGuard-v3` / `chaosguard-v3` / `chaosGuardV3` / `chaos-guard-soft`）——在 p02 上把全铺满/恢复选点改为动态软区域（每 `c0/5≈0.2s` 按当前位置重算全图 Voronoi 归属；本区代价 `d`、跨区 `d+4+d/5`；跨区上限 S/周期仅安全阀）+ 尾部匹配（剩余非 pending 候选 ≤`CHAOS_TAIL_K`(默认2)×槽位时距离升序全局贪心匹配）；`step_guard` 未改。默认场景与 v2 基本等价（fill 53.92s vs 53.94s；cr90 3 seeds 同档 33.74 vs 33.75 ok/s），为 P1-1/P1-3 修复优先级提供区域骨架。
- 本仓库 v4：`chaos-guard-v4`（别名 `chaosGuard-v4` / `chaosguard-v4` / `chaosGuardV4` / `chaos-guard-guardsoft`）——在 v3 上把**守卫模式的 suspect 修复选点也接入软区域代价**（复用 `soft_select_and_submit`，`use_tail=false`，跨区参数 `CHAOS_GUARD_SOFT_BASE/PCT` 默认沿用 4/20）；`fill`/`recover` 路径与 v3 逐位一致（有 suspect 时仍不跑远巡）。`CHAOS_GUARD_SOFT=1/0` 可在任意 chaos 变体上强制开/关该行为。硬配置 7 seeds 验证：attack repair_mean −10.3%、p95 −15.4%（7/7 seeds 全胜）、dirty_avg −9%，collapse/fill 不变，详见 `docs/scheduler-eval/hard-v4/README.md`。

- **生产接入（2026-12-22）**：`PoolSchedulerBase`（`pool_scheduler_base.hpp`）统一处理 `done()`（常驻/paint-loop 不退出；带 repair 或 sonar 槽保持值守；纯 paint 组按 `all_done()` 收尾）与 `note_paint_ok()`（把 OK 计入 `status.painted`，供 `--limit` 与统计使用）。子类 `all_done()`：naive/ref-*/chaos 用基类按 `done_` 判定；full-go 覆盖为按 Belief 判定。`./main --scheduler <name>` 走 `engine.cpp` 的 `make_scheduler()` + `cli.cpp` 的 `parse_scheduler()`；`./main --fake --fake-port N --scheduler chaos-guard-v4 --image target_10.png` 已验证可完整绘制并自然退出（10 个调度器全部跑通，painted=known=150）。注意：`full-go` 单 token 下会反复重绘不收敛（低槽位分支），实测 8 个 paint token 即可收敛（painted=184 → 自然退出）；它仍是参考实现，不是稳定性基线。

场景：`fill`（首遍）、`attack`（60s 持续覆盖，默认 10 px/等效 s）、`burst`（每 20s 一次性覆盖 30px）、`hotspot`（每 `--burst-period-ms` 随机覆盖 `--hotspot-side` 方块）、`wipe`（每周期覆盖 `--wipe-frac × known`）、`collapse`（重创恢复：开局一次性静默覆盖 `--collapse-frac` 比例 known 像素后测恢复时长，槽位 `--collapse-slots P/R/S` 默认 8/8/4、窗口 `--collapse-ms` 默认 120000，复用 `burst_*` 字段；`all` 含 6 个场景）。默认 32×24 合成目标、槽位 16/20/4、`scale=0.05`。

硬配置 `--preset hard`：48×36、常规槽位 24/32/8、corrupt 25、attack 60s、事件窗口 70s/周期 15s、burst 30px、hotspot 10×10、collapse 45% + 槽位 8/8/4 + 120s 窗口（`--collapse-ms`）、scenarios=`fill,attack,hotspot,collapse,burst`。硬榜单权重（`scheduler_leaderboard.py --suite hard`）= fill 10% + attack 35% + hotspot 20% + collapse 20% + burst 15%；collapse 触发 chaos-guard 的 60% 阈值 RECOVER（8/8/4 进入时 legal≈35%）。7 seeds 重测（20261217–20261223，2026-12-22）结果见 `scheduler_leaderboard_hard.html` 与 `docs/scheduler-eval/hard/README.md`（ref-go 67.3±1.3 > ref-py 66.9±1.8 > chaos-guard 65.6±1.3 > p02 65.4±1.2 > v3 65.1±1.7 > full-go 54.1±1.6 > newsch1122 9.9 > classic 5.6 > naive 0.3；collapse 场景 v1/p02 74.3、v3 74.1 / ref-py 68.8 / ref-go 65.5 / full-go 46.1；top5 平均 CI 1.44、top5 内部非重叠 0/10，bootstrap #1 ref-go 62% / ref-py 28%，top3 ref-go 99% / ref-py 91% / v1 53%）。`hotspot/wipe/collapse` 评分维度在 `scheduler_report.py`（`KEY_FIELDS` 与 `SCENARIO_DIMS` 按 burst 同构/扩展）。聚合 `burst_*` 只统计 `burst_n>0`、`repair_*` 只统计 `repair_n>0` 的 run，避免失败 0 值拉低均值。

### 评分口径（工具已固化，改权重需同步文档与排行榜）

- 分组：`(scenario, paint_slots, repair_slots, sonar_slots, scale)`，组内归一化。
- **归一化 v2（反对数稳健 Z）**：cost/gain 指标取方向化对数（cost `y=-ln x`，gain `y=ln x`），中心 `median(y)`，尺度 `max(1.4826·MAD, IQR/1.349, 0.15)`，`z` 截断 ±2.5，`score=sigmoid(z)`；百分比/比例/次数保留绝对映射；同值记 1，缺失记 0；修复延迟乘覆盖因子。
- 维度权重在 `tools/scheduler_report.py`：通用吞吐 1.0 / 冷却 0.6 / 空转 0.6 / 局部性 0.6；`fill` 铺满 1.2 + p90 0.5；`attack` 使用 `SCENARIO_WEIGHT_OVERRIDES`：恢复率 3.0、修复均值 1.5、p95 1.5、修复产出 0.4、覆盖 0.3，通用降为吞吐 0.4 / 冷却 0.1 / 空转 0.3 / 局部性 0.2；`burst` 恢复率 1.4 / 均值 0.8 / 最大 0.6 / 未恢复 1.0。
- 综合指数（`tools/scheduler_leaderboard.py`）：默认 **维护导向** fill 10% + attack 65% + burst 25%；`--suite hard` 为 fill 10% + attack 35% + hotspot 20% + collapse 20% + burst 15%；每 seed 独立评分后取均值，95% CI。
- 组内 median/MAD 随候选集合变化：新增/删除调度器会改变所有人的绝对分（原始指标不变）。跨版本/跨权重比较看原始指标。
- 新增/改进调度器时：`scheduler_eval.cpp` 注册名字（含 `all` 列表与 usage），`scheduler_report.py` 的 `PALETTE` 和 `scheduler_leaderboard.py` 的 `DISPLAY_NAME`、方法说明同步；重跑 3 seeds，**开新版本目录** `docs/scheduler-eval/<version>/`（不覆盖旧版），更新 `scheduler_leaderboard.html`、`docs/scheduler-benchmark.md` §6、`docs/scheduler-eval/README.md`、`README.md`。

固化数据与复现：

```bash
python3 tools/scheduler_report.py docs/scheduler-eval/v3/seed_*.csv --html /tmp/report.html
python3 tools/scheduler_leaderboard.py docs/scheduler-eval/v3/seed_*.csv \
  --history-dir docs/scheduler-eval \
  --html scheduler_leaderboard.html --width 32 --height 24
```

注意：`scheduler_leaderboard.html`、`scheduler_leaderboard_hard.html`、`scheduler_leaderboard_hard_v4.html` 与 `docs/scheduler-eval/<version>/*.csv`、`docs/scheduler-eval/hard/*.csv`、`docs/scheduler-eval/hard-v4/*.csv` 已入库；`./scheduler-eval` 二进制被忽略。版本目录：`v1`（2026-12-19 7 策略基线）、`v2`（2026-12-20 8 策略，含 chaos-guard-p02）、`v3`（2026-12-20 9 策略，含 chaos-guard-v3）；`hard/`（v3 口径 9 策略）与 `hard-v4/`（v4 口径 10 策略，含 chaos-guard-v4）是独立硬配置套件（5 场景，不参与版本记录，`discover_versions` 跳过 `hard` 与 `hard-*`）。新增/改进调度器的正式数据仍按新版本目录留档，不要把硬配置数据混入 `--history-dir`。当前默认 attack 脏像素远低于 40%，60% 阈值在默认三场景中不触发；验证阈值分支用高 `--corrupt-rate`（如 90）。

回归提示（2026-12-20 修复）：`chaos-guard-p02/v3` 的 `refresh_belief` 必须把“过期但 Belief 正确”的像素也放进 `bad_`，否则在 fill > 30s 新鲜窗口的大画布（如 64×48/82 槽）进入 RECOVER 后无任务空转。快速回归：
`./scheduler-eval --scheduler chaos-guard-p02 --width 64 --height 48 --paint-slots 32 --repair-slots 40 --sonar-slots 10 --corrupt-rate 35 --attack-ms 30000 --scenarios attack --seed 20261217`（应看到 dirty_avg 明显低于 800、有修复样本，不再停在 RECOVER 空转）。

## 5. 协作约定

1. 用户会手改 `src/`、`include/` 等文件：**编辑前重新读文件**，不要依赖旧快照。
2. 不提交真实 token / 凭据 / `.workbuddy/` / `.protocol/` / `repo/` / 编译产物。
3. 声称完成前必须重新构建并跑相关测试（至少 `make`/`make scheduler-eval` + 受影响测试；有 `.protocol` 时加离线回归）。
4. 改代码/文档并验证后按用户要求提交本地 git；**push 仅在用户明确要求时执行**。commit message 说明改动范围。
5. 新增/删除 `testfiles/` 程序：同步 `testfiles/README.md` 与本文件地图。
6. 协议/行为差异区分“文档写的”与“实测的”，实测要带命令/样本。
7. `docs/scheduler-benchmark.md` §6 与 `README.md` 中的分数/权重/榜单必须与 `scheduler_leaderboard.html` 同批一致。
