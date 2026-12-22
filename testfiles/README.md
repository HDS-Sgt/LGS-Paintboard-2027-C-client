# testfiles —— 测试与探针程序

这里只放**测试/探针/一次性验证**用的源文件和它们编译出的二进制。交付用的库和文档仍在上一层工作区根目录：

- `common_head.hpp`、`websock.hpp`、`zstdwrap.hpp`：库
- `example.cpp`：带完整注释的参考实现（`example` 二进制在本目录）
- `ikapb_protocol.md`、`ikapb_impl_guide.md`、`websock_guide.md`：文档
- `snap_retry.sh`、`pull_pub.sh`：数据拉取脚本（**从仓库根运行**，内部调用 `testfiles/pub_apply` / `testfiles/pub_decode`）
- `.protocol/`、`.deps/`：测试数据与无 root 解包的 zstd 头文件

## 编译（在仓库根目录执行）

调度器策略测评程序单独构建（产物在仓库根目录）：
```bash
make scheduler-eval     # 或 make eval-scheduler 直接跑默认组合
./scheduler-eval --help
```

新分层核心的测试由根目录 `Makefile` 统一构建：

```bash
make test
```

独立假服务端在仓库根目录的 `fake_server/`，源码不属于 testfiles：

```bash
make fake-server       # 生成 ./fake-server 和根目录自签证书（会先编译 .deps/PDCursesMod）
./fake-server          # 默认 127.0.0.1:18443
./fake-server --tui    # 实时终端界面，q / Ctrl-C 退出
./fake-server --trace /tmp/fake_trace.csv   # 事件 CSV（含 SNAPSHOT/PUBLIC）
./fake-server --frame-port 18444            # 本地只读 BMP 看图（http://127.0.0.1:18444/）
./main --fake --scheduler newsch1122 --draw 4,4,FF0000 --limit 1
./main --fake --observe                     # 只读公共流（SNAPSHOT/PUBLIC）
```

假服务端测试仍在这里，使用同一份 `fake_server/fake_server.hpp`：

```bash
make test-fake-server
```

证书生成在仓库根目录：`fake_server_cert.pem` / `fake_server_key.pem`（自签、SAN=IP:127.0.0.1，已被 `.gitignore` 忽略）。

只编译单个探针时：

```bash
# 传输层冒烟
g++ -std=c++20 -O2 -Wall -Wextra -I. testfiles/web_test.cpp -o testfiles/web_test \
    -lssl -lcrypto -pthread

# 带 zstd 的探针/工具（zstd.h 来自 .deps 解包，链接系统运行库）
g++ -std=c++20 -O2 -Wall -Wextra -I. -I.deps/zstd-dev/usr/include \
    testfiles/pub_apply.cpp -o testfiles/pub_apply \
    /lib/x86_64-linux-gnu/libzstd.so.1
```

`replay_main`、`tick_selftest`、`board_test`、`queue_test`、`fake_transport_test`、`classic_target_test`、`classic_scheduler_test`、`new_sch1122_test`、`new_sch1122_paint_test`、`new_sch1122_sonar_test`、`new_sch1122_repair_test`、`sonar_tiling_test`、`cli_test` 都走 `make test`，不要再用旧的单文件 `#include "../main.cpp"` 方式编译。

## 文件清单

| 文件 | 作用 |
|---|---|
| `web_test.cpp` | 最小连线上冒烟：连接 → Ping → 收一条 Binary |
| `test_timeout.cpp` | 读超时复现（`#define main example_main` 后 include `example.cpp`） |
| `t_zstd.cpp` | `ZSTD_versionNumber()` 自检 |
| `zstd_probe.cpp` | 连 `/ws?public=0`，解 RULES 并打印全部字段 |
| `dump_rules.cpp` | 打印 RULES 96 字节 hex |
| `zst_file.cpp` | 整帧解压 + 按类型打印头（PUBLIC/SNAPSHOT/RULES） |
| `zst_stream.cpp` | `ZSTD_decompressStream` 解半截文件 |
| `zst_pub.cpp` | 流式解压后切 PUBLIC 记录 |
| `encbatch_cmp.cpp` | BATCH 编码 vs 官方 Python `encode_batch` 逐字节对比 |
| `tick_selftest.cpp` | 协议层自检：BATCH 编码逐字节 / TICK 列 / 声纳菱形顺序 / 颜色字节序 |
| `protocol_test.cpp` | BATCH/TICK/RULES 协议层单元测试 |
| `board_test.cpp` | `Board` 的 RULES/SNAPSHOT/PUBLIC/声纳应用与 RGB 导出 |
| `queue_test.cpp` | `PaintQueue` 计数语义（取出不减 / consume 才减 / requeue 不变） |
| `fake_transport_test.cpp` | `TokenPainter + WorkConnection`：绑定、绑定失败 settled 且不重绑、OK、COOLING、结果不足、断线重连、发送失败保留 outbox |
| `fake_server_test.cpp` | 假服务端：真实 TLS/WS/zstd、严格 BATCH 校验、画布/画笔/冷却/声纳；直接状态机 + SNAPSHOT/PUBLIC/since 补发 + 公共/工作并发 + 本地 BMP/HTML 看图端点 + NewSch1122 完整小目标端到端 |
| `classic_target_test.cpp` | `TargetBuilder`/`build_target` 与 `Plan` 的 known_idx/bbox/claim/done |
| `classic_scheduler_test.cpp` | `ClassicScheduler` 的 step 派发、OK/Cooling/Error、断线重排、完成语义，以及 `ClassicResultHandler` 直测 |
| `new_sch1122_test.cpp` | 用宏复用 `classic_scheduler_test.cpp` 的 8 个场景，跑 `NewSch1122`（step/OK/Cooling/断线路径与 Classic 一致；声纳密铺另有专门测试） |
| `sonar_tiling_test.cpp` | 声纳密铺几何与 repair 中心分区：R=0/1/2/3、槽位数 1/7/29、实心/棋盘 known；断言中心必 known、每中心唯一归属、known 全覆盖、内部像素恰好一次；`partition_sonar_centers` 在 B>=C/B<C 下的覆盖与块大小 |
| `new_sch1122_paint_test.cpp` | 调度层集成：4 个 paint 槽把 12x10 目标切成 2x2 矩形，块内逐行蛇形；op affinity 只指向 owning slot；`--paint-loop` 重刷仍只在本块内 |
| `new_sch1122_sonar_test.cpp` | 调度层集成：密铺中心 → `sonar_loop` 按块写 affinity → `step` 只派给 owning slot，跨槽位不重复 |
| `new_sch1122_repair_test.cpp` | 调度层集成：末尾 16 个自由 repair 走 damaged 扫描，其余绑定声纳中心；`claim_repair` 允许重画已 done 像素，绑定槽只接自己中心的 op |
| `cli_test.cpp` | 新 CLI 的参数解析 |
| `scheduler_eval.cpp` | 调度器策略测评（`make scheduler-eval` → 根目录 `scheduler-eval`）：真实调度器/客户端栈 + 进程内模拟服务端，含对照调度器（实现位于 `src/scheduler/`，与生产 `./main --scheduler` 共用）`ref-py`（concertb 风格单池动态）/`ref-go`（zzwdsj 主干 Hilbert+拍卖）/`full-go`（zzwdsj 完整 Engine 层移植：双层目标/六线工作区+协防/VisualScore/前后景交接/duty/拍卖）/`chaos-guard`（本仓库阈值恢复 v1：全铺满↔sonar+repair，合法像素 <60% 触发恢复、>65% 回守卫）/`chaos-guard-p02`（本仓库 P0-2：Belief 单调 tick + OK 乐观写入 + attempted + duty 判丢，阈值合法率含新鲜度）/`chaos-guard-v3`（本仓库 v3：动态 Voronoi 软区域 + 跨区软代价 + 尾部全局贪心匹配）/`chaos-guard-v4`（本仓库 v4：v3 + 守卫 suspect 修复也走软区域，`CHAOS_GUARD_SOFT` 可开关）/`naive`（行序轮询基线），`fill`/`attack`/`burst` 六场景（另有 `hotspot` 局部方块爆发、`wipe` 大面积随机覆盖、`collapse` 重创恢复：开局一次性覆盖 45% + 槽位 8/8/4 + 120s 窗口触发阈值 RECOVER；`--preset hard` 一键 48×36/24-32-8 + collapse 8/8/4 高负载硬配置，`tools/run_hard_suite.py` 并行跑并生成 `scheduler_leaderboard_hard.html`（v3 口径）与 `scheduler_leaderboard_hard_v4.html`（v4 口径，`--out-dir docs/scheduler-eval/hard-v4`））对比 Classic 与 NewSch1122、扫描槽位分配；输出首轮耗时、吞吐、冷却率、空转率、跳距、修复延迟分布、脏像素面积、爆发恢复时间与按槽 OK 分布（`--verbose`） |
| `alternate_scheduler_test.cpp` | `RoundRobinScheduler`：证明 `IScheduler` 可替换，且不改 `PaintQueue`/`IPainter` 接口 |
| `tick_probe.cpp` / `tick_probe2.cpp` / `tick_probe3.cpp` | 发 BATCH 观察 TICK（3 为最终可用版） |
| `pub_probe.cpp` | 连 `/ws?public=1` 等 SNAPSHOT/PUBLIC |
| `pub_decode.cpp` | `usage: pub_decode <board.zst> [changes.csv] [W] [H]`，输出 `tick,idx,w` |
| `pub_apply.cpp` | `usage: pub_apply <snapshot.zst> <delta.zst|-> <out.ppm>`，快照 + 配方回放出图 |
| `heat_accum.cpp` | `usage: heat_accum <W> <H> <out.ppm> <file.zst>...`，把一批 `/api/board?since=` 增量离线累积成逐像素活动热力图（log 色阶） |
| `probe_shutdown/` | 自签证书 + 静默 TLS 服务（`server_silent.py`/`server.py`）、`SSL_shutdown` 与超时探针 `cli.cpp`/`cli2.cpp` |

`probe_shutdown/` 的 `cert.pem` / `key.pem` 是本地自签证书，已被 `.gitignore` 忽略。首次运行前在该目录生成：

```bash
cd testfiles/probe_shutdown
openssl req -x509 -newkey rsa:2048 -nodes -days 365 \
    -keyout key.pem -out cert.pem -subj "/CN=127.0.0.1"
```

`.protocol/` 里的 Python/JS 探针（`ws_raw.py`、`ws_frames.py`、`ws_probe.py`、`ws_node.mjs`）依赖该目录里的数据和脚本，保持原位。
