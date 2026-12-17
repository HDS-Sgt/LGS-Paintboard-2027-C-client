# 代码级参考（含核实证据）

核实方式：GitHub REST API 取仓库元数据 + `raw.githubusercontent.com` 取源码；时间 UTC。
核实时间：2026-12-17。

---

## 1. huanhuan0812/paintboard — 2026 独立对照样本

**元数据 [已核实]**：Python，0 star，1 commit，最后 push `2025-11-02`，未归档。
仓库只有 `paint.py` / `paint_2-rc3.py` / `paint_test.py` 三个文件。

**协议判定 [已核实]**（`paint.py` 头部常量）：
- `OP_S2C_PAINT_MSG = 0xFA`（他人绘画事件）
- `OP_S2C_PAINT_RESULT = 0xFF`（绘画结果回执）
- `OP_C2S_PAINT = 0xFE`（绘画操作）
与 2026 旧线格式吻合（无 2027 的槽位/BATCH/zstd/声呐）。

**可抄的机制 [已核实源码]**：

| 函数/类 | 机制 | 对本仓库的启发 |
|---|---|---|
| `populate_task_queue_interleaved` | `token_index = (x+y) % num_tokens` 交错分配像素，保证每 token 有活；`ignore_white` 跳白 | 对比我们矩形分块：交错更均衡但牺牲相邻性（hop↑），可作"负载均衡 vs 局部性"的极端对照 |
| `get_available_token_index` | 按 `last_used` 挑可用 token，冷却中则算 `cooldown_remaining` | 对应 `TokenPainter::ready_for`，但其写死 4s |
| `MultiTokenWorkerClient.worker` | 消费绘制队列；结果 `0xFF` 里 `paint_id/status` 对账，失败 `sleep(10)` | 结果状态码处理思路；我们有更严谨的 close-code 分级 |
| `MaintainerClient` + `maintainer` | 监听 `0xFA` 他人绘制事件入 `maintain_queue`；比对 `pixels_map` 目标色，不符则重画 | **事件驱动修复**：比我们纯声呐轮询多一路"他人落笔"触发源；2027 对应公共流 `PUBLIC`/声呐可做同样的 suspect 触发 |
| `_send_packet_batch` | 多笔二进制合并发送，`MAX_PACKET_SIZE=32KB` | 对应 `WorkConnection::flush`；其 32KB 拆包可作合规参考（我们用 1MiB 上限 + 不切分） |

**⚠️ 不要抄的部分 [已核实源码]**：
- 冷却写死 `4.0` 秒（`get_available_token_index` 与 `paint_pixel` 均为 `4.0`），与 2026 正式活动 30s 规则不符——它应是压测期配置。
- 维护失败用固定 `sleep(10)`，无指数退避/违规预算。

**结论**：最适合当作"2026 事件驱动维护 + 交错分配"的独立对照样本；修复触发链路值得抽象，冷却/退避不可取。

---

## 2. ouuan/luogu-motaki(+ -server) — 历史分布式任务系统

**元数据 [已核实]**：主仓库 Python/TS 混合（GitHub 未标注主语言），**24 star，已归档（archived=true），最后 push `2021-12-31`**。
> 注：外部材料写"2024-06-21 归档"与 API 不符；实际最后推送是 2021-12-31，归档状态为真。以 API 为准。

**配套仓库**：`ouuan/luogu-motaki-server`（TypeScript，pnpm），源码 `src/{newJob,finishJob,jobs,board,progress,count}.ts`。

**可抄的机制 [已核实 README + 源码文件名]**：

| 机制 | 证据 | 对本仓库的启发 |
|---|---|---|
| 任务租约 Lease | `POST /job/new` 返回 `uuid, x, y, color, timeLimit`(ms 截止) | 给 Plan/TickEvent 加"认领 + 截止时间"，避免无限期认领导致状态漂移 |
| 完成确认 | `POST /job/finish` 报 success/fail，服务端**校验画板实际颜色**才认账；虚假报告有封禁；确认最长 30s 返回 | 对应 D1 闭环状态：OK 不等于"真的画对了"，需要外部观测确认；我们 `done` 目前由 OK 置位 |
| 失败也要报告 | "无论成功失败都需报告（失败可能因冷却等），必须在 timeLimit 前" | 对应我们 COOLING 回退重排，但其有硬截止与违规预算 |
| 多 token + 多任务服务器 | 客户端配多个 token 与多个任务服务器，不同任务行有优先级 | 跨队调度的优先级模型；对我们是"多目标/多队列"的参考 |
| 10 分钟窗口统计 | `self`/`others` 区分本服务端与他人 token 数 | 对应 E13 脏像素时序、热度统计要排除自身贡献 |

**结论**：值得研究的是**租约 + 完成确认**架构，不是绘制协议（2021 历史协议）。它和我们"单连接 + 乐观冷却"是不同范式，适合作为"强一致闭环"的极端参照。

---

## 3. Mengzi-No-1-.../LGS-Paintboard-Helper — 工程封装（2026）

**元数据 [已核实]**：Rust，2 star，最后 push `2026-05-18`，未归档。README 来自搜索结果，源码未逐行核对 **[部分核实]**。

**机制**：
- Master-Worker：Master 经 WS 同步画板，Unix Socket 分发给 Worker；Master 单点全局同步。
- 时间衰减热力图像素惩罚：`P(i,j) = 基础 - (R(i,j)/max(ΣR, min)) × 惩罚系数`，R 为近 10 分钟绘制频率。
- Canny 边缘优先、CD 管理、指标每分钟更新。

**启发**：**热度惩罚**与 **全局同步单点** 是我们没有的；但 2026 旧 HTTP API，多连接/回退机制不适用于 2027。

---

## 4. longzhuge/dongrihuiban — 工程封装（低价值）

**元数据 [部分核实]**：在 **GitCode/AtomGit**（GitHub API 返回 Not Found），Python，2 commits。README 仅一句"基于 Python 的洛谷冬日绘板本地控制工具"。

**判断**：本地 Web 控制台封装（多账号/图片上传/日志/自动维护），非独立调度算法；源码在当前环境未完整读取，协议年份未核实。**仅供参考工程组织方式。**

---

## 5. 已排除（附核实）

| 项目 | 核实结果 |
|---|---|
| `memset0/luogu-paint-automaton` | Python，45 star，最后 push `2019-01-02`，已归档。Cookie + 逐点重试，旧协议 |
| `Mr-Python-in-China/luogu-paintboard-bot` | TypeScript，1 star，push `2023-12-15`。镜像源绘图工具，无 2027 调度 |
| `HDS-Sgt/LGS-Paintboard-2027-C-client` | C++，0 star，push `2026-11-23` —— **即本仓库**，不是外部参考 |

---

## 6. 两个 2027 核心（本仓库已移植主干）

- `zzwdsj/LGS-Paintboard-2027-GPT-plan`：Go，2 star，push `2026-12-05`，`sched.go` 约 55KB。
- `concertb/lgs-paintboard-2027-py`：Python，0 star，push `2026-11-24`，约 1.2k 行。

主干已在 `testfiles/scheduler_eval.cpp` 实现为 `--scheduler ref-go` / `ref-py`，同口径 3-seed 成绩见 `docs/scheduler-benchmark.md` §6（ref-py 87.1 > ref-go 85.6 > newsch1122 45.6）。要读细节直接看这两个源文件。
