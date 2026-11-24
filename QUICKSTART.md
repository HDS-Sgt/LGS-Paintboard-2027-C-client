# 假服务端 + TUI 快速开始

> 目标：5 分钟内在本地跑通 `./fake-server --tui` 和 `./main --fake` 的完整闭环。
> 不连线上、不需要真实 token。项目整体接手看 [docs/ONBOARDING.md](docs/ONBOARDING.md)，
> 协议字节表看 [ikapb_protocol.md](ikapb_protocol.md)，完整选项看 [README.md](README.md)。

## 0. 前提

- Linux x86_64，`g++`（C++20）、`make`、OpenSSL 开发包、系统 `libzstd`。
- 终端支持 256 色 / truecolor；如果 TUI 花屏，先 `export TERM=xterm-256color`。
- 下面的命令都在**仓库根目录**执行。

## 1. 构建

```bash
make -j4 main          # 客户端
make -j4 fake-server   # 假服务端；首次会自动编译 .deps/PDCursesMod 并生成自签证书
```

自签证书生成在仓库根目录：`fake_server_cert.pem` / `fake_server_key.pem`（已被 `.gitignore` 忽略）。
不需要 TUI 时也用同一个 `./fake-server` 二进制，只是不加 `--tui`。

## 2. 第一个闭环（两个终端）

**终端 A**：启动带界面的假服务端

```bash
./fake-server --tui
```

顶部应看到类似：

```text
fake-server  127.0.0.1:18443  canvas 16x16  radius 2  slots 0/16
uptime 00:00:03  client idle  tick 0  conns 0
```

**终端 B**：连上去画一个像素

```bash
./main --fake --draw 4,4,FF0000 --limit 1
```

预期输出（节选）：

```text
[fake] 127.0.0.1:18443 cert=fake_server_cert.pem
[work] RULES 16x16 radius=2 tps=128 slots=16
[work] bind settled: 1/1 bound, 0 failed
[main] painted=1 passes=0 ok[paint=1 repair=0 sonar=0] ... done
```

此时终端 A 的 TUI 应出现 `CLIENT_CONNECT`、`BIND`、`PAINT_OK`、`SONAR` 等最近操作，
计数 `OK` 变为 1，画布对应位置出现色块。按 `q` 退出 TUI。

`--fake` 做了这些事：

- 连接 `127.0.0.1:18443`，信任 `fake_server_cert.pem`；
- 清掉 `IKAPB_HOST_IP` / `IKAPB_DNS_FAMILY`，避免本地地址被钉成线上 IP；
- **保留** 代理变量（`HTTPS_PROXY` 等），所以代理规则里 `127.0.0.0/8` 必须走 `DIRECT`；
- 默认不读 `tokens.json`，自动用一个合成 paint token，`--fake --draw` 可以直接跑。

如果代理没有本地直连规则，临时清掉再跑：

```bash
env -u HTTPS_PROXY -u https_proxy -u ALL_PROXY -u all_proxy ./main --fake --draw 4,4,FF0000 --limit 1
```

## 3. 画一张目标图

默认画布只有 16×16；画 `target_20.png` 时把画布放大到 32×32：

```bash
# 终端 A
./fake-server --tui --width 32 --height 32

# 终端 B
./main --fake --scheduler newsch1122 --image target_20.png --offset 0,0
```

预期关键行：

```text
[work] RULES 32x32 radius=2 tps=128 slots=16
[main] scheduler=new_sch1122
[paint] target known=600 bbox=0,0..19,29
[work] scheduler done painted=600 limit=0
[main] painted=600 passes=0 ... done
```

常用变体：

```bash
# 持续重画（Ctrl-C 退出）
./main --fake --scheduler newsch1122 --image target_20.png --paint-loop 1 --daemon

# 指定端口/地址（服务端和客户端要一致）
./fake-server --tui --port 18444
./main --fake --fake-port 18444 --draw 0,0,00FF00 --limit 1

# 多 token：假服务端不校验 token，但 BATCH 的 nb 不能超过 --max-slots
./fake-server --tui --width 32 --height 32 --max-slots 4096
./main --fake --tokens tokens.json --scheduler newsch1122 --image target_20.png
```

注意：目标图必须能放进画布（考虑 `--offset`）；`--limit N` 统计所有组的 `OK`，
不写则等目标画完自动退出。

## 4. 事件 trace（CSV）

```bash
./fake-server --trace /tmp/fake_trace.csv
```

列固定为：

```text
t_us,event,slot,uid,idx,color,status,value,tick,a,b,detail
```

`t_us` 是服务器 UNIX 微秒，与 `brush.t`、冷却值同源；`event` 取值见
[fake_server/fake_server.hpp](fake_server/fake_server.hpp) 的 `TraceKind`。

快速看事件分布：

```bash
head -5 /tmp/fake_trace.csv
awk -F, 'NR>1 { c[$2]++ } END { for (k in c) print c[k], k }' /tmp/fake_trace.csv | sort -nr
```

`--trace` 每行都会 flush，吞吐敏感的场景先不开，或只在复现阶段开。

## 5. 常用参数速查

`./fake-server`：

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `--port N` | `18443` | 监听端口，`0` = 临时端口 |
| `--width N` / `--height N` | `16` / `16` | 画布尺寸 |
| `--radius N` | `2` | 声纳半径 |
| `--cooldown-base-us N` | `2000` | 冷却基数 |
| `--cooldown-per-px-us N` | `100` | 每格曼哈顿距离附加冷却 |
| `--max-slots N` | `16` | 槽位上限 |
| `--tps N` | `128` | RULES 里的 tick 频率 |
| `--tui` | 关 | PDCursesMod 实时界面 |
| `--trace <file>` | 关 | 事件 CSV |

`./main`：

| 参数 | 说明 |
| --- | --- |
| `--fake` | 连接本地 fake-server |
| `--fake-port N` / `--fake-host H` | 覆盖默认地址 |
| `--fake-cert <file>` | 信任的自签证书 |
| `--draw x,y,RRGGBB` | 画单个像素（可重复） |
| `--image <file>` / `--offset x,y` | 目标图与左上角偏移 |
| `--scheduler newsch1122` | 使用新调度器（假服务端测试的推荐口径） |
| `--limit N` | 所有组累计 OK 达到 N 后退出 |
| `--paint-loop N` / `--daemon` | 完成后等 N 秒重画 / 常驻 |
| `--tokens <file.json>` | 显式读取 token 文件 |

## 6. 常见问题

| 现象 | 处理 |
| --- | --- |
| `fake certificate not readable` | 先 `make fake-server` 生成证书，或传 `--fake-cert` |
| `TUI failed, falling back to headless mode` | 终端不支持 curses；换终端或 `export TERM=xterm-256color` |
| 客户端打印 `RULES 1000x600` | 忘了 `--fake`，连到线上了；本地应是 `16x16`/你设置的尺寸 |
| TUI 一直显示 `client idle` | 客户端没连上；核对 `--fake-port` 与服务端端口，以及代理是否把 127.0.0.1 绕走 |
| 端口被占用 | 服务端换 `--port 18444`，客户端加 `--fake-port 18444` |
| TUI 颜色发灰/乱码 | 终端颜色能力不足；`TERM=xterm-256color`，或直接用无界面模式 |
| trace 文件为空 | 服务端还没收到连接/事件；先跑第 2 节闭环 |

## 7. 自动测试

```bash
make test-fake-server   # 直接状态机 + NewSch1122 完整小目标
make test               # 只构建全部离线测试
```

离线回放基线（不联网）：

```bash
./testfiles/replay_main .protocol/t_snap.zst .protocol/t_delta.zst /tmp/replay.ppm
cmp /tmp/replay.ppm .protocol/ref_t.ppm && echo 'replay MATCH'
./testfiles/pub_apply .protocol/snap_full.zst .protocol/catchup.zst /tmp/board.ppm
cmp /tmp/board.ppm .protocol/public_board.ppm && echo 'pub_apply MATCH'
```

更多探针与编译方式见 [testfiles/README.md](testfiles/README.md)。
