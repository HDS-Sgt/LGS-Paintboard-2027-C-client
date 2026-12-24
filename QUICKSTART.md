# paintboard 快速开始

> 5–10 分钟走完：构建 → 离线自检 → 本地假服务端 → 线上观察 / 绘画。
> 这里只给最短路径；协议字节表、实现细节和踩坑分别看
> [ikapb_protocol.md](ikapb_protocol.md)、[ikapb_impl_guide.md](ikapb_impl_guide.md)、[AGENTS.md](AGENTS.md)。

`./main` 有两种模式：不带 token 时只收公共画面（`/ws?public=1`）；有 token 时再开一条工作连接
（`/ws?public=0`），用 `BATCH` 落笔并根据 `TICK` 声纳补画。默认 `chaos-guard-v4` 调度器，
`--scheduler newsch1122` / `classic` 可切到分块三组角色或经典调度器。

## 0. 准备

- Linux 或 WSL2，`g++`（C++20）、`make`、OpenSSL 开发包、`libzstd`、pthread。
- 终端在**仓库根目录**；后面命令都按这个前提写。
- 想连线上时准备一个 HTTP 代理（本项目只认 `HTTPS_PROXY=http://host:port`）。

## 1. 构建

```bash
make -j"$(nproc)"              # ./main
make -j"$(nproc)" test         # 构建全部离线测试（不运行）
make -j"$(nproc)" fake-server  # 可选：./fake-server + 自签证书（首次会编译 PDCursesMod）
```

产物：`./main`、`./testfiles/*`、可选的 `./fake-server`，以及 `fake_server_cert.pem` /
`fake_server_key.pem`（已被 `.gitignore` 忽略）。

## 2. 离线自检（不联网，先跑这个）

```bash
( set -e
  for t in protocol_test tick_selftest board_test queue_test fake_transport_test \
           classic_target_test classic_scheduler_test new_sch1122_test \
           new_sch1122_sonar_test new_sch1122_paint_test new_sch1122_repair_test \
           sonar_tiling_test cli_test alternate_scheduler_test; do
    echo "== $t"
    ./testfiles/$t
  done
)
```

全部退出码为 0 即通过。若本地有 `.protocol/` 抓包样本，再跑两个逐字节回归：

```bash
./testfiles/replay_main .protocol/t_snap.zst .protocol/t_delta.zst /tmp/replay.ppm
cmp /tmp/replay.ppm .protocol/ref_t.ppm && echo 'replay MATCH'

./testfiles/pub_apply .protocol/snap_full.zst .protocol/catchup.zst /tmp/board.ppm
cmp /tmp/board.ppm .protocol/public_board.ppm && echo 'pub_apply MATCH'
```

`.protocol/` 是本地样本，不在仓库里；没有就跳过，不要覆盖 `ref_t.ppm` / `public_board.ppm`。

## 3. 本地假服务端（不需要 token，不联网）

这是验证协议 / 调度器最快的闭环，**一个 fake-server 进程就够**。**终端 A**：

```bash
# --tui 和 --trace 都是同一个进程的选项，可以一起给
./fake-server --tui --width 32 --height 32 --trace /tmp/fake_trace.csv
```

**终端 B**：

```bash
# 单像素
./main --fake --draw 4,4,FF0000 --limit 1

# 整图：用实验调度器完整画一遍（target_20 需要 32×32 画布）
./main --fake --scheduler newsch1122 --image target_20.png --offset 0,0
```

预期在终端 B 看到 `RULES 32x32`、`bind settled: 1/1`、`painted=1` / `painted=600`；
终端 A 的 TUI 出现 `CLIENT_CONNECT` / `BIND` / `PAINT_OK`，画布上出现对应像素。
按 `q` 退出 TUI（没有 TTY 时自动回退无界面模式）。

`--tui` 和 `--trace` **不是两次启动**：它们都是 `./fake-server` 的选项，可以同时出现在一条命令里。
只想要其中一种时去掉另一个参数即可。**不要为同一个端口再起第二个 `fake-server`**；
要并行测试就换端口：

```bash
./fake-server --tui --port 18444
./main --fake --fake-port 18444 --draw 0,0,00FF00 --limit 1
```

统计 trace（服务端可以继续跑，CSV 每行 flush）：

```bash
awk -F, 'NR>1 { c[$2]++ } END { for (k in c) print c[k], k }' /tmp/fake_trace.csv | sort -nr
```

假服务端同时支持 `/ws?public=0` 和 `/ws?public=1`：公共连接会先收 `RULES`，再收
`SNAPSHOT` 和后续 `PUBLIC` 增量。想验证客户端的公共流解析，另开一个终端跑：

```bash
# 只读公共流；Ctrl-C 退出。--observe 不会自动加合成 token。
./main --fake --observe
```

假服务端的公共流**立即推送**；线上公共流按 `public_delay_ms` 延迟（实机 60 秒），两者不要混淆。
实时画面可以用自带 TUI（`--tui`）看，也可以给假服务端加一个只读 BMP 看图端口：

```bash
./fake-server --frame-port 18444
# 浏览器打开 http://127.0.0.1:18444/ ，或直接取 /frame.bmp?scale=2
```

`--frame-port` 只监听 `127.0.0.1`，不影响 TLS/WebSocket 的 `public=1`，也不能用来验证协议或绘画；
`--frame-port 0` 会选临时端口并在启动日志里打印实际地址。`--fake` 默认不读 `tokens.json`，自动用一个合成 token。
完整参数见 [README.md](README.md) 和 `./fake-server --help`。

## 4. 线上观察（只读，不用 token）

```bash
# 只观察：显式给空 token 文件，避免自动读取根目录的 tokens.json
# （如果设了 IKAPB_TOKEN，先 env -u IKAPB_TOKEN）
timeout 30 ./main --tokens /dev/null

# 直连不通时走代理
HTTPS_PROXY=http://127.0.0.1:7890 timeout 30 ./main --tokens /dev/null
```

正常会先打印 `RULES 1000x600 ...`，随后收到 `SNAPSHOT`，再持续收 `PUBLIC` 增量。
没有 token 时只跑公共流，不会发 `BATCH`。注意根目录如果有 `tokens.json`，直接 `./main`
会自动读它并尝试绑定；只观察用上面的 `--tokens /dev/null`。

公共画面按 `public_delay_ms` 延迟（实机为 60 秒），所以它**不能**用来确认刚画的像素。

## 5. 线上绘画

先把 token 填进本地 `tokens.json`（程序会自动读取，文件已忽略，不会入库）：

```bash
cp tokens.example.json tokens.json
# 编辑 paint / repair / sonar 数组；也可改用 --token / --token-paint / --token-repair / --token-sonar
```

```bash
# 只绑定、打印第一帧 TICK，不落笔
./main --dry-run

# 画一个像素，收到 1 次 OK 后退出，并导出声纳表
./main --draw 100,100,FF0000 --limit 1 --sonar-out /tmp/s.ppm

# 刷目标图
./main --image target_40.png --limit 1000

# 常驻整轮重画（实验调度器；Ctrl-C 退出）
./main --scheduler newsch1122 --image target.png --offset 880,0 --paint-loop 1 --daemon
```

要点：

- 默认调度器是 `chaos-guard-v4`；`newsch1122` 为分块三组角色调度器（`--scheduler newsch1122`），`classic` 为经典基线（`--scheduler classic`）。
- 有 token 时默认不跑公共流；若命令里带了 `--observe`，加 `--no-public` 可压掉
  `public=1`，避免收 `SNAPSHOT`/`PUBLIC`（`--no-public` 优先，且至少需要一个工作 token）。
- `--limit N` 统计**所有组**的 `OK`（paint + repair + sonar）。
- 直连超时就给命令前加 `HTTPS_PROXY=http://127.0.0.1:7890`。
- token 会按 16 字节去重；同一 uid 重复绑定会让先绑的槽位 `lost`。

## 6. 怎么判断「真的画上了」

| 证据 | 说明 |
| --- | --- |
| `[work] OK ... group=...` 持续增加 | 服务端接受了这一笔 |
| 随后的 `brush` 位置 / 时间推进 | 画笔确实移动了 |
| `--sonar-out` 导出的声纳中心颜色 | 该像素的实时颜色证据 |
| `[main] painted=...` | 退出时的总账 |

**不要**用公共画面（`--board-out`、`GET /api/board`、`public=1`）验收刚画的像素：
它按 `public_delay_ms` 延迟。

## 7. 常见问题

| 现象 | 处理 |
| --- | --- |
| `TLS handshake timeout` / 连接超时 | 设 `HTTPS_PROXY`；本项目不支持代理认证 |
| 假服务端命令却打印 `RULES 1000x600` | 忘了 `--fake`，连到线上了 |
| `bind settled: 0/N` 后 abort | token 全部无效，或 `tokens.json` 格式不对 |
| `bind settled` 后 `painted=0` | 检查坏 token / 重复 token；见 `AGENTS.md` 的绑定与去重条目 |
| `fake certificate not readable` | 先 `make fake-server` 生成证书 |
| `TUI failed, falling back to headless mode` | 终端不支持 curses；换终端或 `TERM=xterm-256color` |
| 刚画的像素在公共画面里看不到 | 正常，公共流有延迟；看 `OK` / 声纳 / 画笔 |
| 服务端 `4000` / `4002` / `4003` | 格式错误 / 超限 / 下行积压，先查 `ikapb_protocol.md §6` |

## 8. 接下来读什么

- 想接手代码：[docs/ONBOARDING.md](docs/ONBOARDING.md)（10 分钟路径 + 旧名映射）
- 改之前必看：[AGENTS.md](AGENTS.md)（不变量、踩坑、构建/回归命令）
- 协议字节：[ikapb_protocol.md](ikapb_protocol.md)；实现手册：[ikapb_impl_guide.md](ikapb_impl_guide.md)
- TLS/WebSocket：[websock_guide.md](websock_guide.md)；完整参数：[README.md](README.md)
- 假服务端内部：`fake_server/fake_server.hpp`、`fake_server/tui.cpp`
