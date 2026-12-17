# 可参考调度器与策略清单

> 整理日期：2026-12-17。来源：GitHub/GitCode/AtomGit 仓库源码 + 洛谷专栏。
> 标记约定：**[已核实]** = 本次用 GitHub API + raw 源码直接验证；**[部分核实]** = 仓库存在但源码未完整读取；**[未核实]** = 仅来自 README/专栏描述。
> 本目录只收录"有技术参考价值"的部分；政治性/组织性方案只抽象可复用的调度机制，不照搬提案。

## 一、代码级调度器（直接读源码）

| 项目 | 年份/协议 | 核实 | 参考价值 | 重点抄什么 |
|---|---|---|---|---|
| `zzwdsj/LGS-Paintboard-2027-GPT-plan` | 2027 | [已核实] | **核心** | Hilbert 分片、视觉分前后景交接、协防拍卖、Belief 状态 |
| `concertb/lgs-paintboard-2027-py` | 2027 | [已核实] | **核心** | 单池蛇形、密铺巡检、suspects 插队、乐观冷却 |
| `huanhuan0812/paintboard` | 2026 (0xFE/FF/FA) | [已核实] | 独立对照 | 交错分配、事件驱动维护、批量发送（**勿抄冷却**） |
| `ouuan/luogu-motaki` | 历史 2021 | [已核实] | 架构思路 | 任务租约 Lease、完成确认、多任务服务器优先级 |
| `Mengzi-No-1-.../LGS-Paintboard-Helper` | 2026 旧 API | [部分核实] | 工程模式 | Master-Worker、时间衰减热力图惩罚 |
| `longzhuge/dongrihuiban` | 未核实 | [部分核实] | 低 | Web 封装，非独立调度算法 |

详见 [`code-references.md`](code-references.md)。

## 二、策略级思路（抽象为调度机制）

2026 年公开资料中，**组织提案远多于实际算法**；且多为提案，不能断言已执行。只提取可抽象为调度模块的部分：

| 思路 | 来源 | 抽象出的机制 | 对应本仓库差距 |
|---|---|---|---|
| 区域分治 | 八校计划 | 每 token 集合负责独立子区域，责任/修复/统计局部化 | D2 资源分配 |
| Token 密度配额 | 联合协会 / 麦乐送 | 维护 px/token 密度统计，按面积“饱和”伸缩 | D2、E01 |
| 攻击热度动态权重 | 破坏计划 TLEWA | 外部像素变化热度衡量修复紧迫度，排除自身贡献 | D1 状态模型、E13 |
| 绘画/维护任务分离 | 麦乐送 | 首遍绘制与长期维护拆成独立队列 | D2、E08 |

详见 [`strategy-references.md`](strategy-references.md)。

## 三、与本仓库的关系（重要）

- `HDS-Sgt/LGS-Paintboard-2027-C-client` **就是本仓库**（GitHub API：C++，0★，push 2026-11-23）。外部材料把它列为"阅读优先级第 2"是误解——本仓库的生产者/优先队列/调度器分层正是待改进对象，不是外部参考。
- 真正值得比较的 **2027 调度器仍只有两个**（zzwdsj、concertb）；本仓库已在 `testfiles/scheduler_eval.cpp` 移植其主干为 `ref-go`/`ref-py`。
- 2026 实现均基于旧线格式（0xFE/0xFF/0xFA、固定冷却、实时全图），**没有槽位/距离冷却/声呐/迷雾**，只能借工程模式与并发结构，不能抄调度路径。

## 四、明确排除

| 项目 | 原因 |
|---|---|
| `zhwapp/ZH-LSPaintboard` | 2024 旧 HTTP API，逐像素 + sleep(30)，无调度 |
| `Kaumkly/LGS-2027-MzNo1` | 名 2027，实为 2026 线格式，调度 Phase 2–6 未实现 |
| `memset0/luogu-paint-automaton` | [已核实] Python 45★，2019 归档，Cookie + 逐点重试 |
| `Mr-Python-in-China/luogu-paintboard-bot` | [已核实] TypeScript 1★，2023 镜像源绘图，无 2027 调度 |
| `weiyi8910/LGS-Paintboard-Helper` 等 Rust 工具 | 图片→像素的批量工具，非调度器 |

## 五、阅读顺序建议

1. `concertb/lgs-paintboard-2027-py`（冷却与声呐修复闭环）
2. `zzwdsj/LGS-Paintboard-2027-GPT-plan`（状态模型与动态资源）
3. `huanhuan0812/paintboard`（2026 事件驱动维护对照）
4. `ouuan/luogu-motaki-server`（任务租约与确认，架构层）
5. 本目录 `strategy-references.md`（热度/密度/分治的机制抽象）

## 六、下一步缺口（尚无公开实现）

- 2026 年实际运行过的**自动修复**算法（非提案）
- **占地优先级**与 **Token 负载均衡**的定量实现
- 冲突检测（排除自身贡献的热度统计）在 2027 迷雾下的适配
