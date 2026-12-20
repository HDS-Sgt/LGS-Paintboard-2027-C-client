# 可参考项目清单（本地现状 + 2026/2027 参考项目通读）

> 整理日期：2026-12-20。来源：本地源码/文档 + GitHub/GitCode/AtomGit 仓库源码 + 洛谷专栏。
> 标记：**[源码核实]** = 本轮拉取 raw 源码逐函数核对；**[README]** = 仅来自 README/专栏；**[部分核实]** = 源码未完整读取。
> 本文件是本轮通读的最新汇总；早期 `refer/` 三份文档为分项目详版，其中成绩数据已陈旧（见 §6）。

---

## 1. 本地现状基线

- **生产调度**：`NewSch1122`（默认，矩形分块 + 块内蛇形 + 菱形密铺声呐 + 固定 16/20/4 分组，`src/scheduler/new_sch1122.cpp`）、`ClassicScheduler`（基线）、`RoundRobinScheduler`（测试用）。
- **测评 7 策略**（均在 `testfiles/scheduler_eval.cpp`，不接生产 Engine/CLI）：`classic` / `newsch1122` / `ref-py` / `ref-go` / `full-go` / `chaos-guard` / `naive`。
- **当前榜单**（3 seeds，32×24，槽位 16/20/4，维护导向 fill 10% / attack 65% / burst 25%，归一化 v2）：

  | 排名 | 调度器 | 综合 ±95%CI | fill | attack | burst |
  |---|---|---:|---:|---:|---:|
  | 1 | ref-py | 63.6 ± 2.4 | 66.6 | 67.7 | 52.0 |
  | 2 | full-go | 61.8 ± 0.7 | 34.9 | 71.9 | 46.3 |
  | 3 | ref-go | 61.7 ± 2.1 | 63.8 | 65.6 | 51.0 |
  | 4 | chaosGuard | 58.6 ± 1.3 | 60.2 | 64.1 | 43.7 |
  | 5 | newsch1122 | 15.1 ± 0.1 | 66.4 | 12.6 | 1.2 |
  | 6 | classic | 7.0 ± 0.3 | 47.0 | 3.1 | 1.2 |
  | 7 | naive | 1.8 | 15.1 | 0.1 | 1.0 |

- **核心差距根源**：单池全槽位参与 vs 本地固定三组；attack 末端脏像素 41–52（参考）vs 303（newsch1122）。
- **差距 D1–D8 / 指标 E01–E30**：见 `docs/scheduler-benchmark.md` §3/§4。
- 归一化 v2（反对数稳健 Z）、权重常量固化在 `tools/scheduler_report.py` / `scheduler_leaderboard.py`；组内 median/MAD 随候选集变化，跨版本比较只看原始指标。

---

## 2. 参考项目清单（按落地优先级）

| 优先级 | 机制 | 来源（源码证据） | 本地落点 / 对应差距 |
|---|---|---|---|
| **P0-1** | 单池动态 + 全槽位参与 | concertb `_assign_slices` / `_pick_suspect`；zzwdsj `choose` | `ref-*` 已移植；生产端仍固定分组 → D2（最大差距） |
| **P0-2** | 闭环状态 `Belief + attempted + duty` | zzwdsj `board.go` `applyObs`（只接受 tick≥belTick 的观测，防公共流回退）、`pxLost` | `full-go` 已整体移植；生产端只有 `Plan.done` → D1 |
| **P0-3** | 外部热度且排除自身贡献 | zzwdsj `bumpHeat`（只记非己方改动、EMA 回退速度、5min 半衰）；TLEWA 提案同思路 | **认知修正**：`refer/` 文档列为"仍缺证据"，实际 zzwdsj 已开源实现 → D1/E13 |
| **P0-4** | 发送合规（拆包/限速/Token 租约） | huanhuan `_send_packet_batch`（32KB + 128 包/s）；Mengzi `token_lease.rs`（RAII） | 本地 `flush` 一次发全部、不切分 → D5 |
| P1-1 | 视觉分 + 分层交接 | zzwdsj `desiredFGTokens`（handoff=0.9、minFg=n/10）、`repairDamaged` | `full-go` 已移植，attack 分 71.9 全场最高 → D7 |
| P1-2 | 协防拍卖链 | zzwdsj `rebuildAid`（深度≤3、每区≤2、预算 n/3、级联补洞）、`chooseLayer` 按 `c0+k·d` | 仅 `full-go` 测评有 → D3 |
| P1-3 | 密铺巡检 + 乐观冷却 | concertb `build_sonar_route`（格基 `e1=(R+1,R)`、`e2=(−R,R+1)`，面积/13）、往返蛇形、发送即推进 ready + COOLING 回滚 | `ref-py` 未移植乐观冷却；本地声呐几何同级但节奏 50ms 轮询 → D8 |
| P1-4 | 任务租约 + 完成确认 | motaki `jobs.ts`（uuid + 20s timeLimit + IP 绑定 + 超时回收）、`Promise.any` 等绘板证据才认完成 | 本地无；强一致闭环的极端参照 → D1 |
| P2-1 | 时钟校准 | zzwdsj `client.go`（32 样本取**最小值**再减 100ms 余量，刻意滞后避免 COOLING）；concertb `clock_off = server_time − now` | 本地 RULES `server_time` 解析未用 → D6 |
| P2-2 | 指数衰减热力惩罚 + Canny 边缘 | Mengzi `calculate_heat_score`（λ=0.007、10min 过期）、`base_priority × 1/(1+heat×s)` | 本地无 → D1/E13 |
| 工程 | Master-Worker 全局同步 | Mengzi `master.rs` / `worker.rs`（Unix Socket 分发、BatchUpdate Fast Path 直写） | 旧 HTTP API，架构可借、协议不可借 |

---

## 3. 各项目源码级细节

### 3.1 zzwdsj/LGS-Paintboard-2027-GPT-plan（Go，2027）[源码核实]

- **分片**：`buildRegions`（L240）瓦片 `tile=max(4,ceil(span/10))`、每轴≤10 块；`partitionLines`（L341）六线圆上种子聚类；背景按环序每 128 像素一块轮转（`bgBlock=128`）。
- **视觉分**：`refreshDamageAt`（L526）`score=(totalPx−missing)/totalPx − damagedW/totalW`；`regionDamaged`（L512）需 `bad≥3` 且 `bad×100≥n×20`；damage 只统计"画过又错"（attempted）。
- **交接**：`desiredFGTokens`（L1282）`frac=(p−0.9)/0.1`、`fg=n−round(frac×(n−minFg))`、`minFg=max(n/10,1)`；被覆盖时分数下降自动拉回。
- **协防**：常量 `aidMaxDepth=3`、`aidPerRegion=2`、`dutyHalfLife=2min`、`dutyLoseRatio=0.5`、`dutyMinBad=5s`；`rebuildAid`（L687）预算 `n/3`，两阶段（先每区 1 helper，再级联补洞）。
- **时钟**：`client.go` L703-724 取 32 个 `brush.t−sendUs` 样本的**最小值**减 100ms 作 `clockOff`。
- **热力/选址**：`board.go` `heatTile=20`、5min 半衰、饱和 400、`bumpHeat` 只记外来改动并算回退 EMA；`place.go` `keyGrid=12`、加权风险选址。
- **尺寸**：`sizing.go` 实为**离散阶梯表**（0→56、60→64、…、2800→200，上限 200px），与 wiki 的闭式平方根公式**不一致**，以源码为准。

### 3.2 concertb/lgs-paintboard-2027-py（Python，2027）[源码核实]

- README 明确其参考实现就是本仓库 `HDS-Sgt/...C-client`，称"策略层面一致，差别在工程"。
- **首遍**：`_build_route`（L159）箱内蛇形、相邻 d=1；`_next_record`（L283）到端点反向省回程。
- **巡检**：`tiling.py` `build_sonar_route`（L32）格基密铺（面积/13），沿格基蛇形（相邻 d=5），漏覆盖补射；R=2、120×120 时 1180 笔覆盖 14400 px。
- **suspects**：`_note`（L127）声呐/公共流不符入集合；`_pick_suspect`（L301）`>512` 退回扫带、最近优先、`max_jump=96` 超距放弃；guard 90s 且 suspects>`max(512,total/4)` 回全量重绘。
- **乐观冷却**：`_on_rules`（L188）`clock_off=server_time_us−now`；run（L346）发送即推进 `brush=(idx,now)` 与 `ready=bt+c0+k·d`，不等 TICK；`_on_tick`（L204）COOLING 回滚画笔。
- **双连接**：work `public=0` + obs `public=1&since=V`，公共流不拖累 TICK。
- **实测**（2026-11-24 测试服 64 token）：首遍 120×120 = 2400 px/min；巡检一轮 36.5s（等效 24k px/min）；10×10 破坏同轮发现（≤36.5s）、~9s 补完；CPU 2–3%、~70MB。

### 3.3 huanhuan0812/paintboard（Python，2026，python 分支）[源码核实]

- 协议 `0xFE` 绘制 / `0xFF` 回执 / `0xFA` 他人绘画事件，旧协议，与 2027 不兼容。
- 可抄：`populate_task_queue_interleaved`（L769）`(x+y)%num_tokens` 交错分配；`MaintainerClient.maintainer`（L723）监听他人落笔事件做增量修复；`_send_packet_batch`（L435）32KB 分包 + `SEND_INTERVAL=1/128` 限速；跳过已正确像素。
- **坑**：冷却写死 `4.0s`、不读 RULES 的 c0/k、不考虑移动距离；交错分配破坏局部性；`sleep(10)` 粗暴退避；账号凭据硬编码在源码（L31）。

### 3.4 ouuan/luogu-motaki + -server（历史 2021）[源码核实]

- **租约**：`jobs.ts` `createJob`（L114）`uuid` + `timeLimit=now+20s` + IP 绑定 + 超时回收；`newJob.ts` 先查 `blockedUntil`，AVL `max()` 取优先级最高节点。
- **完成确认**：`internalReport`（L54）校验 uuid/IP/重复；`Promise.any([绘板观察到目标色, 30s→unverified])`，最长 30s 返回。
- **优先级**：`board.ts` AVL 按 10min 内绘制次数 `cnt` 升序（最久没画的优先），random 打破平局。
- **封禁**：`user.ts` failRate>0.5 +10s、unverifiedRate>0.4 +30s、errorRate>0.3 +60s，上限 100s。
- 中心化服务端模型；本仓库是客户端直连，只借"认领+超时释放+防重复+独立验证"思想，不照搬架构。

### 3.5 Mengzi-No-1-.../LGS-Paintboard-Helper（Rust，develop 分支）[源码核实]

- **Master-Worker**：`master.rs`（L68）单 Master 经 BoardSyncManager 同步、30s 心跳/90s 剔除；`worker.rs`（L278）BatchUpdate 走 Fast Path 直写 LocalBoard。
- **热力惩罚**：`local_board.rs` `calculate_heat_score`（L290）指数衰减 `S=S·exp(−λ·Δt)`、`λ=0.007`、10min 过期；`multi_token_service.rs`（L353）`final=base_priority × 1/(1+heat×s)`，base 含棋盘+随机+Canny 边缘。
- **Token 租约**：`token_lease.rs` RAII `TokenLease`，`Drop` 时 `release(index, success)`。
- **不一致**：README 写的惩罚是**减法**、源码是**乘法**，以源码为准。

---

## 4. 明确排除

| 项目 | 原因 |
|---|---|
| `zhwapp/ZH-LSPaintboard` | 2024 旧 HTTP API，逐像素 + sleep(30)，无调度 |
| `Kaumkly/LGS-2027-MzNo1` | 名 2027，实为 2026 线格式，调度 Phase 2–6 未实现 |
| `memset0/luogu-paint-automaton` | Python 45★，2019 归档，Cookie + 逐点重试 |
| `Mr-Python-in-China/luogu-paintboard-bot` | TypeScript 1★，2023 镜像源绘图，无 2027 调度 |
| `weiyi8910/...` 等 Rust 工具 | 图片→像素批量工具，非调度器 |
| `longzhuge/dongrihuiban` | GitCode/AtomGit Web 控制台封装，非独立调度算法 |
| `HDS-Sgt/LGS-Paintboard-2027-C-client` | **即本仓库**，不是外部参考 |

---

## 5. 共通机制与仍缺证据

**多仓库共通**（不约而同）：`c0+k·d` 冷却模型、局部性路线（Hilbert / 蛇形 / 棋盘）、边缘轮廓加权、热力驱动选址或惩罚、声呐买视野、待确认队列 + 超时回收、跳过已正确像素自愈。

**公开实现中相对独有**：视觉分前后景交接 + 区域加权损伤 + 协防拍卖链（zzwdsj）；密铺格基 + 乐观冷却 + 往返蛇形（concertb）；任务租约 + 服务端独立验证（motaki）；Master-Worker + 指数衰减热力 + RAII TokenLease（Mengzi）。

**仍缺证据**：
- 2026 年实际运行过的自动修复算法（非提案）。
- 占地优先级与 Token 负载均衡的定量实现。
- 热度统计在 2027 迷雾（10min 延迟公共流 + 瞬时声呐）下的正确差值建模。

---

## 6. 数据陈旧提醒

- `refer/code-references.md:94` 的成绩「ref-py 87.1 > ref-go 85.6 > newsch1122 45.6」是**旧评分口径**，当前 v2 榜单见本文 §1（63.6 / 61.7 / 15.1）。
- 组内 median/MAD 归一化随候选集变化；新增/删除调度器会改变所有人的绝对分，跨版本比较以原始指标为准。
