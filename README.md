# paintboard —— ikapb 2027 画板客户端

对接 **2027 协议**的 C++20 像素画板客户端：一条连接维护公共画面（`RULES` / `SNAPSHOT` / `PUBLIC`），另一条工作连接用多组 Paint Token 通过 `BATCH` 落笔、读取 `TICK` 里的实时声纳并自动补画。

> 第一次接手先读 [`docs/ONBOARDING.md`](docs/ONBOARDING.md)（10 分钟走完构建、分层和一个像素的数据流），再读 [`AGENTS.md`](AGENTS.md) 的不变量与踩坑表；换会话时看 [`HANDOFF.md`](HANDOFF.md)。
> 只想先跑通：看 [`QUICKSTART.md`](QUICKSTART.md)（构建 → 离线自检 → 假服务端 → 线上观察/绘画）。

- 公共流：`wss://<host>/ws?public=1`，维护当前画面与两层历史（`L1`/`L2`），断线用 `since` 续传。
- 工作流：`wss://<host>/ws?public=0`，绑定槽位、发送 `BATCH`、解析 `TICK`。
- 分层核心：`Board`（画面）/ `PaintQueue`（全局队列）/ `TokenPainter`（单 token 句柄）/ `WorkConnection`（工作连接）/ `IScheduler`（可替换调度策略）/ `Engine`（组装与生命周期）。
- 支持 PNG/JPG（`stb_image`）或 PPM 目标图、单像素 `--draw`、常驻 `--paint-loop`。
- 默认调度器 `chaos-guard-v4`（阈值恢复 + 动态软区域 + 尾部匹配，硬配置 10 策略 × 7 seeds 排名第 1），可用 `--scheduler` 切换 `newsch1122` / `classic` 等 10 个策略。

> 本项目只对接 2027 协议。协议权威来源是上游 [`Ikaleio/ikapb`](https://github.com/Ikaleio/ikapb) 的 `docs/protocol.md`；本仓库的 `ikapb_protocol.md` 是逐字节偏移表，`ikapb_impl_guide.md` 是实现手册。

## 调度器

### 默认调度器：`chaos-guard-v4`

不传 `--scheduler` 时默认使用 `chaos-guard-v4`（也可显式 `--scheduler chaos-guard-v4` / `chaosGuard-v4`）。
它由本仓库从 v1 迭代到 v4，是针对"持续覆盖 + 大面积破坏后恢复"的**单池阈值恢复**策略；在硬配置
（48×36，5 场景，`fill/attack/hotspot/collapse/burst` 权重 10/35/20/20/15）10 策略 × 7 seeds 评测中
综合 **68.9 ± 0.8，排名第 1**（bootstrap #1 = 100%，留一场景 top1 5/5）：

| 排名 | 调度器 | 综合 ±95%CI | fill | attack | hotspot | collapse | burst |
|---|---|---:|---:|---:|---:|---:|---:|
| 1 | **chaos-guard-v4**（默认） | **68.9 ± 0.8** | 60.2 | **67.7** | 72.0 | 73.1 | **71.4** |
| 2 | chaos-guard-v3 | 65.3 ± 1.2 | 60.2 | 59.1 | 71.0 | 71.3 | 69.6 |
| 3 | chaos-guard (v1) | 65.2 ± 1.3 | 60.0 | 63.4 | 73.2 | 71.4 | 57.3 |
| 4 | ref-go | 64.7 ± 1.7 | 66.4 | 60.4 | 74.2 | 60.3 | 65.4 |
| 5 | chaos-guard-p02 | 64.0 ± 0.8 | 60.0 | 59.9 | 71.8 | 71.1 | 58.0 |
| 6 | ref-py | 63.1 ± 2.0 | 68.1 | 55.4 | 72.9 | 63.1 | 62.5 |

原始指标（与归一化无关）上，v4 的 attack 修复延迟 **repair_mean 7351 ms / p95 21165 ms / dirty_avg 165.4**，
优于 ref-go（7851 / 23929 / 177.3）与 ref-py（8221 / 25557 / 185.9）；collapse 恢复 55.6 s（v3 57.3、ref-py 63.7、ref-go 65.1）；
burst 恢复均值 7908 ms（v3 8887、ref-go 9211）。完整数据与口径（含跨目录不可直接比综合分的说明）见
[`docs/scheduler-eval/hard-v4/README.md`](docs/scheduler-eval/hard-v4/README.md) 与 `scheduler_leaderboard_hard_v4.html`。

**工作方式**（单池：所有已绑定 token 不分 paint/repair/sonar 角色，统一参与调度）：

1. **铺满（fill）**：每个槽位负责离自己最近的未完成像素；第一遍完成后进入守卫。
2. **守卫（guard）**：优先修最近的 `suspects`（声呐/结果判定为已观测且颜色错误），没有 suspect 时轮流到声呐密铺中心
   巡逻取观测。v4 把 suspect 修复也接入软区域代价，且本区/跨区权重可调。
3. **恢复（RECOVER）**：p02 的 Belief/attempted/duty 状态模型按声呐实时估算合法像素率（30 s 新鲜窗口），
   低于 `K_ENTER`（默认 60%）时切回"全铺满"重画未完成/不合法像素，回到 `K_EXIT`（默认 65%）后再守卫。

v1 → v4 的四步演进：

- **v1 阈值恢复**：单池不预分区，合法率跌破 60% 自动回到全铺满，高于 65% 回守卫。
- **v2（p02）状态模型**：Belief(`color,tick`) 只接受 `tick >= belTick`、OK 结果乐观写入、`attempted` 只记成功落笔，
  `duty` 双向衰减判持续丢失（2 min 半衰、`bad ≥ 5 s`、`good < 0.5·bad`）；阈值合法率必须 Belief 正确**且新鲜**。
- **v3 动态软区域 + 尾部匹配**：每 `c0/5 ≈ 0.2 s` 按各槽位当前位置重算全图 Voronoi 归属；选点用软代价
  （本区 `d`，跨区 `d + 4 + d/5`，跨区预算 `S/周期` 仅作安全阀），既保留分区局部性，又允许抢别人的空闲像素；
  剩余候选 ≤ `tail_k`（默认 2）×槽位时按距离升序做全局贪心匹配收尾，降低收尾跳距。
- **v4 守卫也走软区域**：把 `step_guard` 的 suspect 修复从"每槽纯最近 suspect"接入同一套软区域选点
  （`fill`/`recover` 路径与 v3 逐位一致）。7 seeds A/B 下 attack 修复延迟再降 10–15%（7/7 seeds 全胜）。

调参环境变量（不设即默认）：`CHAOS_K`（进入恢复阈值，默认 0.60）、`CHAOS_EXIT`（退出恢复，默认 0.65）、
`CHAOS_FRESH_S`（新鲜窗口秒，默认 30）、`CHAOS_REGION_DIV`（区域重算周期 `c0/div`，默认 5）、
`CHAOS_STEAL_BASE` / `CHAOS_STEAL_PCT`（跨区软代价基数/百分比，默认 4 / 20）、`CHAOS_STEAL_BUDGET`（每周期跨区预算，默认槽位数）、
`CHAOS_TAIL_K`（尾部匹配阈值倍数，默认 2）、`CHAOS_GUARD_SOFT=0/1`（强制开关守卫软区域，v4 默认开）、
`CHAOS_GUARD_SOFT_BASE` / `CHAOS_GUARD_SOFT_PCT`（守卫软代价参数）、`CHAOS_DEBUG=1`（打印模式切换）。

使用注意：**单池**意味着 `tokens.json` 里三组 token 都会被当作画布绘制池使用，日志里的 `repair/sonar` 计数是 op 的 group
角标、不是角色分工；需要固定"绘制/修复/声纳"三组分工时请用 `--scheduler newsch1122` 或 `classic`。
v4 的首遍 hop 为 1.32（纯硬切片 ref-py 为 1.00、fill 得分 68.1 vs 60.2），它的优势在持续覆盖、攻击修复与 `collapse` 重创恢复。

### 其它内置调度器

`NewSch1122`：早期的分块维护策略（固定三组角色），现在显式 `--scheduler newsch1122` 选用：

| 组 | NewSch1122 的策略 |
|---|---|
| paint | 目标 bbox 切成近方形矩形块，块内逐行蛇形；`blocks <= slots` 时一块一个 paint token，否则每槽连续负责多块；`--paint-loop` 重刷也只重画本块。 |
| sonar | 菱形声纳按 `π=(R+1)+Ri` 的格密铺（每个中心覆盖 `2R²+2R+1` 个格），每个 sonar 槽负责连续块并蛇形扫；中心必须落在目标像素上，漏覆盖的 known 像素用自身中心补射。 |
| repair | 末尾 16 个 repair 槽保持自由，按全局 damaged/stale 扫描；其余 repair 槽绑定声纳中心分区（槽少时连续分块，槽多时多槽共享中心），按自己中心菱形覆盖区的最新声纳读数只修 damaged/stale 的 known 像素，不再无条件重画中心点。 |

`NewSch1122` 的 paint 每波预算会自动抬到块数（`max(round_cap, blocks)`），避免 `blocks > round_cap` 时只有最上面几行块被服务。设 `IKAPB_PAINT_LOG=1` 可打印 grid、块矩形、每槽首末像素、入队顺序和每轮计数。

`ClassicScheduler` 保留最早的「绘制 / 修复 / 声纳三组生产者 + 时间优先队列」，作为线上基线可通过 `--scheduler classic` 选用。
其余对照/移植调度器（`ref-py` / `ref-go` / `full-go` / `naive`）见下文[调度器策略测评](#调度器策略测评scheduler-eval)。

## 构建

需要 Linux / WSL（`websock.hpp` 使用 POSIX socket）、支持 C++20 的 g++、OpenSSL、libzstd 和 pthread。

仓库自带 `stb_image.h` 与 zstd 头文件，Linux 上直接链接系统的 `libzstd.so.1`：

```bash
make            # 生成 ./main
make test       # 只构建测试二进制，不自动运行
```

旧单文件实现保留在 `legacy/main_legacy.cpp`，只作历史对照，不参与构建。若系统装了 zstd 开发包，可把 `Makefile` 里的 `/lib/x86_64-linux-gnu/libzstd.so.1` 换成 `-lzstd`。

## 使用

```bash
# 纯公共流：打印 RULES，随后接收 SNAPSHOT / PUBLIC
./main

# 画一个像素，收到 1 次 OK 后退出，并导出声纳表
./main --draw 100,100,FF0000 --limit 1 --sonar-out /tmp/sonar.ppm

# 把图片刷到画布（默认调度器 chaos-guard-v4；偏移默认 0,0）
./main --image target_40.png --limit 1000

# 显式指定调度器：固定三组角色（矩形分块 paint + 密铺 sonar + 匀配 repair）
./main --scheduler newsch1122 --image target.png --offset 880,0 --paint-loop 1 --daemon

# 只绑定并打印第一帧 TICK，不落笔
./main --dry-run

# 本机 IPv4 到 Cloudflare 不通时，走已运行的本地代理
HTTPS_PROXY=http://127.0.0.1:7890 ./main --dry-run
```

常用参数（完整列表见 `./main --help`）：

| 参数 | 说明 |
|---|---|
| `--scheduler <name>` | `chaos-guard-v4`（默认）/ `newsch1122` / `classic` / `ref-py` / `ref-go` / `full-go` / `chaos-guard` / `chaos-guard-p02` / `chaos-guard-v3` / `naive` |
| `--token <uuid>` / `--token-paint <uuid>` | 绘制组 token，可重复；也可用 `IKAPB_TOKEN` |
| `--token-repair <uuid>` / `--token-sonar <uuid>` | 修复组 / 声纳组 token，可重复 |
| `--tokens <file.json>` | 从 JSON 读取三组 token，默认自动读 `./tokens.json` |
| `--draw x,y,RRGGBB` | 增加一个目标像素，可重复 |
| `--ppm <file>` / `--image <file>` | 用 PPM / PNG / JPG 作目标图 |
| `--offset x,y` | 目标图左上角偏移，默认 `0,0` |
| `--limit N` | 所有组累计收到 `OK` 的绘画数达到 N 后退出 |
| `--dry-run` | 只绑定并打印第一帧 TICK，不绘画 |
| `--paint-loop N` | 整图刷完后等 N 秒再刷一遍（0=关闭） |
| `--paint-ms N` / `--repair-ms N` / `--sonar-ms N` | 三组补货周期 |
| `--round-cap N` / `--queue-cap N` | 生产 / 队列上限 |
| `--repair-follow N` | 常驻声纳网格点的 repair 槽位数 |
| `--observe` | 同时跑一条 `public=1` 观察连接 |
| `--no-public` | 明确关闭 `public=1` 接收（优先于 `--observe`）；至少需要一个工作 token，不能与 `--board-out` 同用 |
| `--fake` | 连接本地独立 fake-server，默认 `127.0.0.1:18443` |
| `--fake-host <host>` / `--fake-port <port>` | fake-server 地址/端口 |
| `--fake-cert <file>` | 信任的 fake-server 证书，默认 `fake_server_cert.pem` |
| `--sonar-out <file.ppm>` / `--board-out <file.ppm>` | 退出时导出声纳表 / 公共画面（后者需要公共流） |

有 token 时默认就不开公共流；`--no-public` 主要用于把已有命令里的 `--observe` 压掉，
或明确保证工作连接不额外收 `SNAPSHOT`/`PUBLIC`。没有工作 token 时不能用它（否则没有连接可跑），
`--board-out` 依赖公共画面，也不能与它同用。

### 网络与代理

`./main` 没有 `--proxy` 参数，只读环境变量 `HTTPS_PROXY`（或小写 `https_proxy`）。直连时才可用 `IKAPB_HOST_IP` 把目标主机钉到指定 IP（逗号分隔，v4/v6 都行）；该变量**只对目标主机生效，不会劫持代理主机**，TLS 的 SNI/证书仍使用域名。

如果 `IKAPB_HOST_IP` 指向的 IPv6 地址失效，删掉这个环境变量改成走代理，或按当前 `dig +short AAAA pb.ika.zip` 换新地址。

### Token 配置

测试期可以把 token 放进 `./tokens.json`（程序会自动读取）：

```bash
cp tokens.example.json tokens.json
# 编辑 tokens.json，填入 paint / repair / sonar 三组 UUID
```

`tokens.json`、`tokens*.json`、`tokens.out` 和所有 `*_token_bk.json` 都已写进 `.gitignore`，**不要提交真实 token**。也可以完全不用文件：

```bash
IKAPB_TOKEN=<uuid> ./main --image target_40.png
./main --token-paint <uuid> --token-repair <uuid> --token-sonar <uuid>
```

同一个 uid 的 token 加载时会自动去重；重复槽位会触发 `lost → 重绑` 风暴。

## 离线回归

`make test` 会构建全部测试二进制；其中 14 个自测程序逐个运行（`replay_main` 另行用于离线回放）：

```bash
make test
./testfiles/protocol_test
./testfiles/tick_selftest
./testfiles/board_test
./testfiles/queue_test
./testfiles/fake_transport_test
./testfiles/classic_target_test
./testfiles/classic_scheduler_test
./testfiles/new_sch1122_test
./testfiles/new_sch1122_sonar_test
./testfiles/new_sch1122_paint_test
./testfiles/new_sch1122_repair_test
./testfiles/sonar_tiling_test
./testfiles/cli_test
./testfiles/alternate_scheduler_test

# 公开画面基准：期望 since=24144972 且与 ref_t.ppm 逐字节一致
./testfiles/replay_main .protocol/t_snap.zst .protocol/t_delta.zst /tmp/replay.ppm
cmp /tmp/replay.ppm .protocol/ref_t.ppm

# 快照 + 增量基准：期望与 public_board.ppm 一致
./testfiles/pub_apply .protocol/snap_full.zst .protocol/catchup.zst /tmp/board.ppm
cmp /tmp/board.ppm .protocol/public_board.ppm
```

`pub_apply`、`pub_decode`、`web_test` 等独立探针的编译方式见 [`testfiles/README.md`](testfiles/README.md)。

### 本地假服务端

总入口见 [QUICKSTART.md](QUICKSTART.md)；下面只列独立进程和自动测试两种用法。假服务端定位为**理想网络状态**的对照端：同时实现 `/ws?public=0` 工作连接和 `/ws?public=1` 公共流，维护共享画布、每 uid 画笔、冷却、槽位绑定和声纳，严格校验 BATCH；零延迟、有序、不丢包、不断线、无限流、不注入竞争者。工作连接每条 BATCH 同步回一条 TICK；公共连接先收 `RULES`，再收 `SNAPSHOT`（codec 1），之后版本一变化就由事件唤醒立即推送 `PUBLIC` 增量，不模拟线上 `public_delay_ms` 与消息令牌桶。可选的 `--frame-port` 另开一个只监听 `127.0.0.1` 的只读网页端：`GET /` 是仅显示画布的页面，`GET /frame.raw` 输出原始 RGBA 像素（带 `?v=` 版本条件，未变化时 304）。不参与协议。

**独立进程**：

```bash
make fake-server        # 编译 ./fake-server，并在需要时生成自签证书
./fake-server           # 默认监听 127.0.0.1:18443

# 另一个终端：工作连接
./main --fake --scheduler newsch1122 --draw 4,4,FF0000 --limit 1

# 第三个终端：公共流观察（只读，不占工作连接）
./main --fake --observe
```

`--fake` 会连接 `127.0.0.1:18443`，设置 `SSL_CERT_FILE=fake_server_cert.pem`，并清掉 `IKAPB_HOST_IP` / `IKAPB_DNS_FAMILY`，避免本地 host 被钉成线上 IP 或强制 IPv6 解析。`HTTPS_PROXY` / `ALL_PROXY` 保留：代理规则应让 `127.0.0.0/8` 走 `DIRECT,no-resolve`。默认不读 `tokens.json`：没有显式 token 且未加 `--observe`（或同时加了 `--no-public`）时会自动用一个合成 paint token；要用真实 token 做本地测试请显式传 `--tokens tokens.json`。

常用参数：

```bash
# 换端口/地址
./fake-server --port 18444 --host 127.0.0.1
./main --fake --fake-port 18444

# 换画布/冷却/证书
./fake-server --width 32 --height 24 --cooldown-base-us 5000
./main --fake --fake-cert /path/to/cert.pem

# 实时终端界面 + 事件 CSV（两者可同时开，q / Ctrl-C 退出；
# PDCursesMod 随仓库放在 .deps/，make 自动编译；CSV 每行 flush，会影响吞吐）
./fake-server --tui --trace /tmp/fake_trace.csv

# 可选的本地网页画布：只监听 127.0.0.1，只显示当前画布
./fake-server --frame-port 18444
# 浏览器打开 http://127.0.0.1:18444/
# 或直接取图：http://127.0.0.1:18444/frame.bmp?scale=2
```

`--tui` 显示监听地址、连接状态、BATCH/TICK 计数、OK/冷却/无效计数、实时速率、最近操作和画布缩略图。终端不支持 curses 时自动退回无界面模式。`--trace` 的列固定为
`t_us,event,slot,uid,idx,color,status,value,tick,a,b,detail`：`event` 取值见 `fake_server/fake_server.hpp` 的 `TraceKind`（`RULES`/`CLIENT_CONNECT`/`BATCH_RECV`/`BIND`/`BIND_LOST`/`PAINT_OK`/`PAINT_COOLING`/`SONAR`/`TICK_SENT`/`SNAPSHOT_SENT`/`PUBLIC_SENT`/`ERROR` 等），`t_us` 与 `brush.t`、冷却值同源（服务器 UNIX 微秒）。

`--frame-port N` 是给人看的调试接口：只绑定 `127.0.0.1`，`GET /` 返回**仅显示画布**的页面（黑底、等比铺满视口、像素锐利；通过 `ws://…/frame.ws` 实时推送，画布一变服务端立刻下发一帧，WebSocket 不可用时自动退回 100ms 轮询），`GET /frame.ws` 是网页用的纯 WebSocket 推送端点（二进制帧：16 字节头 `w u32/h u32/version u64` 小端 + RGBA），`GET /frame.raw` 返回原始 RGBA（响应头带 `X-Board-Width`/`X-Board-Height`/`X-Board-Version`），带 `?v=<版本>` 且画布未变时返回 `304 Not Modified`。旧的 `GET /frame.bmp`（24-bit BMP，`?scale=N` 1–16 最近邻缩小）仍保留兼容。`--frame-port 0` 用临时端口并打印实际地址。它和 TLS/WebSocket 的 `public=1` 完全独立，不能用来验证 `SNAPSHOT`/`PUBLIC` 解析，也不能通过它绘画。

**自动测试**：

```bash
make test-fake-server
```

它构建 `testfiles/fake_server_test`，跑直接状态机测试、公共流 `SNAPSHOT`/`PUBLIC`/带 `since` 补发测试，以及一个 NewSch1122 的 16×16 端到端场景；端到端同时开公共观察连接，最终断言服务端画布和公共流画面都逐像素等于目标图。测试显式使用 `NewSch1122`；当前默认调度器是 `chaos-guard-v4`。

证书默认生成在仓库根目录：`fake_server_cert.pem` / `fake_server_key.pem`（自签、`SAN=IP:127.0.0.1`，已被 `.gitignore` 忽略）。

### 调度器策略测评（scheduler-eval）

`testfiles/scheduler_eval.cpp` 是一个离线测评程序：**被测的是真实客户端栈**（`WorkConnection` + `Board` + `TokenPainter` + `ClassicScheduler`/`NewSch1122`），只把传输层换成进程内模拟服务端（`ITransport` 直接对接协议编解码；RULES/TICK/BATCH、每 uid 冷却、声呐菱形反馈与假服务端一致），因此不需要证书、端口和外部进程，可反复扫描槽位分配与调度器。

```bash
make scheduler-eval          # 生成根目录 ./scheduler-eval
./scheduler-eval             # 默认：9 个调度器 × fill/attack/burst 三场景
./scheduler-eval --scheduler newsch1122 --scenarios attack
./scheduler-eval --preset hard --scheduler ref-go   # 高区分度硬配置（5 场景）
./scheduler-eval --help
```

**全部对照/新增调度器（与生产端共用 `src/scheduler/` 下同一份实现，可用 `./main --scheduler <name>` 直接绘制）**：

| 名称 | 来源 / 定位 | 移植的调度主干 | 未移植 / 不适用 |
| --- | --- | --- | --- |
| `ref-py` | `concertb/lgs-paintboard-2027-py` | 单池（所有槽位不分角色）；蛇形首遍连续切片；铺满后切声呐密铺巡检；`suspects` 96 格内最近优先修复、附近可疑点未冷却则原地等；否则巡逻自己的中心 | 乐观冷却（发送即推进 ready）、往返蛇形、公共流观察连接、guard↔paint 大面积回退（32×24 默认目标不触发） |
| `ref-go` | `zzwdsj/LGS-Paintboard-2027-GPT-plan`（仅主干） | Hilbert 序切片；单池；空闲后全局最近修复（对应其层内 `base+distance` 拍卖）；否则巡逻声呐中心（侦察） | 分层目标/视觉权重瓦片/前后景交接/邻域协防/选址搬迁/尺寸自适应/运行期 Policy（单层合成目标无对应物） |
| `full-go` | `zzwdsj/LGS-Paintboard-2027-GPT-plan`（完整 Engine 层） | 双层目标（前景 Hilbert + 背景距离环/block 轮转）、六线工作区 + 邻区级联协防、瓦片权重与 VisualScore、damaged 阈值、Belief/attempted/duty、0.9→1 渐变前后景交接（保留 ≥10%）、受损瓦片权重降序 + `c0+k·d` 拍卖、scout 巡逻；低槽位分支原样保留（n≥50 才触发） | 原 fg/bg 来自 logo 轮廓，这里以 known 众数色作背景；离线无公共流，空闲 token 用声呐密铺中心巡逻替代观测；caption 带 / `place.go` 选址搬迁 / `sizing.go` 尺寸自适应属 Bot 层未移植 |
| `chaos-guard`（`chaosGuard`，v1） | 本仓库新增（阈值恢复基线） | 单池、不预分区；初始/恢复模式所有槽位找最近未完成/不合法像素重画，第一遍后全部转 sonar+repair（最近 suspect 优先 + 声呐密铺中心巡逻）；按 30s 新鲜声呐快照估算合法像素率，<60% 回全铺满、>65% 回守卫 | 默认三场景合法率始终 >60%，恢复分支不触发；环境变量 `CHAOS_K` / `CHAOS_EXIT` / `CHAOS_FRESH_S` 可调阈值与新鲜窗口 |
| `chaos-guard-p02`（`chaosGuard` v2） | 本仓库新增（P0-2 状态模型） | 在 v1 上落地 `reference.md` P0-2：Belief(`color,tick`) 只接受 `tick>=belTick`、OK 乐观写入、`attempted` 仅记成功落笔、duty 双向衰减判 sustained lost（2min 半衰 / bad≥5s / ratio 0.5，按 `c0` 等效秒）；阈值合法率由 Belief + 30s 新鲜度重建 | `lost_count_` 已统计但尚未接入修复优先级/巡检配额；状态语义改动不改变默认场景首遍，综合分中性（见 `docs/scheduler-eval/README.md`） |
| `chaos-guard-v3`（`chaosGuard` v3） | 本仓库新增（动态软区域 + 尾部匹配） | 在 v2 上把全铺满/恢复选点改为：按各槽位当前位置每 `c0/5≈0.2s` 重算全图 Voronoi 归属，软代价 = 本区 `d` / 跨区 `d+4+d/5`（跨区预算 S/周期仅安全阀）；剩余非 pending 候选 ≤2×槽位时按距离升序全局贪心匹配收尾 | 守卫 `step_guard` 未改（仍是 v1 的每槽纯最近 suspect）；默认场景与 v2 基本等价（fill 53.92s vs 53.94s、cr90 同档），为 P1-1/P1-3 修复优先级与巡检配额提供骨架；`CHAOS_*` 环境变量可调 |
| `chaos-guard-v4`（`chaosGuard` v4，**默认**） | 本仓库新增（v3 + 守卫也走软区域） | 在 v3 上把守卫模式的 suspect 修复选点也接入软区域代价（本区 `d` / 跨区 `d+4+d/5`，`CHAOS_GUARD_SOFT_BASE/PCT` 可调），复用 `soft_select_and_submit` 骨架且不启用尾部匹配；`fill`/`recover` 路径与 v3 完全一致 | `lost_count_` 仍未接入修复优先级；硬配置 10 策略 × 7 seeds 综合第 1（68.9±0.8，bootstrap #1 100%，留一场景 5/5），见上文与 `docs/scheduler-eval/hard-v4/README.md` |
| `naive` | 行序轮询基线（RoundRobin 语义） | 行序全局队列按 `p + k·S` 分给槽位，正确冷却检查 | 无修复、无声呐、无蛇形；用于代表最朴素脚本与仓库里的 `RoundRobinScheduler` 脚手架水平 |
| 未测：`zhwapp/ZH-LSPaintboard` | 2024 年旧 HTTP API | — | 逐像素 `POST` + `sleep(30)`，与 2027 协议不可比 |
| 未测：`Kaumkly/LGS-2027-MzNo1` | TS，2026 旧线格式 | — | 调度主链路（Todo Phase 2–6）未实现 |

> 实现位置：这些调度器现都在 `src/scheduler/`（`pool_scheduler_base.hpp` 提供共用基类、`naive_scheduler.hpp` / `ref_schedulers.hpp` / `full_go_scheduler.hpp` / `chaos_guard_scheduler.hpp`），`testfiles/scheduler_eval.cpp` 直接复用，不再各存一份。生产端 `./main --scheduler <name>` 可选：`chaos-guard-v4`（默认）/ `newsch1122` / `classic` / `ref-py` / `ref-go` / `full-go` / `chaos-guard` / `chaos-guard-p02` / `chaos-guard-v3` / `naive`。

`ref-py`/`ref-go` 是把两个参考仓库的**调度主干**按同一协议栈、同一模拟服务端、同一 seed 重写的对照实现，`full-go` 则是 `zzwdsj` `internal/pb/sched.go` 完整调度层的逐条移植；均为近似移植（见上表"未移植"），不是原项目代码。`chaos-guard`/`chaos-guard-p02`/`chaos-guard-v3`/`chaos-guard-v4` 是本仓库新增的阈值恢复、P0-2 状态模型、软区域/尾部匹配与守卫软区域（非参考仓库移植）。`--scheduler all` 现在包含 `classic / newsch1122 / ref-py / ref-go / full-go / chaos-guard / chaos-guard-p02 / chaos-guard-v3 / chaos-guard-v4 / naive`。

三个场景（都先完成绑定，再进入阶段 1 铺满目标）：

| 场景 | 做什么 | 主要指标 |
| --- | --- | --- |
| `fill` | 空画布铺满合成彩色目标（或 `--image` 指定图片），只用 paint 槽位 | `fill_ms` / `t50` / `t90`、`ok/s`、冷却率、`noop%`、平均跳距 `hop` |
| `attack` | 铺满后在窗口内按 `--corrupt-rate` 持续随机覆盖 known 像素（模拟竞争者） | 修复延迟 `n/mean/p95/max`（任意组落笔把像素恢复成目标色的时间，含声呐顺带修复）、脏像素 `avg/max/end`、各分组 ok 数、声呐覆盖率 |
| `burst` | 铺满后每 `--burst-period-ms` 一次性覆盖 `--burst-size` 个像素 | 每次爆发恢复时间 `n/mean/max`、未恢复次数 `unrecovered`，以及修复延迟/残留 |

默认参数：32×24 合成目标、槽位 `paint/repair/sonar = 16/20/4`、等效时间 `paint_ms=250 repair_ms=500 sonar_ms=800 verify_ms=60000`、冷却 `c0=1s k=0.1s/px`、`--corrupt-rate 10`、爆发 `30px / 20s`。

- **时间加速 `--scale`**：默认 `0.05`（20 倍速），冷却与调度器循环间隔按同一系数等比缩小，报告中的耗时都换算回**等效毫秒**（与线上同尺度）；`--scale 1` 为真实时间。注意调度器内部有固定的 20ms 重排时间（`retry.due = qnow + 20000`），`--scale` 过小会放大它带来的失真（实测 ≤0.02 时 Classic 首轮明显偏慢），做精确绝对值对比请用 `--scale 0.25` 或 `1`。
- **扫描槽位分配**：例如 `./scheduler-eval --scenarios attack --paint-slots 16 --repair-slots 24 --sonar-slots 8 --corrupt-rate 5`，或配合 `--csv out.csv` 跑多组后汇总。
- **`--verbose`** 会把调度器/连接日志和每个槽位的 OK 数打到终端，便于定位“某个槽位被饿死”这类问题（默认静默，只输出结果表）。
- **硬配置高区分度测试 `--preset hard`**：以 `--preset hard` 一键切换到 48×36、常规槽位 24/32/8、corrupt 25 px/s、attack 60 s、事件窗口 70 s/周期 15 s、burst 30 px、热点方块 10×10；新增场景 `hotspot`（周期性随机覆盖 `--hotspot-side` 局部方块）、`wipe`（按 `--wipe-frac` 周期性大面积随机覆盖，未纳入硬配置主榜）与 **`collapse`**（重创恢复：开局一次性静默覆盖 45% known 像素、槽位 8/8/4、120 s 窗口，触发 `chaos-guard` 60% 阈值 RECOVER）。硬配置主榜权重 `fill 10% + attack 35% + hotspot 20% + collapse 20% + burst 15%`：v4 口径 10 策略 × 7 seeds 结果见 `scheduler_leaderboard_hard_v4.html`（数据 `docs/scheduler-eval/hard-v4/`，**chaos-guard-v4 第 1：68.9±0.8**），v3 口径 9 策略 × 7 seeds 见 `scheduler_leaderboard_hard.html`（数据 `docs/scheduler-eval/hard/`）；方案对比/说明/原始指标见 `docs/scheduler-eval/hard-v4/README.md` 与 `docs/scheduler-eval/hard/README.md`；全套复现 `python3 tools/run_hard_suite.py --jobs 4`。`--scenarios all` 现包含 fill/attack/burst/hotspot/wipe/collapse 六个场景（不指定时仍默认前三者）。
- 当前默认参数下的一次观察（仅作示例，不是断言）：NewSch1122 首轮铺满比 Classic 快约 15%（矩形分块+蛇形，跳距 1.0 vs 1.4）；`attack` 中 Classic 的 `ok[repair]=0`（其 `repair_loop` 调 `plan_.claim()` 会拒绝已 `done` 的像素，只能靠声呐落笔顺带覆盖），NewSch1122 的 sonar 槽位 OK 数分布明显偏斜（`sonar_loop` 的队列上限 `sk*4` + 按槽位顺序补发导致靠前槽位占满队列），可结合 `--verbose` 的按槽统计复现。

**可视化与综合量化**（`tools/scheduler_report.py`，纯 Python 标准库）：读取一次或多次 `scheduler-eval --csv` 的输出，按 `(scenario, paint/repair/sonar 槽位, scale)` 分组做归一化评分，并生成单文件 HTML 报告（综合评分表、维度条形图、雷达图、关键原始指标、多配置热力总览、评分模型说明）。

```bash
make scheduler-eval
./scheduler-eval --csv /tmp/eval_default.csv
python3 tools/scheduler_report.py /tmp/eval_default.csv --html scheduler_report.html --csv scored.csv
# 多 seed：把多个 CSV 一起传入，自动聚合为均值 ±标准差
python3 tools/scheduler_report.py run_seed*.csv --html scheduler_report.html
```

评分规则（归一化 v2，反对数稳健 Z）：每个评分组内，对 cost/gain 指标先取方向化对数（cost: `y = −ln x`，gain: `y = ln x`），以组内 `median(y)` 为中心、`max(1.4826·MAD, IQR/1.349, 0.15)` 为尺度，截断 `z` 到 ±2.5 后经 `score = sigmoid(z)` 映射到 0–1；百分比/比例/次数型保留绝对映射（`1−x/100`、`x/100`、0–1 或 `1/(1+x)`），所有候选同值时记 1、缺失记 0。这样倍率差异对称、对单点离群值不敏感，且 ms / hop / ops/s 等不同量纲可在同一尺度合并。随后按维度权重求**加权几何平均**（×100，对短板敏感）。通用维度 = 吞吐 `ok_per_s`(1.0)、冷却效率(0.6)、空转效率(0.6)、局部性 `avg_hop`(0.6)；`fill` = 铺满耗时(1.2)、p90(0.5)；`attack` 采用维护导向权重 = 战损恢复率(3.0)、修复均值(1.5)、p95(1.5)、修复槽产出(0.4)、声呐覆盖(0.3)，同时把通用维度降权为吞吐 0.4 / 冷却 0.1 / 空转 0.3 / 局部性 0.2；`burst` = 爆发恢复率(1.4)、恢复均值(0.8)、最大(0.6)、未恢复次数(1.0)。综合指数场景权重 = 首遍铺满 10% + 持续抗扰 65% + 突发恢复 25%。修复延迟类维度会乘覆盖因子（`min(1, repair_n/corruptions)` 或 `burst_n/(burst_n+unrecovered)`），避免“修得少 → 样本少 → 均值低 → 反超”的幸存者偏差；权重与参数（`LOG_FLOOR` / `Z_CLIP` / `LOGIT_K`）在 `tools/scheduler_report.py` 顶部可调。跨组（槽位数 / 场景 / scale 不同）总分不可直接比较，槽位分配扫描请看多配置热力总览与关键原始指标。

**排行榜（Artificial Analysis 风格，单页）**：把多个 seed 的 CSV 一起传入，生成单一榜单页：

```bash
# 仓库按版本归档评测数据（v1 基线 / v2 P0-2 / v3 软区域+尾匹配）；重生成：
python3 tools/scheduler_leaderboard.py docs/scheduler-eval/v3/seed_*.csv \
    --history-dir docs/scheduler-eval \
    --html scheduler_leaderboard.html --width 32 --height 24

# 硬配置高区分度测试（v4 口径 10 策略 × 7 seeds，48×36，5 场景含 collapse；约 12 分钟）
python3 tools/run_hard_suite.py --jobs 4 --out-dir docs/scheduler-eval/hard-v4 --html scheduler_leaderboard_hard_v4.html
# 等价手动生成：--suite hard --width 48 --height 36
python3 tools/scheduler_leaderboard.py docs/scheduler-eval/hard-v4/seed_*.csv \
    --suite hard --width 48 --height 36 \
    --html scheduler_leaderboard_hard_v4.html
```

输出：**综合指数**（维护导向场景加权：首遍铺满 10% + 持续抗扰 65% + 突发恢复 25%，0–100；attack 内维度权重向修复结果倾斜）、多 seed 的 95% CI、排名卡（分场景得分条）、排行榜表、**版本记录（每个版本一栏）**、分场景维度得分对照、关键原始指标 duel 图、多 seed 均值 ±标准差明细表与方法说明。当前榜单见根目录 `scheduler_leaderboard.html`，对应 2026-12-20 的 9 调度器 × 3 seeds 数据（`docs/scheduler-eval/v3/`）；旧版本保留在 `docs/scheduler-eval/v1/` 与 `v2/`，说明见 `docs/scheduler-eval/README.md`。硬配置榜单：**`scheduler_leaderboard_hard_v4.html`**（`docs/scheduler-eval/hard-v4/`，10 策略 × 7 seeds，**chaos-guard-v4 第 1**，分析见 `docs/scheduler-eval/hard-v4/README.md`）与 `scheduler_leaderboard_hard.html`（`docs/scheduler-eval/hard/`，v3 口径 9 策略 × 7 seeds，分析见 `docs/scheduler-eval/hard/README.md`）。

后续加竞争者时有一条硬约束：**竞争者的写入只能修改服务端画布，不能作为 `TICK` 结果返回给客户端**。`TICK.results` 与客户端发送的 BATCH 记录严格一一对应（先 bind 后 paint，没有请求 id）；把外部写入插进结果队列会让客户端按 `pend_` 顺序错配，把别人的状态当成自己的绑定/绘画结果。竞争者造成的覆盖，只能像真实服务器一样通过后续声纳（以及延迟的公共画面）被客户端观察到。

仓库**不附带** `.protocol/` 抓包样本（体积达数百 MB），离线回放需要自己用脚本采集：

```bash
./pull_pub.sh      # 拉公共增量 → .protocol/live.zst + changes.csv
./snap_retry.sh    # 反复拉完整快照 → .protocol/snap_full.zst + public_board.ppm
./heat2m.sh        # 2 分钟逐像素变更采集
./heat10m.sh       # 10 分钟公共画面活动采集
```

脚本默认访问 `https://pb.ika.zip`，会优先尝试 `http://127.0.0.1:7890` 代理；可用 `PROXY` 环境变量覆盖。

## 目录结构

```
docs/ONBOARDING.md   10 分钟接手页：分层、数据流、旧名映射、改哪里跑什么
HANDOFF.md           跨会话交接摘要（状态、网络、已修 bug、待办）
include/paintboard/  公共接口：types/config/board/paint_queue/painter/scheduler/engine
src/                 实现：base/protocol/board/paint/net/scheduler/app
  scheduler/chaos_guard_scheduler.hpp  ChaosGuardScheduler（默认 chaos-guard-v4；v1/p02/v3/v4 共用）
  scheduler/pool_scheduler_base.hpp    PoolSchedulerBase + hilbert_index
  scheduler/naive_scheduler.hpp        NaiveScheduler
  scheduler/ref_schedulers.hpp         RefPy / RefGo（参考仓库主干移植）
  scheduler/full_go_scheduler.hpp      FullGoScheduler（zzwdsj 完整调度层移植）
  scheduler/classic_scheduler.cpp      ClassicScheduler + Plan/target_complete
  scheduler/new_sch1122.cpp            NewSch1122（密铺 sonar / 匀配 repair / 分块 paint）
  scheduler/sonar_tiling.cpp           菱形密铺中心枚举与分块
legacy/main_legacy.cpp  旧单文件客户端，仅作历史参考，不参与构建
main                 `make` 生成的客户端
Makefile             构建 `main` 与全部测试
websock.hpp          TLS / HTTP Upgrade / RFC6455 帧（POSIX + OpenSSL）
zstdwrap.hpp         单 frame Zstandard 解压 / 压缩
common_head.hpp      旧宏与基础类型（仅 legacy / 少量工具）
example.cpp          带完整注释的参考实现（教学用）
tokens.example.json  token 配置模板
ikapb_protocol.md    2027 协议逐字节偏移表
ikapb_impl_guide.md  客户端实现手册
websock_guide.md     websock.hpp 使用与重连模板
AGENTS.md            开发约定、踩坑记录与接手清单
tools/               测评评分/排行榜生成脚本（scheduler_report.py / scheduler_leaderboard.py / run_hard_suite.py）
docs/scheduler-eval/ 按版本归档评测原始数据（v1/ 7 策略、v2/ 8 策略、v3/ 9 策略；hard/ 硬配置 v3 口径 9 策略、hard-v4/ 硬配置 v4 口径 10 策略，均 7 seeds；scheduler_leaderboard*.html 的输入）
scheduler_leaderboard.html  已固化的调度器排行榜快照
scheduler_leaderboard_hard.html  硬配置 v3 口径排行榜快照
scheduler_leaderboard_hard_v4.html  硬配置 v4 口径排行榜快照（chaos-guard-v4 #1）
testfiles/           探针、离线解码器、自检程序
.deps/               stb_image.h 与 zstd 头文件
target_*.png         示例目标图
```

## 验收提示

- **不要用公共画面验证刚画的像素**：`GET /api/board`、`/ws?public=1` 都是延迟画面（`public_delay_ms`，实机默认 60 秒），刚画完看不到属于正常现象。
- 实时证据只有两处：本连接 `TICK` 里 `OK` 结果附带的**声纳**，以及后续 `brush` 是否推进。
- 声纳是逐 tick 的实时读数，后续落笔可能覆盖早先的格子，`--sonar-out` 看到的不一定仍是自己画的样子。
- 服务器关闭码：`4000` 格式错误、`4002` 超限、`4003` 下行积压、`4004` 心跳超时、`4005` IP 封禁。先按 `ikapb_protocol.md` 对字节，不要盲目重试。

## 许可证

本仓库使用 **BSD 2-Clause** 许可证，全文见 [`LICENSE`](LICENSE)。`repo/` 下的上游 `ikapb` 项目使用 MIT 许可证（Copyright © 2025 Ikaleio）；第三方头文件 `stb_image.h`、zstd 头文件遵循各自许可证。
