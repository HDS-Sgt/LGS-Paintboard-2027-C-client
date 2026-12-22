# 调度器横向对比与评估指标扩展

- 日期：2026-12-17
- 对比对象（本地实现 + 4 个参考仓库）
  - 本仓库 `paintboard`（C++20，`src/scheduler/new_sch1122.cpp`、`classic_scheduler.cpp`、`sonar_tiling.cpp`、`tools/scheduler_report.py`、`testfiles/scheduler_eval.cpp`）
  - `zhwapp/ZH-LSPaintboard`（Python，2.2 KB 单文件）
  - `Kaumkly/LGS-2027-MzNo1`（TypeScript / pnpm monorepo）
  - `zzwdsj/LGS-Paintboard-2027-GPT-plan`（Go，2027 协议，含 WebUI/Admin）
  - `concertb/lgs-paintboard-2027-py`（Python 3.14 asyncio + numpy，2027 协议）
- 依据：各仓库当前默认分支的 README、设计文档与调度/连接源码（`sched.go`、`client.go`、`runner.py`、`tiling.py`、`conn.py`、`ws-actor.ts`、`write-pool.ts`、`Todo.md` 等），以及本仓库已核对的源码。

---

## 0. 结论速览

1. **真正可对标的 2027 调度实现只有两个**：`zzwdsj`（Go，最完整、最偏"视觉 + 动态资源"）和 `concertb`（Python，最简但闭环清晰、带实测数据）。`zhwapp` 是 2024 年旧 HTTP API 的逐像素脚本；`Kaumkly` 虽名为 2027，实际实现的是 2026 旧线格式（`0xfe` 单笔包 / `0xff` 回执），且调度主链路（Phase 2–6）尚未实现。
2. **本仓库的强项在"协议执行层严谨 + 可重复离线评估 + 模块化"**：close code 分级（4005 停止、4000/4002 长退避）、`BAD_PAINT_TOKEN` 永久退休并回收 outbox、单帧 zstd 编解码、fake-server（理想网络）+ scheduler-eval（真实栈 + 进程内服务端）+ 评分报告，这些是其他仓库没有或做得更浅的。
3. **核心差距在调度层"动态性"与"状态模型"**：
   - 我们是**固定三组角色 + 静态配比 + 写死的 16 个自由 repair 槽**，paint 完成后不回流，无协防/借用/角色交接；`zzwdsj` 有视觉分驱动的前后景交接、协防图、低槽位子池、位置搬迁与尺寸自适应；`concertb` 是单池按 `suspects` 动态插队。
   - 我们的像素状态只有 `Plan.done` + 声呐颜色，没有带 tick 的 belief / attempted / duty / 热力图；修复靠声呐采样和 60 s 过期，检测延迟与修复延迟没有分段保证。
   - 协议侧 RULES 限值未落地（BATCH 不切分、无限速令牌桶），多槽位或服务端调低上限时会直接撞 `4002/4000`。
4. **最该先补的不是更花哨的路径，而是"可观测性 + 闭环状态 + 发送合规"**：把下面指标目录里的 P0 项先做成运行时 Stats + scheduler-eval 字段，才能量化判断每一次调度改动到底是变好还是变差。

---

## 1. 项目概览

### 1.1 一览表

| 项目 | 语言 / 形态 | 协议与年份 | 调度核心完成度 | 调度风格一句话 | 对本仓库的参考价值 |
|---|---|---|---|---|---|
| 本仓库 `paintboard` | C++20 分层库 + CLI + fake-server + scheduler-eval | 2027（BATCH/槽位/TICK/sonar） | 完整可跑；两套调度器（Classic 基线、NewSch1122） | 固定角色三组：矩形块蛇形 paint + 菱形密铺声呐 + 双轨 repair（16 自由槽 + 绑定中心区） | — |
| `ZH-LSPaintboard` | Python 单文件 2.2 KB | **2024 旧 HTTP API**（`POST /api/paintboard/paint`） | 无调度（顺序逐像素 + `sleep(30)`） | 线性扫描，逐笔 HTTP，无并发无重试 | 基本没有；仅作"最朴素基线"说明 |
| `LGS-2027-MzNo1` | TypeScript + pnpm（server + Vue web） | 名 2027，**实为 2026 旧线格式**（`0xfe`/`0xff`/`0xfa`/`0xfc`，256 包/s） | **调度未实现**（Todo Phase 2–6 均未勾选）；Phase 0–1 连接层已完成 | 设计意图：优先级堆（棋盘+随机 + Canny 边缘 + 热衰减惩罚）、token 冷却租赁、1 读 + N 写连接池 | 连接层工程（令牌桶、回执 tracker、写连接池、加密 token 存储）与优先级公式思路 |
| `LGS-Paintboard-2027-GPT-plan` | Go 单二进制 + WebUI/Admin | 2027 | 完整；代码与测试量最大（`sched.go` 55 KB、`sched_test.go` 36 KB） | Hilbert 连续分片 + 六线工作区 + 区域视觉权重 + 视觉分驱动前后景交接 + 修复拍卖 + 侦察/协防 + 选址搬迁 + 尺寸自适应 | **最主要的策略与状态模型参考**；监控/指标字段也可直接借鉴 |
| `lgs-paintboard-2027-py` | Python 3.14 asyncio + numpy | 2027 | 完整、轻量（~1.2k 行）；README 附实测数据 | 单池无固定角色：蛇形首遍 → 菱形密铺巡检 → `suspects` 最近邻插队；乐观冷却；双连接 | 动态任务分配、乐观调度、guard/paint 双态与实测口径 |

### 1.2 各项目要点（有源码/文档依据）

**本仓库**：`NewSch1122` 把目标 bbox 划成近似方形矩形块、每块按行蛇形给一个 paint 槽（相邻笔曼哈顿距离 1）；`sonar_tiling` 以 `(R+1,R)/(-R,R+1)` 格基生成菱形密铺中心、边缘补射并已知区补中心、行蛇形排序并分给声呐槽；repair 分两拨——末尾 16 个自由槽做全局 `damaged/stale` 扫描（每轮 `round_cap=256`、`repair_ms=500`），其余绑定槽按各自中心菱形区的声呐读数只修损坏/过期点。`TokenPainter::ready_for` 用 `not_before + 预测位置` 估算冷却，COOLING 回退重排；`WorkConnection::flush` 把全部 outbox 压成一条 BATCH。

**zzwdsj（Go）**：目标按 Hilbert 曲线排序后切连续段给 token；前景/背景分层，前景再按六条笔画聚成工作区（每 token 一区），瓦片权重 `w = n + 2×边缘像素`，瓦片错误 ≥3 且 ≥20% 才算 damaged；`VisualScore = 完成比例 − 受损权重占比` 驱动前景→背景的 token 交接（保留 ≥10% 修前景），被覆盖会拉回 token；侦察槽（`chooseScout`）、低槽位子池（`lowTokenPool`）、邻近协防（`workAdj`，深度 ≤3、每区 ≤2）；修复按权重降序 + `base + distance` 拍卖；`place.go` 用 20×20 重涂热力图（5 min 半衰）+ 候选静度做选址/搬迁；`sizing.go` 用闭式二次方程把面积随 token 数饱和；运行期 `Policy` 可经 Admin 热调。

**concertb（Python）**：一条工作连接 + 一条常驻观察连接（`public=1`）；首遍蛇形、每 token 连续切片、到端点反向（省回程）；首遍完成后切"菱形密铺巡检"（沿格基蛇形、相邻中心距 5、边缘补射、往返蛇形），120×120 实测 36.5 s/轮；`suspects` 集合由声呐与公共流更新，冷却好的 token 先修 96 格内最近 suspect，否则继续扫带，`>512` 退回纯绘制，`>max(512,total/4)` 且切巡检 90 s 后回全量重绘；乐观冷却（发送即推进 `brush=(idx, now)` 与 `due`，COOLING 按服务器值回滚）；每 5 s 打印 `phase/done/px/min/bound/cooling/err/suspect/fix/V/cpu/ETA`。

**Kaumkly（TS）**：连接层已实现——单连接 `ws-actor`（粘包拆包、0xfc→0xfb、0xfa 事件、0xff 回执、20 ms pump、限速令牌桶 230/s、回执 Promise + 10 s 超时、指数退避 1s→60s、1008/429 时禁用重连）、`write-pool`（1–5 条 writeonly 连接按 pending 最少分发）、AES-256-GCM 加密 token 存储、Vue 面板。调度层仅在 `Todo.md`：优先级堆 `base(棋盘+随机, 缺失=10000) × 1/(1+heat×penalty) + edge_bonus`、每 token 冷却租赁状态机、batcher、worker、命令总线/事件总线，均未落地。

**zhwapp（Python）**：读图 → 行优先逐像素 `requests.post`（JSON `x,y,color,uid,token`）→ `time.sleep(30)`；异常只打印，无重试/退避/并发/观测。旧协议（2024），与 2027 不兼容。

### 1.3 两个需要先校准的事实（避免误比对）

1. **`Kaumkly/LGS-2027-MzNo1` 不是 2027 协议实现**：其 `docs/api.md`、`README.md` 与 `ws-actor.ts` 使用 `0xfe` 31 字节单笔请求、`0xff` 回执（`0xef/0xee/0xed/...`）、`0xfc` Ping、`0xfa` 7 字节事件、`getboard` RGB HTTP 轮询、256 包/s 限制，均为 2026 线格式；没有 2027 的槽位/BATCH/TICK/zstd 单帧/声呐。调度部分未实现。因此它在"调度策略"列只能作为**设计意图**对照，不能当作 2027 行为基线。
2. **`zhwapp/ZH-LSPaintboard` 不构成 2027 对照**：2024 年旧 HTTP API + 逐像素 + 固定 30 s 睡眠，没有任何调度或并发概念；保留在表中仅为完整性。

---

## 2. 六维对比

> 表中"控制点"为本仓库 `NewSch1122`（Classic 仅作基线）；`—` 表示未实现或旧项目不适用。

### 2.1 调度策略

| 维度 | 本仓库（NewSch1122） | zzwdsj（Go） | concertb（Py） | Kaumkly（TS，设计） | zhwapp |
|---|---|---|---|---|---|
| 目标顺序 | 单层 known 像素；矩形网格分块 + 块内行蛇形 | Hilbert 序、前景/背景两层、六线工作区、背景环序分块轮转 | 单层；箱内蛇形路线，每 token 连续切片 | — | 行序 |
| 首遍移动局部性 | 块内相邻 d=1；块大小按槽位近似方形 | Hilbert 相邻 d=1；区域紧致 | 蛇形 d=1；到端点反向免回程 | — | 无 |
| 声呐/迷雾 | 菱形密铺中心 + 边缘补射 + 已知区补中心；行蛇形分配；声呐是固定角色组 | 侦察槽 `chooseScout` 巡逻受损最快区域；低槽位下 `chooseSurvey` 借闲置刷子（每 9 s 一次） | 巡检本身即密铺路线；无独立角色，靠 guard 阶段全覆盖 | — | 无 |
| 修复触发 | 声呐观测：`color_diff > repair_thresh` → damaged；`tick==0` 或超 `repair_verify_ms` → stale；自由槽全局扫 + 绑定槽只扫自己中心区 | 区域级阈值（≥3 px 且 ≥20%）+ 视觉权重；`repairDamaged` 权重降序；空闲后进层内拍卖 | `suspects` 集合（声呐 + 公共流）；最近邻 ≤96 格优先 | 设计：棋盘/边缘/热衰减优先级 | 无 |
| 修复选点 | 自由槽按 `pass`（damaged 优先）；绑定槽每轮每槽 ≤1 笔、块内轮转起点；仅槽内按距离挑 | `base + k·d` 全局最廉；重损区优先；可跨区借邻近空闲 token | 全局最近 suspect，超距放弃 | — | 无 |
| 角色模型 | **固定三组**（tokens.json 配比）；无运行时重分配 | 动态：视觉分 ≤0.9 全前景，0.9→1.0 线性交接，至少留 10% 修前景；低槽位子池；caption 专职；`rolePool` 随 bound 变化重算 | **单池**：无固定角色，冷却好的 token 统一按 suspects/路线 插队 | 设计：每 token 冷却租赁 | 无 |
| 冷却/节奏 | `ready_for = not_before + 预测 c0+k·d`；结果回来推进 `not_before`；COOLING 回退重排（**保守式**） | 本地 `NotBefore/pendingUntil`，服务器时钟 `nowUs`；从 RULES `server_time` 与 OK 提交时间校准偏移；每轮 Step 发一拍 | **乐观调度**：发送即推进 `ready=now+c0+k·d`，COOLING 按服务器余量回滚；每 2 ms 攒批 | 设计：租赁状态机 | 固定 30 s 睡眠 |
| 状态/反馈 | `Plan.done` + 声呐 `(color,tick)`；`Board` 有 L1/L2 与公共画面但调度不用；无 per-pixel 确认版本 | `Belief(color,tick)` 只接受更新 tick；`attempted`；duty 衰减（2 min 半衰、目标/非目标时间比 <0.5 判丢失）；20×20 重涂热力图；`VisualScore` | `World` 声呐 `(color,tick)` + suspects 集合；公共流只作 suspects 来源；无 done 位图，按 suspect 差量 | — | 无 |
| 选址/搬迁/尺寸 | 无（固定图像位置与尺寸） | 有：重涂风险 ≥0.12 且候选安静 40%，前景完成度 <60% 才搬；按 token 数饱和尺寸；Restart 可续址 | 有离线选址工具 `place.py`（活跃度热力图 + 边缘密度 + 居中）；运行时无自动搬迁 | — | 无 |
| 目标表达力 | 单层 RGBA 像素集；无权重/描边/背景分层 | 前景（白笔画 + halo）+ 方形黑底；瓦片权重；caption | 单层方形区域 | — | 单层 |

### 2.2 任务分配

| 维度 | 本仓库 | zzwdsj | concertb | Kaumkly（设计） | zhwapp |
|---|---|---|---|---|---|
| 分配粒度 | paint 块→槽位连续段；sonar 中心均分/共享；repair 按自由/绑定分区 | 六线工作区≈每 token 一区；协防从邻接图借邻近空闲 token（≤3 层，≤2 个/区）；拍卖补漏 | 路线连续切片均分；suspects 全局共享，谁冷却谁接最近 | 队列 + worker 领 token | 无 |
| 均衡机制 | 无；块大小按槽位数量算，但 sonar/repair 负载不随比例自适应 | 动态配额 + 邻域协防；受损区被重点支援 | 同质池天然均衡（差在 suspects 距离门槛） | 未实现 | 无 |
| 空闲资源利用 | 三组互不借用；`kFreeRepairSlots=16` 写死；paint 完成后闲置 | 背景 token 可借作 survey；前景干净后可支援受损区 | 无角色概念，空闲即接 suspect | — | 无 |
| 跨区调兵成本 | 仅槽内按距离排序；无全局代价匹配 | `base+k·d` 拍卖 + 受 aid 邻接限制 | 最近邻选 suspect，超 96 格不追 | — | 无 |

### 2.3 并发处理

| 维度 | 本仓库 | zzwdsj | concertb | Kaumkly | zhwapp |
|---|---|---|---|---|---|
| 连接模型 | 1 条工作 WS + 可选 1 条 public 观察连接（默认有 token 不启用） | 单 WS；readLoop goroutine + `msgs` chan(64) + 主循环 8 ms ticker；WebUI/Admin 独立 HTTP | 2 条 WS：work（`public=0`）+ obs（`public=1`）；asyncio 单循环 | 1 读 + N 写（≤5，writeonly）连接池 | 无 |
| 调度线程 | 主循环 poll(50 ms) 发 BATCH/处理 TICK；3 个后台生产者线程按 250/500/800 ms 轮询 | 单 goroutine 主循环 + mutex 保护 Bot；每 8 ms pump 一次（binds+paints 合一条 BATCH） | 单事件循环；每 2 ms 循环攒一批发一条 BATCH | 20 ms pump；写连接按 pending 最少分发 | 同步 |
| 发送节奏/限速 | 一次 flush 发全部 outbox；**不切分、不限速**；RULES 的 `max_paints_per_message/max_message_bytes/msg_rate/msg_burst` 解析未用 | 每 8 ms 一拍；回执/结果按顺序记录匹配；无显式令牌桶（2027 安全线内） | 每 2 ms 最多一批；无显式速率限制；单连接符合"不要多开" | 每连接令牌桶 230/s；单包 ≤32 KB 拆包；封禁码停连 | 无 |
| 背压/下行 | 轮询及时读 TICK；`Plan` 认领 per-group 队列上限 | readLoop 单独 goroutine 及时消费；chan 缓冲 64；120 s 读超时 | `async for` 持续收帧；公共流独立连接避免拖慢 TICK | 回执超时 10 s 清理 | 无 |

### 2.4 容错机制

| 维度 | 本仓库 | zzwdsj | concertb | Kaumkly | zhwapp |
|---|---|---|---|---|---|
| 断线重连 | close code 分级：4005 停止返回 2；4000/4002 30 s→300 s；其余 1 s→60 s 指数；重连前 `take_pending()` 交回调度器重排 | 1 s→30 s 指数退避；重连重置绑定/pending；`since=V` 续传；读超时 120 s | 0.5 s→10 s 指数；`since=V`；重连重绑全部 token | 1 s→60 s；1008/429 禁用重连 | 无（仅打印） |
| 关闭码语义 | **有**（4000/4002/4003/4004/4005 区分处理） | 无（一律重连） | 无（一律重连） | 有 1008/429 停连（2026 协议） | 无 |
| 结果状态码 | OK / Cooling（回退重排）/ SlotInvalid（重绑）/ BadToken（**永久退休** + 回收未发 outbox）/ Error | OK / Cooling / NO、BANNED、BAD 统一解绑后 5 s 重试同一 token | Cooling 回滚；NO_PAINT_TOKEN 解绑；其余仅计数 | 0xef/0xee/0xed/...（旧协议） | 无 |
| Token 生命周期 | 不自动申领；BAD 退休；重连重绑剩余；`SlotInvalid` 重绑 | 绑定失败 5 s 后重试；Access Key 换取（外部 web 提交）；BAD 无永久淘汰 | 首次打开绑定；NO 解绑后仅重连恢复；无重领 | 后端自动 `gettoken` 换取、AES 加密落地、刷新按钮 | 无 |
| 时钟/状态一致性 | RULES `server_time` 解析但**未用于时钟校准**；冷却靠本地 tick | RULES 校准 + OK 提交时间二次校准；`Belief` 按 tick 新旧拒绝过期观测 | RULES 校准 `clock_off`；`World` 同 tick 语义校验 | 回执超时清理 | 无 |
| 异常恢复 | 重连后 `prepared` 不重建 target/调度器；RULES 重发不传播（按服务端问题处理） | RULES 重发时更新 rules、重建引擎分区；尺寸不符报错 | RULES 尺寸变化时重建 World/路线/分配 | 未实现 | 无 |

### 2.5 可扩展性

| 维度 | 本仓库 | zzwdsj | concertb | Kaumkly | zhwapp |
|---|---|---|---|---|---|
| 架构分层 | `IScheduler` + `SchedulerDeps` + `Plan/Target/Board/PaintQueue/Painter/WorkConnection` 清晰；Classic 与 NewSch1122 并存（部分逻辑复制） | `pb`（protocol/client/board/sched/place/sizing/policy）+ setup + webui 分层；运行期 `Policy` 热调；Admin 增删 token | 小模块清晰：codec/world/tiling/place/runner/conn + tools；无运行期策略 | `app/domain/infra/shared` + 命令总线 + 事件总线 + 加密仓储（设计好，多数未实现） | 单文件函数 |
| 配置方式 | CLI + tokens.json；存在死参数（`repair_follow`、`exec_ms`、`early_us`、`kFreeRepairSlots` 常量） | CLI + Admin Policy 热调；token 页面管理 | CLI + tokens 文件；参数少 | config.json + REST | 手改源码 |
| 测试与验证 | 14+ 离线测试、`fake_server_test` 端到端、`scheduler-eval` 离线测评 + HTML 报告；无 CI/ASan | `sched_test.go`、`place_test.go`、`sched_low_token_test.go`、`protocol_test.go` 等大量单测 | `selftest.py` 覆盖编解码/历史层/声呐几何/密铺覆盖率；无调度单测 | Phase1 基础设施单测（codec/限速/回执/退避） | 无 |
| 可观测接口 | `SchedulerStats{queue_total, painted, passes}`；日志；无运行时面板/HTTP | `/api/stats`、`/healthz`、Admin 面板、OnStats/OnPaint/OnBind 回调 | 每 5 s 终端报表；tools 脚本 | 面板 progress/logs（后端调度未接线） | 无 |

### 2.6 性能监控

| 维度 | 本仓库 | zzwdsj | concertb | Kaumkly | zhwapp |
|---|---|---|---|---|---|
| 运行时指标 | `painted/passes/queue_total`；WorkConnection 的 ok、bind_fail、按组 ok | `Tokens/Bound/PaintsOK/PaintsReject/Version/TargetPx/Pos/Layer/FgDone/FgTotal/Scale`；15 s 日志含 `knownWrong/unknown` | 5 s 报表：phase、done/total、px/min、bound、cooling、err、suspect、fix、V、cpu、ETA | progress(total/painted/failed/ackCounts/queueLength)、logs、WS 推送 | 无 |
| 评测口径 | `scheduler-eval` 三场景（fill/attack/burst）+ `tools/scheduler_report.py` 归一化评分、条形/雷达/热力 HTML | 自测 + 单测；无统一基准程序 | README 实测表（首遍 2400 px/min、巡检 36.5 s/轮、破坏 10×10 发现 ≤36.5 s、修复 ~9 s、等效 24k px/min、CPU/内存） | 无 | 无 |
| 可观测深度 | 中等（离线强、线上弱） | 强（线上面板 + 回调 + 拒绝/未知数） | 中等（终端报表，无面板） | 弱（后端未接） | 无 |

---

## 3. 差距分析

### 3.1 本仓库的优势（应保持，不要为了"像别人"丢掉）

1. **协议执行与错误语义最严谨**：close code 透传与分级（4005 停止、4000/4002 长退避）、`BAD_PAINT_TOKEN` 永久退休并回收未发 outbox、`SlotInvalid` 重绑、断线 `pending` 回填、zstd 单帧强校验。两个 2027 参考客户端都**没有** close code 特判，BAD token 要么重试同一 token（zzwdsj）要么只计数（concertb）。
2. **可重复离线评估是独有资产**：`scheduler-eval` 用真实客户端栈（WorkConnection/Board/TokenPainter/调度器）+ 进程内模拟服务端，三个场景可扫描槽位与策略；`scheduler_report.py` 输出归一化综合分与 HTML 图表。参考项目只有零散单测或手工实测，无法在同一条件下对比。
3. **模块化策略切换**：`IScheduler`/`SchedulerDeps` 让 Classic 基线与实验策略并存，改调度不碰协议与传输；`sonar_tiling` 与 `target_builder` 独立可测。
4. **声呐密铺的几何实现与 concertb 同级**：同格基、边缘补射、已知区补中心、行蛇形排序；刚改为"绑定 repair 槽按自己中心区的观测只修损坏/过期点"，比无条件重画中心点前进了一步。
5. **fake-server 是理想网络对照环境**：零延迟、事件驱动公共流、实时 web 画布端点，适合作为"策略差异"的干净基线。

### 3.2 差距（按严重度）

**D1 状态模型与反馈闭环（P0）**
- 我们：`Plan.done` 位图 + 声呐 `(color,tick)`；`Board::canvas_snapshot()` 无调度调用；public 画面不参与；`done` 仅由 OK 置位。没有带版本/时间戳的 per-pixel 确认状态，也没有 `attempted`。
- 对照：zzwdsj `Belief(color,tick)` 只接受更新 tick、`attempted` 区分"从没画过"与"画过被覆盖"、duty 衰减判"真的丢了"、热力图与视觉分；concertb 用 `suspects` 差量集合，任何观测（声呐/公共流）都能更新目标。
- 后果：误判完成并退出、重连后旧 `done` 漂移、修复延迟无界（取决于声呐是否经过）、无法回答"这个像素当前对不对、上次确认何时"。

**D2 资源分配静态、无回流（P0）**
- 我们：paint/repair/sonar 三组由 `tokens.json` 固定；`kFreeRepairSlots=16` 写死；`--repair-follow` 未生效；paint 完成后不接 repair/声呐；repair 绑定槽与自由槽分工固定；无运行时按脏像素量调节配比。
- 对照：zzwdsj 视觉分驱动的 fg→bg 交接（至少留 10% 修前景）+ 邻域协防 + 低槽位子池 + scout/survey 借用；concertb 单池，空闲 token 自动接最近 suspect；Kaumkly 计划按 token 租冷却。
- 后果：高槽位时 paint 完成后 80% 资源空转；`kFreeRepairSlots` 成为修复吞吐硬上限；声呐/修复比例无法随攻击强度自适应。

**D3 任务-槽位匹配缺全局代价观（P1）**
- 我们：paint/sonar 按块 FIFO，只有同槽位内按距离挑；repair 仅 free 槽全局、绑定槽限本中心区；跨区调兵没有 `c0+k·d` 代价比较；矩形分块遇到非矩形/稀疏目标时 known 过滤后相邻笔可能长跳（`avg_hop` 上升）；没有 zzwdsj 的 Hilbert 连续序 + 拍卖，也没有 concertb 的"到端点反向"省回程。
- 后果：大图/异形图/多角色并发时移动冷却占比上升；受损点离绑定中心远时修不了（只能等自由 16 槽）。

**D4 运行时性能监控不足（P0）**
- 我们：线上只有 3 个计数；`scheduler-eval` 离线指标较全但缺按槽均衡、检测/调度/执行分段延迟、时序脏像素、合规余量、多 seed 方差；主程序没有 `/healthz`、`/api/stats` 或周期性结构化日志。
- 对照：zzwdsj 有 Stats + `/api/stats` + 15 s 日志（含已知错/未知像素）+ 回调；concertb 每 5 s 报表（px/min、ETA、cpu、suspect、fix、cooling）。
- 后果：线上每一次"变慢/被刷/掉线"只能靠猜；调度改动无法回归验证。

**D5 协议限值执行层（P0，独立于调度但会导致掉线）**
- 我们：`flush` 一次发全部 outbox；不按 `max_paints_per_message` 切分、不检查 `max_message_bytes/max_payload_bytes`、无 `msg_rate/msg_burst` 令牌桶；`RULES` 这些字段解析后丢弃（`msg_rate/msg_burst/max_payload_bytes` 读掉即弃）。
- 对照：Kaumkly 每连接令牌桶 + 32 KB 拆包；concertb 2 ms 一拍；zzwdsj 8 ms 一拍。槽位 32768 或服务端热调低上限时我们会直接 `4002/4000`。

**D6 容错细节（P1）**
- RULES 重发不传播：尺寸变化后旧 `target_/Plan` 越界风险（按既定决定不改服务端行为，但客户端至少应防御性校验 W/H 并重建或停连）。
- 无时钟偏移校准：`Rules.server_time` 解析未用；保守冷却在本地时钟偏移大时会低估/高估 ready，也限制后续做乐观调度。
- Token 池化/自动申领不在客户端（`gettoken` 独立工具），无过期重领；长期运行需外部脚本保障。

**D7 目标表达力与对抗适应（P2）**
- 我们：单层像素集，无结构权重（描边/边缘）、无前后景分层、无 caption、无选址/搬迁/尺寸自适应、无视觉分。zzwdsj 在这些方面完整；concertb 有离线选址热力图。
- 适用场景：高对抗（多竞争者）、大尺寸/结构化图案、无人值守长跑；当前默认"画自己的图 + 低频修复"够用，但被持续针对时缺少"搬走/缩小/先保轮廓"的手段。

**D8 并发模型与事件驱动（P2）**
- 我们：50 ms 主循环轮询 + 3 个固定间隔 sleep 生产者线程；TICK/解析/flush 单线程。zzwdsj 8 ms ticker + channel，concertb 2 ms asyncio 循环。槽位多、TPS 高时，轮询粒度与一次发全部 BATCH 可能成为瓶颈；但单连接方向正确（concertb 也明确"不要多开连接"），无需照搬多写连接池（那是 2026 协议 256 包/s 的解法）。

### 3.3 可改进方向（按投入/收益排序）

1. **闭环状态模型（先做，改动集中在 `Plan`/`ClassicResultHandler`/`NewSch1122`）**
   - per-pixel：`written_tick/color`（OK 时写）、`observed_tick/color`（声呐/公共快照写，按 tick 新者胜）、`attempted`；`done` 由 `observed==target 且 observed_tick ≥ 门槛` 派生。
   - 修复输入改为"颜色不符 / 确认过期 / 从未确认"，修复优先级 = 权重或等待时长；`done()` 改为"全部 known 已确认"。
2. **发送合规（独立小改动，先于一切调参）**：`flush` 按 `max_paints_per_message` 切分、校验压缩前后大小、`msg_rate/msg_burst` 令牌桶；超出时留在 outbox 下一拍再发。
3. **资源动态化（低成本起步）**：`kFreeRepairSlots` 改配置（接上 `repair_follow`）；paint/sonar 队列空时把槽位借给 repair（或至少允许在重连时重分组）；按 damaged 数量按比例调整 sonar/repair/paint 的配额。
4. **状态观测补齐**：把 P0 指标接入 `SchedulerStats`/定期日志与 `scheduler-eval` 字段；主程序可选一个本地只读 stats 端点（可复用 fake-server 的 WebSocket 推送思路）。
5. **代价与顺序优化**：repair 全局按 `c0+k·d` 选最近；paint 跨块转移按代价；每轮终点→下轮起点做方向反转/匹配；异形目标改用 Hilbert 序或连通区分块，减少空洞跨跳。
6. **时钟校准与乐观调度（收益中等、需谨慎）**：用 RULES `server_time` 建 offset；先做"预测冷却"指标（实际 COOLING 率），再考虑 concertb 式乐观推进（发送即推进 ready，COOLING 回滚）。
7. **长期增强（P2）**：分层目标 + 结构权重（照 zzwdsj 的 VisualScore/瓦片权重）、重涂热力图选址/搬迁、按 token 数饱和尺寸；仅在确有高对抗/结构化图案需求时投入。
8. **观测接口与测试**：`/healthz` + `/api/stats` 或结构化日志行；多 seed 基准；把 `attack.py` 场景接入自动回归。

---

## 4. 评估指标扩展

### 4.1 现有指标基线（`scheduler-eval --csv`）

已有：`fill_ms/fill50_ms/fill90_ms`、`completed`、`ok_per_s`、`cool_pct`、`noop_pct`、`avg_hop`、`ok/ok_paint/ok_repair/ok_sonar`、`sent_*`、`cooling/invalid/noop/bind_failures`、`repair_n/mean/p95/max`、`dirty_avg/max/end`、`corruptions`、`sonar_known_pct`、`burst_n/mean/max/unrecovered`；`tools/scheduler_report.py` 按组归一化综合评分。

主要不足：
- 只有均值/末端，没有时序曲线与分段延迟；`avg_hop` 掩盖长跳；`dirty_end` 掩盖瞬态。
- 无按槽均衡/饥饿指标（`--verbose` 只打印、不进 CSV）。
- 无合规类指标（BATCH 大小/速率/关闭码/COOLING 率）。
- 无闭环健康指标（已画对但未确认、已标完成但实际错）。
- 单 seed 单次运行，无方差/排名稳定性；`--scale` 较小时有系统性偏差。

### 4.2 扩展指标目录

符号约定：`S` 总槽位（按角色可分别计），`T` 统计窗口（秒，等效时间），`N` 目标 known 像素数，`d` 曼哈顿距离，`c0/k` 取 RULES，`weight` 为目标像素/区域权重（无权重时取 1）。

#### A. 效率与吞吐

| 编号 | 指标 | 含义 | 计算口径 | 适用场景 | 优先级 | 归属 |
|---|---|---|---|---|---|---|
| E01 | 单位槽位产率 | 每个槽每秒有效落笔，消除槽位数影响 | `ok / (S × T)`（按角色分别算亦可） | 不同槽位配比/规模横比 | P1 | eval + runtime |
| E02 | 理论效率 η | 实际首遍耗时相对理想路径的占比 | `η = [N × (c0 + k)] / (S × fill_ms)`（t90 时分子取 `0.9N × (c0+k)`）；理想=每笔 d=1、无排队、无冷却回滚 | fill 方案比较，区分"策略损耗"与"槽位不足" | P1 | eval |
| E03 | 移动代价占比 | 冷却中由移动距离造成的比例 | 逐笔取 d：`k·mean(d) / (c0 + k·mean(d))`；或 `1 − c0/(c0+k·mean(d))` | 判断局部性改进空间；`hop` 的经济化表达 | P0 | eval + runtime |
| E04 | 跳距分位与跨区跳率 | 捕捉偶发长跳（均值看不到） | `hop_p50/p95/max`；`cross_rate = #(d > L_block)/总笔`，`L_block` 取块/区等效边长 | 巡检/修复/跨区调兵；回归长跳退化 | P0 | eval + runtime |
| E05 | 尾段慢速比（straggler） | 最后 1% 像素耗时拖尾程度 | `t99/fill_ms` 或 `max_slot_finish / median_slot_finish`；同时报 `t50/t90/t99` | 负载不均、块大小/角色配额是否合理 | P1 | eval |
| E06 | 每正确像素成本 | 达到目标消耗的总笔数效率 | `(sent_paint + sent_repair + sent_sonar) / 变对像素数`；无效笔比例 `1 − 有效笔/sent` | 比较不同策略/配比的经济性；发现空转浪费 | P1 | eval |

#### B. 分配与均衡

| 编号 | 指标 | 含义 | 计算口径 | 适用场景 | 优先级 | 归属 |
|---|---|---|---|---|---|---|
| E07 | 槽位利用均衡度 | 各槽位 OK 数是否均匀（发现饥饿） | 按角色对 `ok_by_slot[]` 计算 `CV = σ/μ`、`Gini`、`max/median` | sonar 槽饥饿、paint 块大小不均、repair 绑定槽偏斜 | P0 | eval（CSV 导出）+ runtime |
| E08 | 角色空转率 | 固定分组是否在空转 | 按角色 `noop% = 1 − 发送笔数/(可用槽秒 × 该槽理论最大笔率)` 或"队列空档时间占比" | 判断"paint 完成后是否该回流 repair/sonar" | P0 | eval + runtime |
| E09 | 队列等待与积压 | 调度瓶颈还是执行瓶颈 | `claim→发送` 的 p50/p95；各队列长度峰值与均值；最老未派发 op 年龄 | 队列上限/派发节奏调参；判断 cap 是否饿死任务 | P1 | eval + runtime |
| E10 | 角色交接/借用收益 | 动态分配是否值得（未来引入后） | 交接次数、交接后单位时间脏像素下降、借用槽 OK 数占比、交接开销（换区冷却） | 评估 zzwdsj 式动态交接或"paint 借给 repair" | P1（引入后） | eval |

#### C. 反馈与修复（闭环）

| 编号 | 指标 | 含义 | 计算口径 | 适用场景 | 优先级 | 归属 |
|---|---|---|---|---|---|---|
| E11 | 发现延迟 detect_ms | 被覆盖到首次被感知的时间 | 对每次覆盖事件记 `t_detect − t_overwrite`；报 n/mean/p95/max；检测率 = 被发现覆盖数/总覆盖数 | 评估声呐覆盖/公共流对账是否足够快；决定巡检预算 | P0 | eval（注入覆盖）+ runtime |
| E12 | 修复分段延迟 | 区分"检测慢"还是"调度慢/执行慢" | 覆盖→发现 = detect；发现→派发 = dispatch；派发→OK = repair；总 restore = detect+dispatch+repair；各报 p50/p95/p99/max（仅统计被发现的覆盖） | 修复瓶颈定位；验证"有界修复期限"；防止均值/幸存者偏差 | P0 | eval + runtime |
| E13 | 脏像素时序曲线 | 瞬态恶化与恢复形状 | 每采样窗口记 `dirty(t)`；报 `AUC/(T×N)`（时间平均脏面积比例）、峰值、RMS、稳态均值；绘图输出曲线 | 对抗持续覆盖时的稳态、爆发后的恢复曲线（比 `dirty_avg/end` 更完整） | P0 | eval（需加时间序列）+ runtime |
| E14 | 修复浪费率/重复率 | 修复是否打空 | 浪费 = 修复时像素已正确的笔数/修复总笔；重复 = 同一像素在窗口内被修复 ≥2 次的次数/修复总笔 | 检查 claim/观测状态质量；free 槽全局扫描与绑定槽去重效果 | P1 | eval + runtime |
| E15 | 未确认率与陈旧误判率 | 开环风险量化 | 未确认率 = `#(known 中无新鲜观测)/N`；陈旧误判率 = `#(done 但最新观测≠目标)/#done` | 验证闭环状态模型是否生效；指导公共快照版本门槛 | P0 | runtime（+eval 注入） |
| E16 | 检测覆盖率与重复采样率 | 声呐预算效率 | 覆盖率 = 被声呐看过的 known/N；重复采样率 = `13 × sent_sonar / 唯一覆盖像素`；巡检周期 `T_scan = N / (13 × sonar_ok/s)` | sonar 槽配比与密铺路线优化 | P1 | eval + runtime |
| E17 | 恢复容量（稳态） | 能顶住多强的持续覆盖 | 固定注入率 λ 扫描，记录稳态 `dirty` 均值/峰值与漂移斜率；取"脏像素不随时间增长"的最大 λ；爆发场景报恢复时间分布与未恢复比 | 评估 repair 槽配置上限与对抗容量 | P2 | eval |
| E18 | 结构加权完成度/损伤 | 画面"看起来像不像" | `Σ weight × [correct] / Σ weight`；损伤权重比 = 受损区域权重/总权重；无权重时退化为像素完成度 | 结构化图形（轮廓/描边/分层）优先修复；对应 zzwdsj 的 VisualScore | P1（有分层/权重后 P0） | eval + runtime |

#### D. 协议合规与传输

| 编号 | 指标 | 含义 | 计算口径 | 适用场景 | 优先级 | 归属 |
|---|---|---|---|---|---|---|
| E19 | BATCH 负载合规 | 是否会被 `4000/4002` 打断 | `paints/batch` 与 `bytes/batch` 的 p95/max；超限次数；压缩比；超 `max_paints_per_message` 或 `max_message/payload_bytes` 的计数 | 高槽位/服务端调低限值时必测 | P0 | runtime + eval |
| E20 | 消息速率余量 | 是否逼近限流 | 滑动 1 s 的 `msg/s` 峰值 / `msg_rate`；突发窗口令牌消耗；理论需要 msg/s（TPS 上下行） | 槽位扩展前容量评估 | P1（限值落地后 P0） | runtime + eval |
| E21 | 冷却回滚率 | 本地冷却预测/乐观调度是否准 | `rollback = cooling / (ok + cooling)`（按绘画记录）；乐观命中率 `= 1 − rollback`；平均回滚等待 ms | 决定是否启用乐观调度；发现时钟偏移 | P0 | eval + runtime |
| E22 | 关闭码与违规预算 | 封 IP 风险 | 4000/4002/4003/4004/4005/429 计数与 10 分钟滑窗；违规事件归零时间 | 线上安全红线；重连策略验证 | P0 | runtime + eval |
| E23 | 传输健康 | 带宽与背压 | 上下行 bytes/s；帧间隔 p95；未消费下行积压；心跳 RTT p95（若有 Ping/Pong 统计） | 长跑稳定性、4003 风险 | P1 | runtime |

#### E. 稳定性与资源（长跑）

| 编号 | 指标 | 含义 | 计算口径 | 适用场景 | 优先级 | 归属 |
|---|---|---|---|---|---|---|
| E24 | 断线恢复 | MTBF/MTTR 与数据损失 | 每小时重连次数；断线到重新 all-bound 的耗时；pending 回放笔数/比例；断线期间丢笔（未回填）数 | 7×24 值守；验证 since 续传与 outbox 回收 | P1 | runtime |
| E25 | Token 健康 | 失效/绑定状态 | per-hour BAD/NO 次数、退休 token 数、绑定成功率、首次绑定耗时、重绑延迟 | token 池化/过期重领需求判断 | P1 | runtime |
| E26 | 长跑漂移 | 性能是否随时间退化 | 每小时 `ok/s`、修复延迟、脏像素、内存 RSS、队列长度的斜率；6 h/24 h 对照 | 内存泄漏、队列老化、时钟漂移 | P2 | runtime |
| E27 | 资源与延迟开销 | 高槽位下客户端容量 | CPU%、RSS/1k 槽位、主循环/事件循环延迟 p99、TICK 处理耗时 p99、`step()` 耗时 p99 | 槽位拉到 4096+ / 32768 的可行性 | P2 | runtime |

#### F. 评估方法学

| 编号 | 指标 | 含义 | 计算口径 | 适用场景 | 优先级 | 归属 |
|---|---|---|---|---|---|---|
| E28 | 多 seed 方差与置信区间 | 结论是否稳定 | 同配置跑 n≥3–5 个 seed，报 mean ± 95% CI；评分也报区间 | 所有策略/配比对比；防止单次波动误判 | P0 | eval |
| E29 | 排名稳定性 | 排序是否随 seed/scale 抖动 | 跨 seed 的 Kendall τ 或 Top-1 一致率；`--scale 0.05` vs `0.25` 的评分漂移 | 验收综合评分体系本身 | P0 | eval |
| E30 | 基线/理论上界比 | 相对提升是否显著 | `score / classic_score`、`fill_ms / lower_bound`（与 E02 配合） | 汇报与迭代验收 | P1 | eval |

### 4.3 指标优先级清单（适合纳入本调度的落地顺序）

| 优先级 | 序号 | 指标（编号） | 纳入位置 | 解决的问题 |
|---|---|---|---|---|
| **P0-1** | 1 | 槽位均衡 CV/Gini + 按角色空转率（E07、E08） | eval 导出 + runtime Stats | 立即量化 sonar 槽饥饿、paint 完成后空转，是"资源是否该回流"的依据 |
| **P0-2** | 2 | 移动代价占比 + hop p95/跨区跳率（E03、E04） | eval + runtime | 把 `avg_hop` 变成可解释的冷却成本；暴露异形图/跨区长跳 |
| **P0-3** | 3 | 冷却回滚率（E21） | eval + runtime | 判断本地冷却预测与时钟偏差；为乐观调度把关 |
| **P0-4** | 4 | 发现/派发/修复三段延迟（E11、E12） | eval（覆盖注入）+ runtime | 定位修复瓶颈究竟在声呐检测、claim 还是发送；支撑"有界修复期限" |
| **P0-5** | 5 | 脏像素时序 AUC/峰值（E13） | eval 增加时间序列输出 | 替代 `dirty_avg/end`，看清瞬态与稳态 |
| **P0-6** | 6 | 未确认率 + 陈旧误判率（E15） | runtime（+ eval 注入） | 度量当前"开环"风险，验收闭环状态模型改造 |
| **P0-7** | 7 | BATCH 负载合规 + 关闭码/违规计数（E19、E22） | runtime + eval | 防止 4002/4000/4005 掉线与封 IP；RULES 限值落地前先量化 |
| **P0-8** | 8 | 多 seed 方差 + 排名稳定性（E28、E29） | eval / report | 让综合评分和策略比较可信，避免单次噪声误判 |
| **P1-1** | 9 | 单位槽位产率 + 理论效率 + 尾段慢速比（E01、E02、E05） | eval | 区分"槽位不够"与"策略损耗"，跨配比公平比较 |
| **P1-2** | 10 | 检测覆盖率/重复采样率/巡检周期（E16） | eval + runtime | 优化 sonar 预算与密铺路线 |
| **P1-3** | 11 | 修复浪费率/重复率（E14） | eval + runtime | 检验 claim 去重与绑定槽修复质量 |
| **P1-4** | 12 | 每正确像素成本（E06） | eval | 经济性对比；发现无效笔 |
| **P1-5** | 13 | 队列等待/积压（E09） | eval + runtime | 调度 vs 执行瓶颈定位；队列 cap 调参 |
| **P1-6** | 14 | 结构加权完成度/损伤（E18） | eval（引入分层后 runtime） | 让修复优先保轮廓/描边；对接 zzwdsj 视觉分思路 |
| **P1-7** | 15 | 断线 MTTR/MTBF、Token 健康（E24、E25） | runtime | 长跑值守与 token 池化决策 |
| **P1-8** | 16 | 消息速率余量 + 传输健康（E20、E23） | runtime + eval | 槽位扩容前的容量评估 |
| **P1-9** | 17 | 角色交接/借用收益（E10） | eval | 动态资源分配（若实施）的验收 |
| **P2-1** | 18 | 恢复容量与稳态攻击曲线（E17） | eval | 对抗仿真，确定 repair/sonar 配置上限 |
| **P2-2** | 19 | 长跑漂移（E26） | runtime | 6h/24h 值守稳定性 |
| **P2-3** | 20 | 资源与调度延迟开销（E27） | runtime | 高槽位（32768）可行性 |
| **P2-4** | 21 | 基线上界比（E30） | eval/report | 汇报与迭代验收 |

### 4.4 测量方法学要求（否则指标会被误读）

1. **同组比较**：只在 `(scenario, slots, scale)` 相同的组内比较综合分；跨槽位先看 E01/E02/E06 这类归一化指标。
2. **多 seed**：每个配置至少 3–5 个 seed，报告均值 ± 95% CI；排名用肯德尔 τ 检查稳定性（E28/E29）。
3. **scale 校验**：`--scale 0.05` 下调度器固定 20 ms 重排会引入偏差；关键结论用 `--scale 0.25` 或 `1` 复核；报告中同时给等效时间与真实时间口径。
4. **分段而非总分**：修复类必须同时看恢复率、覆盖因子（已纳入 `scheduler_report.py`）与三段延迟，禁止只比均值（幸存者偏差）。
5. **时间序列优先**：对抗/爆发场景要保留 `dirty(t)` 与每笔延迟样本，没有曲线就不要只凭单点均值下结论。
6. **指标落盘**：新增字段统一进 `scheduler-eval --csv`（并在 `scheduler_report.py` 加对应列/图），运行时字段进 `SchedulerStats` + 周期日志，两边字段同名同口径，便于离线复现线上。

---

## 5. 建议路线（与指标对应）

1. **本周（P0）**：`Plan` 闭环状态（E15 有度量）→ `flush` 合规切分/限速（E19/E22 可测）→ 在 `scheduler-eval` 加 E03/E04/E07/E08/E11/E12/E13/E21/E28/E29 字段，`scheduler_report.py` 加曲线与均衡图。完成后再谈调参。
2. **下一阶段（P1）**：`kFreeRepairSlots` 配置化 + paint/sonar 空闲借用 + `repair` 全局按 `c0+k·d` 选点（E10 验收）→ RULES `server_time` 校准 + 冷却预测准确率评估 → 异形目标/Hilbert 或连通区分块（E03/E04 验收）→ 分层目标 + 结构权重（E18 验收，参考 zzwdsj）。
3. **长期（P2）**：重涂热力图选址/搬迁与尺寸自适应、恢复容量扫描（E17）、高槽位容量压测（E27）、长跑漂移（E26）。

---

## 附：证据索引（便于复核）

- 本仓库：`src/scheduler/new_sch1122.cpp`（矩形分块、蛇形、repair/sonar 循环、`kFreeRepairSlots`）、`src/scheduler/sonar_tiling.cpp`（格基密铺、边缘补射、蛇形排序）、`src/paint/token_painter.cpp`（`ready_for`、COOLING 回退、retired）、`src/net/work_connection.cpp`（flush 单 BATCH、BadToken 回收）、`src/app/engine.cpp`（重连与关闭码）、`testfiles/scheduler_eval.cpp`、`tools/scheduler_report.py`。
- zzwdsj：`wiki/Drawing-Algorithm.md`、`wiki/Architecture.md`、`internal/pb/sched.go`（`buildRegions`、`desiredFGTokens`、`choose`、`chooseScout`、`readyNearby`、`ObserveSonar`、`Step`）、`internal/pb/client.go`（`runOnce`、`pump`、`onTick`、`Stats`）、`internal/pb/board.go`（`Belief`、热力图）、`internal/pb/policy.go`、`internal/pb/place.go`、`internal/pb/sizing.go`。
- concertb：`README.md`、`docs/design.md`、`pb/runner.py`（`_build_route`、`_enter_guard`、`_pick_suspect`、乐观冷却）、`pb/tiling.py`、`pb/place.py`、`pb/conn.py`。
- Kaumkly：`README.md`、`docs/Todo.md`、`docs/api.md`、`server/src/infra/paintboard/{ws-actor,write-pool,ws-rate-limiter,ws-reconnect,ws-response-tracker}.ts`。
- zhwapp：`zhlspaintboard.py`（2.2 KB）。


---

## 6. 参考策略同口径实测（2026-12-20，3 seeds 聚合，v3 数据）

把两个完整 2027 参考实现的调度策略与新增的 `chaos-guard`（v1）/`chaos-guard-p02`（P0-2）/`chaos-guard-v3`（动态软区域+尾部匹配）放进 `scheduler-eval`（同一客户端栈、同一模拟服务端、同 seed、同 32×24 目标与 16/20/4 槽位），与 `newsch1122` / `classic` / 线性轮询基线 `naive` 同场对比。`zhwapp`（2024 旧 HTTP 脚本）与 `Kaumkly`（2026 线格式、调度未实现）不参与。

数据版本：`docs/scheduler-eval/v1/` 保留 2026-12-19 的 7 策略基线（不覆盖）；`v2/` 为 8 策略（P0-2）快照；`v3/` 为本次 9 策略快照（新增 `chaos-guard-v3`）。`scheduler_leaderboard.py --history-dir docs/scheduler-eval` 会把每个版本输出为一栏（版本记录）。

移植边界：
- `ref-py`（concertb）：单池、蛇形切片首遍、密铺声呐巡检、`suspects` 96 格内最近优先修复、附近未冷却则等；未移植乐观冷却、往返蛇形、公共流观察、guard↔paint 大回退。
- `ref-go`（zzwdsj，仅主干）：单池、Hilbert 序切片、全局最近修复（对应其层内 `base+distance` 拍卖）、巡逻侦察；未移植分层/视觉权重/前后景交接/协防/选址搬迁/尺寸自适应。
- `full-go`（zzwdsj，完整调度层）：按 `internal/pb/sched.go` 的 Engine 逐条移植——双层目标（前景 Hilbert，背景按到前景的 8 邻距离成环 + block 轮转）、六线 k-means 工作区 + `rebuildAid` 级联协防（深度 ≤3、每区 ≤2、预算 n/3）、瓦片权重 `w=n+2×描边` + `damaged = 错误≥3 且 ≥20%` + `VisualScore = 完成比例 − 受损权重占比`、Belief/`attempted`/duty 衰减、`desiredFGTokens` 0.9→1 前后景交接、受损瓦片权重降序 + `c0+k·d` 拍卖、scout/survey 分支。固定离线目标适配：以 known 众数色作背景、无公共流时用声呐密铺中心巡逻替代观测、`c0/10` 节流重算；caption/选址/尺寸自适应属 Bot 层未迁移。
- `chaos-guard`（v1）：单池、不预分区；初始/恢复所有槽位按最近未完成/不合法像素重画，第一遍后全部转 sonar+repair（最近 `suspects` 优先，否则静态声呐密铺中心巡逻）；30s 新鲜窗口估算合法像素率，`<60%` 回全铺满、`>65%` 回守卫。
- `chaos-guard-p02`（v2，P0-2）：在 v1 上换成 zzwdsj 的 Belief（`color,tick`，只接受 `tick>=belTick`，OK 乐观写入）+ `attempted`（仅 OK）+ duty（2min 半衰、`bad>=5s` 且 `good<0.5*bad` 判丢，`c0` 等效秒缩放）。阈值合法率由 Belief + 新鲜度重建（unknown/过期/错色算不合法）；`lost_count_` 已计算但尚未接入修复优先级。
- `chaos-guard-v3`（v3，软区域+尾匹配）：在 v2 上把全铺满/恢复选点改为动态软区域（每 `c0/5≈0.2s` 等效按各 token 当前位置重算全图 Voronoi 归属 `owner`，本区代价 `d`、跨区 `d+4+d/5`，跨区上限 S/周期仅作安全阀）与尾部匹配（剩余非 pending 候选 ≤2×槽位时按距离升序全局贪心匹配）；守卫 `step_guard` 仍未改。
- `naive`：行序全局队列按 RoundRobin 语义分槽、正确冷却检查；无修复、无声呐。

综合指数（**维护导向**：fill 10% / attack 65% / burst 25%；**归一化 v2：反对数稳健 Z**；每 seed 独立归一化后取均值，± 为 95% CI）：

| 排名 | 调度器 | 综合 | 首遍铺满 | 持续抗扰 | 突发恢复 |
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

> 版本归档：v1 基线（7 策略）ref-py 63.6 / full-go 61.8 / ref-go 61.7 / chaos-guard 58.6 / newsch1122 15.1 / classic 7.0 / naive 1.8；v2（8 策略，加 p02）ref-py 61.7 / ref-go 60.8 / full-go 60.8 / chaos-guard 59.9 / chaos-guard-p02 59.6 / newsch1122 15.6 / classic 7.1 / naive 1.8。**组内 median/MAD 随候选集变化，v1/v2/v3 绝对分不能直接当性能变化**，跨版本看原始指标。

### v3 评估：动态软区域 + 尾部匹配（chaos-guard-p02 vs chaos-guard-v3，同批 v3 3 seeds）

| 指标 | chaos-guard-p02 (v2) | chaos-guard-v3 |
|---|---:|---:|
| fill 铺满 / t50 / t90 | 53.94s / 25.3s / 47.9s | 53.92s / 25.3s / 47.9s |
| fill hop / 吞吐 | 1.31 / 14.24 ops/s | 1.31 / 14.24 ops/s |
| attack 首遍 | 22.8s | 22.8s |
| attack 修复均值 / p95 / n | 4.48s / 16.8s / 515 | 4.19s / 16.2s / 521 |
| attack 末端脏像素 / 均值 | 51 / 44.0 | 49 / 42.7 |
| attack 空转 / hop | 38.5% / 4.01 | 38.0% / 4.04 |
| burst 恢复均值 / 最大 / 未恢复 | 9.3s / 10.9s / 1 | 7.9s / 9.0s / 1 |
| 综合指数（v3 榜单） | 57.4 ± 2.9 | 60.9 ± 2.1 |

- **默认场景与 v2 基本等价**（方向略好但主要在 CI/时序抖动内）：32×24 上纯最近贪心已到 hop≈1.31，软区域在均匀铺满时惩罚不生效（`CHAOS_STEAL_BASE`/`PCT` 0~8/0~50% 在无预算限制下结果完全一致），尾部匹配只处理最后 ≤2S 像素。
- **高覆盖 cr90（3 seeds）同档**：v2 vs v3 = ok/s 33.75 vs 33.74、hop 1.83 vs 1.85、dirty_end 465 vs 471、dirty_avg 415.4 vs 412.5、repair_n 2008 vs 2011、p95 29.6s vs 27.9s。
- **大画布抽测（64×48 / 40 paint 槽 / fill 单 seed）**：88.90s hop 1.52 vs 88.58s hop 1.52。
- **实现坑**：最初把每归属周期的跨区上限设为 `S/4`，导致本区最近像素已被 `pending` 占用时被迫等待/绕路，fill 降到 55.1s、hop 1.50；改为 `S`（仅安全阀）后恢复中性。`chaos-guard-v3` 的定位是给后续修复优先级/巡检配额（P1-1/P1-3）提供区域与尾部匹配骨架，而非当前指标的直接提分项。

### P0-2 评估（chaos-guard v1 vs chaos-guard-p02，同批 v2 3 seeds）

| 指标 | chaos-guard (v1) | chaos-guard-p02 |
|---|---:|---:|
| fill 铺满 / t50 / t90 | 53.9s / 25.3s / 47.9s | 53.9s / 25.3s / 47.9s |
| fill hop / 吞吐 / 空转 | 1.31 / 14.2 ops/s / 0% | 1.31 / 14.2 ops/s / 0% |
| attack 首遍 | 22.8s | 22.8s |
| attack 修复均值 / p95 / n | 4.2s / 16.4s / 514 | 4.3s / 16.9s / 524 |
| attack 末端脏像素 / 均值 | 52 / 42.4 | 45 / 41.8 |
| attack 空转 / hop | 38.1% / 3.99 | 37.1% / 4.02 |
| burst 修复 p95 / 恢复均值 / 未恢复 | 7.5s / 8.9s / 1 | 7.0s / 10.1s / 1 |
| 综合指数 | 59.9 ± 2.3 | 59.6 ± 2.0 |

- **结论：默认三场景综合分中性**（差距在 CI 内），首遍完全一致；末端脏像素略好（52→45）、空转略低，但 p95/burst 均值略差。P0-2 不是提分点，而是把状态语义改成闭环：接受单调 tick 观测、OK 乐观确认、`attempted` 只记成功落笔、按 duty 判 sustained lost，为后续瓦片权重/巡检配额/修复优先级提供依据。
- **阈值必须保留新鲜度**：实现期间先试了纯 Belief 合法率（不判过期），在 `--corrupt-rate 90` 下已覆盖但未被再次观测的像素仍被当成正确，合法率虚高、60% 恢复阈值永远不触发。最终版本将 `legal_ratio_` 定义为 **Belief 正确且 `belTick` 在 30s 新鲜窗口内**，即保留新鲜度；`unknown/过期/错色` 均不合法。高覆盖压力下（cr90，3 seeds）v1/p02 均正常触发恢复分支，吞吐 33.4→33.8、末端脏像素 478→472、p95 28.4→30.7s，基本同档。
- `CHAOS_DEBUG=1` 单 seed（cr90）切换日志：v1 `enter guard legal=100% → RECOVER legal=59.9% → GUARD legal=65.1%`；p02 同样触发并额外输出 `lost=8/20`。
- 复现：`./scheduler-eval --scheduler chaos-guard-p02 --scenarios attack --corrupt-rate 90 --attack-ms 60000 --seed 20261217`；全量数据在 `docs/scheduler-eval/v2/`。

结论与注意：
1. **差距首先来自“单池动态 + 全槽位参与”而不是路径**：两个参考策略把 16+20+4 共 40 个槽位都用于首遍与守卫，attack 场景首遍 20.9–21.2s（本仓库固定角色 newsch1122 为 51.8s），之后所有槽位可同时修复，末端脏像素 40–50（newsch1122 302）。`chaos-guard` 同样单池，因此远强于 `newsch1122`；但它没有瓦片权重/协防/视觉评分，attack p95 约 16–17s，弱于 full-go 的 9s。
2. **full-go 证明的 zzwdsj 特性与代价**：full-go 的 attack p95 8.9–9.0s、脏像素均值 37 全场最好，但 fill 65s（首遍前景→背景交接长尾 + 工作区切换）拖累综合；维护场景权重下它 attack 第一、综合与 ref 系列同档。要把 Hilbert/搬迁/尺寸自适应的收益测出来，需要 >32×24 的目标（当前板最大曼哈顿距离 54 < 其 max_jump 96）。
3. **chaos-guard 当前定位**：v1/v2/v3 位于 ref 系列与 full-go 附近（v3 榜单 chaos-guard 61.0、v3 60.9、p02 57.4，CI 重叠；原始指标几乎相同）；提升方向按 `reference.md` 是 P1-1 瓦片权重维护优先级、P1-3 全局最旧声呐中心巡检配额、把 `lost_count_` 接入修复排序；P0-1 生产单池（NewSch1122 接入）是实际客户端的最大收益项。
4. **版本留档规则**：每个版本一个 `docs/scheduler-eval/<version>/` 目录；新增改进开新目录并重跑全部参评策略（同 seeds）。当前 v3 目录保留 `chaos-guard`（v1）、`chaos-guard-p02`（v2）、`chaos-guard-v3`（v3），排行榜「版本记录」一栏展示每版本每人综合分。

## 7. 硬配置高区分度测试（2026-12-22，48×36，7 seeds，5 场景含 collapse 120s）

默认 32×24 套件（§6）前 5 名在 1.3 分内、95% CI 互相重叠；为得到可区分且稳健的信号新增独立硬配置套件（`--preset hard`，数据 `docs/scheduler-eval/hard/`）：

- 配置：48×36（2.25× 像素）、常规槽位 24/32/8（attack 池 64）、持续覆盖 25 px/s / 60 s、事件窗口 70 s / 周期 15 s、burst 30 px、**hotspot**（每 15 s 随机覆盖 10×10 局部方块）、**collapse**（重创恢复：开局一次性静默覆盖 45% known 像素、槽位 8/8/4、独立 120 s 窗口）；`wipe` 可单独使用但未入主榜。
- 主场景假设：真实主要情况是**大面积、均匀、持续覆盖**（`attack`），权重以 attack 为主；`collapse`/`hotspot` 为低频异常形态保留小权重风控，`burst` 为周期性均匀小规模爆发。
- 权重（`--suite hard`）：**fill 10% + attack 35% + hotspot 20% + collapse 20% + burst 15%**；场景内仍用反对数稳健 Z（v2）；collapse 维度：恢复率 2.4 / 恢复时长 1.4（乘覆盖因子）/ 恢复上限 0.6 / 未恢复 1.2 / 重创脏像素均值 1.2，通用维度吞吐 0.4 / 冷却 0.1 / 空转 0.2 / 局部性 0.2。
- 顺带修正：`scheduler_report.py` 聚合恢复/修复延迟时只统计事件确实发生（`burst_n>0` / `repair_n>0`）的 run，避免失败的 0 值把均值拉低、让“失败反而更快”。
- 3 seeds × 9 策略结果：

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

- collapse 原始指标（7 seeds 均值）：v1 57.4 s / p02 57.1 s / v3 58.1 s（dirty_avg 160–162）< ref-py 63.3 s < ref-go 65.5 s < full-go 76.8 s（dirty_avg 202.7）；6 家可恢复策略 7/7 全部完成。
- 稳健性：7 seeds top5 平均 CI 1.44、top5 内部 CI 非重叠 0/10（1.3 分差仍可被单 seed 波动覆盖）；top5 与 full-go 完全分开（top6 平均 CI 1.48、非重叠 5/15）。bootstrap #1 ref-go 62% / ref-py 28% / v3 5% / v1 2% / p02 2%，top3 ref-go 99% / ref-py 91% / v1 53%；留一场景 top1 4/5 为 ref-go（去 attack→ref-py）。
- 排序含义：ref-go 三项第一（attack 65.7 / hotspot 74.5 / burst 64.7），ref-py fill 第一（67.2）；chaos 三代靠 collapse 74.1–74.3 守住中游但 fill/attack 落后，三兄弟仅差 0.5 属同档；full-go attack 74.5 并列第一、fill 27.4 / hotspot 38.4 / collapse 46.1 仍第 6；#5→#6 差 11.0。
- 注意：`attack` 25 px/s / 60 s 在 48×36 上累计破坏约 1500 px（≈0.87 画布），稳态脏像素约 10%；若“大面积”指并发脏像素比例更高（如 40–60 px/s），需调整 `--corrupt-rate` 并重跑。复现：`python3 tools/run_hard_suite.py --jobs 4`（约 4.5 分钟）。

### 7.1 v4：守卫 suspect 修复接入软区域（2026-12-22，10 策略 × 7 seeds）

诊断：v3 的动态软区域只覆盖 `step_fill`（首遍）与 `step_recover`（阈值恢复），守卫 `step_guard` 仍是 v1 的
「每槽纯最近 suspect」，而 **attack 场景 35% 权重正落在这条未优化的守卫路径上**。7 seeds 归因排除了
「卡冷却」这一猜测——守卫窗口内 ops 数 v3 与 ref 几乎相同（1568 vs 1582）、`cooling = 0`，真正差异是
**移动代价**（守卫 hop 5.65 vs ref-py 5.15；首遍 v3 hop 1.32 vs ref-py 1.00 使 token 落点更分散，进一步放大守卫跳距）。

`chaos-guard-v4`（别名 `chaosGuard-v4` / `chaosguard-v4` / `chaosGuardV4` / `chaos-guard-guardsoft`）把守卫
suspect 修复选点也接入软区域代价（本区 `d` / 跨区 `d+4+d/5`），复用 `soft_select_and_submit`（`use_tail=false`），
`fill`/`recover` 路径与 v3 逐位一致；`CHAOS_GUARD_SOFT=1/0` 可在任意 chaos 变体强制开/关。数据 `docs/scheduler-eval/hard-v4/`：

| 排名 | 调度器 | 综合 ±95%CI | fill | attack | hotspot | collapse | burst |
|---|---|---:|---:|---:|---:|---:|---:|
| 1 | **chaos-guard-v4** | **68.9 ± 0.8** | 60.2 | **67.7** | 72.0 | 73.1 | **71.4** |
| 2 | chaos-guard-v3 | 65.3 ± 1.2 | 60.2 | 59.1 | 71.0 | 71.3 | 69.6 |
| 3 | chaos-guard (v1) | 65.2 ± 1.3 | 60.0 | 63.4 | 73.2 | 71.4 | 57.3 |
| 4 | ref-go | 64.7 ± 1.7 | 66.4 | 60.4 | 74.2 | 60.3 | 65.4 |
| 5 | chaos-guard-p02 | 64.0 ± 0.8 | 60.0 | 59.9 | 71.8 | 71.1 | 58.0 |
| 6 | ref-py | 63.1 ± 2.0 | 68.1 | 55.4 | 72.9 | 63.1 | 62.5 |
| 7 | full-go | 50.6 ± 1.2 | 27.9 | 72.8 | 36.5 | 42.1 | 54.0 |
| 8 | newsch1122 | 1.8 ± 0.0 | 67.6 | 7.9 | 0.2 | 0.3 | 1.1 |
| 9 | classic | 0.8 ± 0.0 | 45.0 | 1.7 | 0.2 | 0.1 | 1.1 |
| 10 | naive | 0.2 ± 0.0 | 1.2 | 0.1 | 0.2 | 0.1 | 0.9 |

- 稳健性：v4 单次范围 67.0–70.5，与第 2 名 v3（63.2–68.6）区间几乎不重叠；bootstrap（3000 次）**#1 = v4 100%**，
  top3 v4 100% / v3 88% / v1 76% / ref-go 31%；**留一场景 top1 5/5 全部为 v4**（此前 v3 口径为 4/5 ref-go）。
- 原始指标（与归一化无关）：attack repair_mean **7351** / p95 **21165** / dirty_avg **165.4**，优于 ref-go 7851 / 23929 / 177.3
  与 ref-py 8221 / 25557 / 185.9——**首个在 attack 原始修复延迟上低于 ref 系的 chaos 变体**；burst 恢复均值 7908（v3 8887、ref-go 9211）；
  collapse 恢复 55.6 s（v3 57.3、ref-py 63.7、ref-go 65.1）；`fill`（81306→81318）与 `collapse` dirty（160.3→160.1）逐位不变，符合「只改守卫分支」的设计。
- ⚠️ **跨目录不可直接比综合分**：ref-go 在 `hard/`（9 策略）是 67.3 #1、在 `hard-v4/`（10 策略）是 64.7 #4，
  这是反对数稳健 Z 以组内中位数为中心的相对效应（加入更强的 v4 后中位数与 MAD 尺度上移），**不是 ref-go 变差**——
  其 attack repair_mean 7851 / dirty_avg 177.3 与 `hard/` 归档的 7577 / 176.7 属同一水平。跨版本比较请用原始指标。
- 遗留：v4 的 fill hop 仍是 1.32（ref-py 1.00），fill 60.2 vs ref-py 68.1 仍是短板；「fill 区域内连续遍历」方案先前因
  collapse 51.3→59.7 s 回退，需用「保留 Voronoi 归属 + 区域内 Hilbert 序」规避，尚未验证。`lost_count_`（P1-1）与守卫巡逻配额（P1-3）仍未接入。
