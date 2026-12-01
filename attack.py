from __future__ import annotations  # 兼容 Python 3.8 类型注解
import argparse
import asyncio
import heapq
import random
import struct
import time
import uuid
from collections import deque
from typing import Deque, Dict, List, Optional, Set, Tuple

import aiohttp
import zstandard as zstd

# ==============================================================================
# 核心配置区域
# ==============================================================================
SERVER_HTTP = "https://pb.ika.zip"
SERVER_WS = "wss://pb.ika.zip/ws?public=0"
FAKE_MODE = False
FAKE_HOST = "127.0.0.1"
FAKE_PORT = 18443
SSL_VERIFY = True

# 默认主矩形区域坐标 (保留变量兼容，包含边界: [Paintxl, Paintxr] x [Paintyl, Paintyr])
Paintxl = 0
Paintxr = 880
Paintyl = 0
Paintyr = 123

# 多矩形涂白列表：每个元素为 (xl, xr, yl, yr)，包含边界，可添加任意多个矩形！
# 重叠区域会自动去重，相隔很远的多个矩形会自动按战区智能调配画笔。
PAINT_RECTS: List[Tuple[int, int, int, int]] = [
    # 在下方继续追加更多需要涂白的矩形 (xl, xr, yl, yr):
    #(0, 999, 0, 123),
    (0, 999, 450, 599),
    #(379, 599, 450, 597),
    #(600, 799, 450, 597),
]

# 目标颜色: #ffffff (R=255, G=255, B=255, A=255 -> 0xFFFFFFFF)
TARGET_COLOR = 0xFFFFFFFF

# 压测阶段 Token 总数与活动槽位上限 (32768)
TOTAL_TOKENS = 65536
ACTIVE_SLOTS = 4096

# 并发申领 Token 的 HTTP 协程数
TOKEN_FETCH_CONCURRENCY = 64

# 本地 Token 缓存文件 (重启脚本可瞬间加载已申领的 32768 个 Token)
TOKEN_CACHE_FILE = "tokens.bin"

# 打包发送间隔 (秒) 与 在途未确认记录数上限 (流控防 socket.send() 异常)
BATCH_INTERVAL_SEC = 0.020
MAX_IN_FLIGHT_RECORDS = 6144
MAX_PAINTS_PER_BATCH = 2048

# ==============================================================================
# 四级战术与声呐调度参数
# ==============================================================================
SECTOR_SIZE = 12                  # 战区网格大小 (8x8 像素为一个战术单元)
PEACE_SONAR_INTERVAL = 2.0       # 和平区：仅用少量 Token 维护声呐的间隔 (秒)
CONTEST_SONAR_INTERVAL = 0.30    # 交战区：刚涂白但热度未退时的声呐警戒间隔 (秒)
OVERWHELM_SCOUT_INTERVAL = 1.5   # 撤退观察区：少量 Token 观察敌情的探针间隔 (秒)

LOW_RESIST_THRESHOLD = 0.20      # 反击率低于 20% 视为“反抗很少”，赋予最高优先级
OVERWHELM_MIN_PAINTS = 6         # 判定“盖不过”的最少尝试落笔数
OVERWHELM_LOSS_RATIO = 0.65      # 判定“盖不过”的反击战损率阈值 (65% 落笔被瞬间盖回)
OVERWHELM_RECOVER_STREAK = 2     # 撤退区连续几次探针存活后重新调回主力反攻
COUNTERATTACK_WINDOW_SEC = 4.0   # 涂白后多少秒内被敌方改写算作“主动反击”
MAX_LOCK_WAIT_SEC = 1.0          # 跨区调兵允许提前锁定目标像素的最大剩余冷却秒数
# ==============================================================================


def pad4(n: int) -> int:
    return (n + 3) & ~3


def build_sonar_offsets(radius: int) -> List[Tuple[int, int]]:
    """按协议 §3.7.4 菱形顺序生成声呐的 A = 2R² + 2R + 1 个 (dx, dy) 偏移"""
    offsets: List[Tuple[int, int]] = []
    for dy in range(-radius, radius + 1):
        span = radius - abs(dy)
        for dx in range(-span, span + 1):
            offsets.append((dx, dy))
    return offsets


class Sector:
    """8x8 战术战区单元"""

    ST_LOW_RESIST = 0   # 第一优先级：非白且反抗很少（最高优快速收复区）
    ST_CONTESTED = 1    # 第二优先级：敌方覆盖频繁（集中调配更多 Token 压制）
    ST_PEACEFUL = 2     # 第三优先级：全白且无反抗（仅留少量 Token 维护声呐）
    ST_OVERWHELMED = 3  # 第四优先级：敌方反击太猛盖不过（调走主力，少量 Token 观察）

    def __init__(
        self,
        sec_id: int,
        ridxs: List[int],
        anchors: List[int],
        canary_pair: Tuple[int, int],
    ) -> None:
        self.sec_id = sec_id
        self.ridxs = ridxs
        self.anchors = anchors if anchors else [ridxs[0]]
        self.anchor_cursor = 0

        # 初始视为“非白且无反抗”，以最高优先级快速铺白
        self.state = self.ST_LOW_RESIST
        self.dirty_set: Set[int] = set(ridxs)

        # 敌情与反抗强度指标
        self.attack_heat: float = 0.0            # 敌方覆盖频率热度
        self.resistance_ema: float = 0.0         # 敌方反击率平滑值 (0.0 = 无反抗, 1.0 = 秒盖)
        self.window_paints: int = 0              # 当前统计窗口内我方成功落笔数
        self.window_counterattacks: float = 0.0  # 当前统计窗口内遭敌方快速反击次数
        self.same_tick_losses: int = 0           # 同 Tick 内被敌方秒盖次数

        self.next_probe_mono: float = 0.0
        self.canary_pair: Tuple[int, int] = canary_pair
        self.canary_toggle: int = 0
        self.last_canary_ridx: int = -1
        self.canary_survive_streak: int = 0

        self.ready_tokens: Deque[int] = deque()

    def next_anchor(self) -> int:
        ridx = self.anchors[self.anchor_cursor]
        self.anchor_cursor = (self.anchor_cursor + 1) % len(self.anchors)
        return ridx

    def next_canary(self) -> int:
        ridx = self.canary_pair[self.canary_toggle]
        self.canary_toggle ^= 1
        return ridx

    @property
    def priority_score(self) -> float:
        dirty_cnt = len(self.dirty_set)
        if self.state == self.ST_LOW_RESIST:
            # 最高优先级：非白且反抗极少，优先收复无防备区域
            easiness_bonus = (LOW_RESIST_THRESHOLD - self.resistance_ema) * 500.0
            return 1000.0 + dirty_cnt * 10.0 + easiness_bonus + self.attack_heat * 5.0
        elif self.state == self.ST_CONTESTED:
            # 次高优先级：敌方频繁覆盖，按覆盖热度调集更多 Token 争夺
            win_factor = max(0.1, 1.0 - self.resistance_ema)
            return 200.0 + self.attack_heat * 25.0 + dirty_cnt * 6.0 * win_factor
        return 0.0


class TokenManager:
    """并发申领 Token 与本地磁盘缓存"""

    def __init__(self, target_count: int) -> None:
        self.target_count = target_count
        self.queue: asyncio.Queue[bytes] = asyncio.Queue()
        self.total_ready = 0
        self._cache_fp = open(TOKEN_CACHE_FILE, "ab+")

    def load_cache(self) -> int:
        self._cache_fp.seek(0)
        data = self._cache_fp.read()
        count = len(data) // 16
        seen: Set[bytes] = set()
        for i in range(count):
            tok = data[i * 16 : (i + 1) * 16]
            if len(tok) == 16 and tok != b"\x00" * 16 and tok not in seen:
                seen.add(tok)
                self.queue.put_nowait(tok)
                if len(seen) >= self.target_count:
                    break
        self.total_ready = len(seen)
        if self.total_ready > 0:
            print(f"[*] 从本地缓存 {TOKEN_CACHE_FILE} 秒加载了 {self.total_ready} 个有效 Token")
        return self.total_ready

    def save_token(self, token: bytes) -> None:
        self._cache_fp.write(token)
        self._cache_fp.flush()

    def request_replacement(self) -> None:
        self.total_ready = max(0, self.total_ready - 1)

    async def fetch_worker(self, session: aiohttp.ClientSession) -> None:
        if FAKE_MODE:
            # 假服务端：直接生成随机 token，不请求 HTTP API
            while self.total_ready < self.target_count:
                if self.queue.qsize() > 500:
                    await asyncio.sleep(0.5)
                    continue
                self.total_ready += 1
                token_bytes = uuid.uuid4().bytes
                self.save_token(token_bytes)
                await self.queue.put(token_bytes)
                await asyncio.sleep(0)  # yield
            return

        url = f"{SERVER_HTTP}/api/paint-token"
        while True:
            if self.total_ready >= self.target_count:
                await asyncio.sleep(0.5)
                continue

            self.total_ready += 1
            uid = random.randint(100_000, 2_000_000_000)
            try:
                async with session.post(
                    url, json={"uid": uid}, timeout=aiohttp.ClientTimeout(total=8)
                ) as resp:
                    if resp.status == 200:
                        data = await resp.json()
                        token_bytes = uuid.UUID(data["paint_token"]).bytes
                        self.save_token(token_bytes)
                        await self.queue.put(token_bytes)
                    elif resp.status == 429:
                        self.total_ready -= 1
                        retry = float(resp.headers.get("Retry-After", "1.0"))
                        await asyncio.sleep(retry)
                    else:
                        self.total_ready -= 1
                        await asyncio.sleep(0.5)
            except Exception:
                self.total_ready -= 1
                await asyncio.sleep(0.5)


class TacticalPainter:
    """支持多矩形、32768 槽位、四级战术优先级与声呐调度的核心引擎"""

    TOK_EMPTY = 0
    TOK_COOLING = 1
    TOK_READY = 2
    TOK_IN_FLIGHT = 3

    def __init__(
        self,
        rects: List[Tuple[int, int, int, int]],
        total_tokens: int,
        token_mgr: TokenManager,
        board_w: int,
        board_h: int,
        c0_us: int,
        k_us: int,
        sonar_radius: int,
        max_slots: int,
    ) -> None:
        self.raw_rects = rects
        self.num_tokens = total_tokens
        self.token_mgr = token_mgr

        self.width = board_w
        self.height = board_h
        self.c0_sec = c0_us * 1e-6
        self.k_sec = k_us * 1e-6
        self.sonar_radius = sonar_radius
        self.max_slots = max_slots
        self.active_slots = min(ACTIVE_SLOTS, max_slots)
        self.max_paints_per_msg = 65536

        self.cctx = zstd.ZstdCompressor(level=1)
        self.dctx = zstd.ZstdDecompressor()
        self.color_pack_unit = struct.pack("<I", TARGET_COLOR)

        self._init_tactical_map()

        self.token_bytes: List[bytes] = [b""] * self.num_tokens
        self.token_state: List[int] = [self.TOK_EMPTY] * self.num_tokens
        self.token_slot: List[int] = [-1] * self.num_tokens
        self.token_sec: List[int] = [
            i % len(self.sectors) for i in range(self.num_tokens)
        ]
        self.token_brush_x: List[int] = [-1] * self.num_tokens
        self.token_brush_y: List[int] = [-1] * self.num_tokens
        self.token_last_mono: List[float] = [0.0] * self.num_tokens
        self.token_locked_ridx: List[int] = [-1] * self.num_tokens
        self.token_gen: List[int] = [0] * self.num_tokens

        # 预分配 65536 长度槽位表
        self.slot_token: List[int] = [-1] * 65536
        self.free_slots: Deque[int] = deque(range(self.active_slots))
        self.unslotted_tids: Deque[int] = deque()
        self.rr_slot: int = 0

        self.empty_tids: Deque[int] = deque(range(self.num_tokens))
        self.fresh_tokens: Deque[int] = deque()
        self.surplus_tokens: Deque[int] = deque()
        self.cooling_heap: List[Tuple[float, int, int]] = []
        self.pending_records: Deque[Tuple[int, int, int]] = deque()

        self.rules_ready = asyncio.Event()

        self.ready_token_count = 0
        self.ok_count = 0
        self.cooling_count = 0
        self.err_count = 0
        self.enemy_detections = 0

    def _init_tactical_map(self) -> None:
        """支持任意多个矩形的像素去重与全局 8x8 战区网格构建"""
        self.ridx_to_bidx: List[int] = []
        self.ridx_x: List[int] = []
        self.ridx_y: List[int] = []
        self.bidx_to_ridx: List[int] = [-1] * (self.width * self.height)

        self.normalized_rects: List[Tuple[int, int, int, int]] = []
        cell_ridxs: Dict[Tuple[int, int], List[int]] = {}
        cell_anchors: Dict[Tuple[int, int], List[int]] = {}

        for raw_xl, raw_xr, raw_yl, raw_yr in self.raw_rects:
            xl = max(0, min(raw_xl, raw_xr))
            xr = min(self.width - 1, max(raw_xl, raw_xr))
            yl = max(0, min(raw_yl, raw_yr))
            yr = min(self.height - 1, max(raw_yl, raw_yr))
            if xl > xr or yl > yr:
                continue
            self.normalized_rects.append((xl, xr, yl, yr))

            for y in range(yl, yr + 1):
                sy = y // SECTOR_SIZE
                for x in range(xl, xr + 1):
                    bidx = y * self.width + x
                    if self.bidx_to_ridx[bidx] != -1:
                        # 多个矩形重叠部分的像素自动去重
                        continue
                    sx = x // SECTOR_SIZE
                    cell_key = (sx, sy)

                    ridx = len(self.ridx_to_bidx)
                    self.ridx_to_bidx.append(bidx)
                    self.ridx_x.append(x)
                    self.ridx_y.append(y)
                    self.bidx_to_ridx[bidx] = ridx

                    if cell_key not in cell_ridxs:
                        cell_ridxs[cell_key] = []
                        cell_anchors[cell_key] = []
                    cell_ridxs[cell_key].append(ridx)

                    # 交错骑士步格点作为 R=2 声呐锚点
                    if (x + 2 * y) % 5 == 0:
                        cell_anchors[cell_key].append(ridx)

        self.num_pixels = len(self.ridx_to_bidx)
        if self.num_pixels == 0:
            raise ValueError("所有配置的矩形区域内均没有有效像素，请检查 PAINT_RECTS 或 Paintxl/xr/yl/yr！")

        self.ridx_to_sec: List[int] = [0] * self.num_pixels
        self.sectors: List[Sector] = []

        for cell_key in sorted(cell_ridxs.keys()):
            r_list = cell_ridxs[cell_key]
            a_list = cell_anchors[cell_key]
            sid = len(self.sectors)

            # 为该战区挑选一对间距在 1~2 格以内的双像素金丝雀探针
            canary_pair = (r_list[0], r_list[0])
            if len(r_list) > 1:
                x0, y0 = self.ridx_x[r_list[0]], self.ridx_y[r_list[0]]
                canary_pair = (r_list[0], r_list[1])
                for cand in r_list[1:]:
                    d = abs(self.ridx_x[cand] - x0) + abs(self.ridx_y[cand] - y0)
                    if 1 <= d <= max(1, self.sonar_radius):
                        canary_pair = (r_list[0], cand)
                        break

            sec = Sector(sid, r_list, a_list, canary_pair)
            self.sectors.append(sec)
            for ridx in r_list:
                self.ridx_to_sec[ridx] = sid

        self.px_color: List[int] = [0] * self.num_pixels
        self.px_last_white_mono: List[float] = [0.0] * self.num_pixels
        self.px_in_flight: List[bool] = [False] * self.num_pixels
        self.px_heat: List[float] = [0.0] * self.num_pixels

        self._rebuild_sonar_lookup(self.sonar_radius)

    def _rebuild_sonar_lookup(self, radius: int) -> None:
        self.sonar_radius = radius
        offsets = build_sonar_offsets(radius)
        self.sonar_area = len(offsets)
        self.sonar_center_j = self.sonar_area // 2

        w, h = self.width, self.height
        b2r = self.bidx_to_ridx
        neighbors: List[Tuple[Tuple[int, int], ...]] = []
        for ridx in range(self.num_pixels):
            cx = self.ridx_x[ridx]
            cy = self.ridx_y[ridx]
            nb_list: List[Tuple[int, int]] = []
            for j, (dx, dy) in enumerate(offsets):
                nx, ny = cx + dx, cy + dy
                if 0 <= nx < w and 0 <= ny < h:
                    nb_ridx = b2r[ny * w + nx]
                    if nb_ridx != -1:
                        nb_list.append((j, nb_ridx))
            neighbors.append(tuple(nb_list))
        self.ridx_sonar_neighbors = neighbors

    def reset_conn_state(self) -> None:
        self.rules_ready.clear()
        self.pending_records.clear()
        self.cooling_heap.clear()
        self.fresh_tokens.clear()
        self.surplus_tokens.clear()
        self.unslotted_tids.clear()
        for sec in self.sectors:
            sec.ready_tokens.clear()

        self.slot_token = [-1] * 65536
        self.free_slots = deque(range(self.active_slots))
        self.rr_slot = 0
        self.px_in_flight = [False] * self.num_pixels

        now_mono = time.monotonic()
        for tid in range(self.num_tokens):
            self.token_slot[tid] = -1
            self.token_locked_ridx[tid] = -1
            if self.token_bytes[tid]:
                self.unslotted_tids.append(tid)
                self._enqueue_cooling(tid, now_mono)
            else:
                self.token_state[tid] = self.TOK_EMPTY

    def _enqueue_cooling(self, tid: int, ready_mono: float) -> None:
        self.token_state[tid] = self.TOK_COOLING
        gen = self.token_gen[tid] + 1
        self.token_gen[tid] = gen
        heapq.heappush(self.cooling_heap, (ready_mono, tid, gen))

    def _discard_token(self, tid: int) -> None:
        s = self.token_slot[tid]
        if s != -1:
            self.slot_token[s] = -1
            self.token_slot[tid] = -1
            if s < self.active_slots:
                self.free_slots.append(s)
        ridx = self.token_locked_ridx[tid]
        if ridx != -1:
            self.px_in_flight[ridx] = False
            self.token_locked_ridx[tid] = -1
        if self.token_bytes[tid]:
            self.token_bytes[tid] = b""
            self.ready_token_count = max(0, self.ready_token_count - 1)
        self.token_state[tid] = self.TOK_EMPTY
        self.token_brush_x[tid] = -1
        self.token_brush_y[tid] = -1
        self.token_gen[tid] += 1
        self.empty_tids.append(tid)
        self.token_mgr.request_replacement()

    def token_wait_sec(self, tid: int, target_ridx: int, now_mono: float) -> float:
        bx = self.token_brush_x[tid]
        if bx == -1:
            return 0.0
        by = self.token_brush_y[tid]
        dist = abs(bx - self.ridx_x[target_ridx]) + abs(by - self.ridx_y[target_ridx])
        ready_at = self.token_last_mono[tid] + self.c0_sec + self.k_sec * dist + 0.004
        return ready_at - now_mono

    def encode_batch(
        self, binds: List[Tuple[int, bytes]], paints: List[Tuple[int, int]]
    ) -> bytes:
        nb = len(binds)
        np_ = len(paints)
        buf = bytearray()
        buf.extend(struct.pack("<BBHIII", 0x01, 1, 0, nb, np_, 0))

        if nb > 0:
            buf.extend(struct.pack(f"<{nb}H", *(b[0] for b in binds)))
            pad_b = pad4(2 * nb) - 2 * nb
            if pad_b:
                buf.extend(b"\x00" * pad_b)
            for _, tok in binds:
                buf.extend(tok)

        if np_ > 0:
            buf.extend(struct.pack(f"<{np_}H", *(p[0] for p in paints)))
            pad_p = pad4(2 * np_) - 2 * np_
            if pad_p:
                buf.extend(b"\x00" * pad_p)
            buf.extend(struct.pack(f"<{np_}I", *(p[1] for p in paints)))
            buf.extend(self.color_pack_unit * np_)

        return self.cctx.compress(bytes(buf))

    def handle_rules(self, payload: bytes) -> None:
        if len(payload) < 96:
            return
        (
            _type, _ver, _r1, w, h, sonar_r, _r2, _tps,
            c0, k, _pd, _pp, _es, _ee,
            max_slots, max_paints, _mr, _mb, _mmb, _mpb, _st
        ) = struct.unpack_from("<BBHHHHHIQQQQQQIIIIIIQ", payload, 0)

        self.c0_sec = c0 * 1e-6
        self.k_sec = k * 1e-6
        old_active = self.active_slots
        self.max_slots = max_slots
        self.active_slots = min(ACTIVE_SLOTS, max_slots)
        if self.active_slots > old_active:
            for s in range(old_active, self.active_slots):
                if self.slot_token[s] == -1:
                    self.free_slots.append(s)

        self.max_paints_per_msg = max_paints
        if sonar_r != self.sonar_radius:
            self._rebuild_sonar_lookup(sonar_r)
        self.rules_ready.set()

    def handle_tick(self, payload: bytes) -> None:
        _, _ver, radius, nr, _tick, nb, nk, ns, _ = struct.unpack_from(
            "<BBHIQIIII", payload, 0
        )
        if radius != self.sonar_radius:
            self._rebuild_sonar_lookup(radius)

        offset = 32
        offset += 12 * nb + pad4(2 * nb)

        res_status = struct.unpack_from(f"<{nr}B", payload, offset) if nr else ()
        offset += pad4(nr)

        res_value = struct.unpack_from(f"<{nr}I", payload, offset) if nr else ()
        offset += 4 * nr

        sonar_centers = struct.unpack_from(f"<{nk}I", payload, offset) if nk else ()
        offset += 4 * nk

        a = self.sonar_area
        sonar_colors = (
            struct.unpack_from(f"<{nk * a}I", payload, offset) if (nk and a) else ()
        )
        offset += 4 * nk * a

        lost_slots = struct.unpack_from(f"<{ns}H", payload, offset) if ns else ()

        now_mono = time.monotonic()
        bind_failed_tids: Set[int] = set()

        # 1. 处理绑定与绘画结果
        for status, val in zip(res_status, res_value):
            if not self.pending_records:
                break
            op_type, tid, arg = self.pending_records.popleft()

            if op_type == 0:  # UNBIND
                continue

            elif op_type == 1:  # BIND (arg = slot_id)
                if status == 0:
                    pass
                elif status == 6:  # IP_LIMIT
                    bind_failed_tids.add(tid)
                    if self.token_slot[tid] == arg:
                        self.token_slot[tid] = -1
                    self.slot_token[arg] = -1
                    if val > 0 and val < self.active_slots:
                        self.active_slots = val
                    elif self.active_slots > 256:
                        self.active_slots -= 1
                    self._enqueue_cooling(tid, now_mono + 0.02)
                else:  # BAD_PAINT_TOKEN / BANNED
                    self.err_count += 1
                    bind_failed_tids.add(tid)
                    self._discard_token(tid)

            elif op_type == 2:  # PAINT (arg = ridx)
                self.px_in_flight[arg] = False
                self.token_locked_ridx[tid] = -1

                if tid in bind_failed_tids:
                    self._enqueue_cooling(tid, now_mono)
                    continue

                if status == 0:  # OK
                    self.ok_count += 1
                    self.token_brush_x[tid] = self.ridx_x[arg]
                    self.token_brush_y[tid] = self.ridx_y[arg]
                    self.token_last_mono[tid] = now_mono
                    self.px_last_white_mono[arg] = now_mono
                    sec_id = self.ridx_to_sec[arg]
                    self.token_sec[tid] = sec_id
                    self.sectors[sec_id].window_paints += 1
                    self._enqueue_cooling(tid, now_mono + self.c0_sec)

                elif status == 1:  # COOLING
                    self.cooling_count += 1
                    self.token_locked_ridx[tid] = arg
                    self.px_in_flight[arg] = True
                    self._enqueue_cooling(tid, now_mono + val * 1e-6 + 0.003)

                elif status == 2:  # NO_PAINT_TOKEN
                    self.err_count += 1
                    s = self.token_slot[tid]
                    if s != -1:
                        self.slot_token[s] = -1
                        self.token_slot[tid] = -1
                        if s < self.active_slots:
                            self.free_slots.append(s)
                    self.unslotted_tids.append(tid)
                    self._enqueue_cooling(tid, now_mono)

                elif status == 4:  # BANNED
                    self.err_count += 1
                    self._discard_token(tid)

                elif status == 5:  # CLOSED
                    self._enqueue_cooling(tid, now_mono + 1.0)

        # 2. 解析实时落笔声呐
        center_j = self.sonar_center_j
        for k_idx, center_bidx in enumerate(sonar_centers):
            center_ridx = self.bidx_to_ridx[center_bidx]
            if center_ridx == -1:
                continue

            base = k_idx * a
            center_sec = self.sectors[self.ridx_to_sec[center_ridx]]

            # 若本战区处于强敌撤退态 (OVERWHELMED)，检查金丝雀探针像素是否存活
            prev_canary = center_sec.last_canary_ridx
            if (
                center_sec.state == Sector.ST_OVERWHELMED
                and prev_canary != -1
                and prev_canary != center_ridx
            ):
                for j, nb_ridx in self.ridx_sonar_neighbors[center_ridx]:
                    if nb_ridx == prev_canary:
                        c_canary = sonar_colors[base + j]
                        if c_canary == TARGET_COLOR:
                            center_sec.canary_survive_streak += 1
                        else:
                            center_sec.canary_survive_streak = 0
                            center_sec.attack_heat += 2.0
                        break

            for j, nb_ridx in self.ridx_sonar_neighbors[center_ridx]:
                c = sonar_colors[base + j]
                if c == 0:
                    continue
                nb_sec = self.sectors[self.ridx_to_sec[nb_ridx]]
                old_c = self.px_color[nb_ridx]

                if c == TARGET_COLOR:
                    self.px_color[nb_ridx] = TARGET_COLOR
                    self.px_last_white_mono[nb_ridx] = now_mono
                    nb_sec.dirty_set.discard(nb_ridx)
                    if j == center_j and nb_sec.state == Sector.ST_OVERWHELMED:
                        nb_sec.last_canary_ridx = center_ridx
                else:
                    self.px_color[nb_ridx] = c
                    nb_sec.dirty_set.add(nb_ridx)

                    if j == center_j:
                        # 同 Tick 内被敌方秒盖 -> 极强反抗
                        nb_sec.same_tick_losses += 1
                        nb_sec.window_counterattacks += 1.5
                        nb_sec.attack_heat += 3.0
                        self.px_heat[nb_ridx] += 3.0
                        self.enemy_detections += 1
                    elif old_c == TARGET_COLOR:
                        survive_sec = now_mono - self.px_last_white_mono[nb_ridx]
                        if survive_sec <= COUNTERATTACK_WINDOW_SEC:
                            nb_sec.window_counterattacks += 1.0
                            nb_sec.attack_heat += 2.0
                            self.px_heat[nb_ridx] += 2.0
                        else:
                            nb_sec.window_counterattacks += 0.15
                            nb_sec.attack_heat += 1.0
                            self.px_heat[nb_ridx] += 1.0
                        self.enemy_detections += 1
                    elif old_c != 0 and old_c != c:
                        nb_sec.attack_heat += 0.5

        # 3. 处理被释放的槽位
        for s in lost_slots:
            if s < len(self.slot_token):
                old_t = self.slot_token[s]
                if old_t != -1:
                    self.token_slot[old_t] = -1
                    self.slot_token[s] = -1
                    self.unslotted_tids.append(old_t)
                    if s < self.active_slots:
                        self.free_slots.append(s)

    def update_tactical_states(self) -> None:
        """每 0.25 秒评估并更新所有战区的四级状态机"""
        for sec in self.sectors:
            sec.attack_heat *= 0.82
            dirty_cnt = len(sec.dirty_set)
            total_px = len(sec.ridxs)

            if sec.window_paints > 0:
                inst_resist = min(1.0, sec.window_counterattacks / sec.window_paints)
                sec.resistance_ema = sec.resistance_ema * 0.4 + inst_resist * 0.6
            else:
                sec.resistance_ema *= 0.85

            if sec.state == Sector.ST_OVERWHELMED:
                if (
                    sec.canary_survive_streak >= OVERWHELM_RECOVER_STREAK
                    or (sec.attack_heat < 0.35 and sec.window_counterattacks == 0)
                ):
                    sec.resistance_ema = 0.05
                    sec.state = (
                        Sector.ST_LOW_RESIST if dirty_cnt > 0 else Sector.ST_CONTESTED
                    )
                    sec.canary_survive_streak = 0
                    sec.last_canary_ridx = -1

            else:
                is_overwhelmed = False
                if sec.window_paints >= OVERWHELM_MIN_PAINTS:
                    if (
                        sec.resistance_ema >= OVERWHELM_LOSS_RATIO
                        or sec.same_tick_losses >= 3
                    ) and dirty_cnt >= total_px * 0.35:
                        is_overwhelmed = True

                if is_overwhelmed:
                    sec.state = Sector.ST_OVERWHELMED
                    sec.canary_survive_streak = 0
                    sec.last_canary_ridx = -1
                    while len(sec.ready_tokens) > 1:
                        self.surplus_tokens.append(sec.ready_tokens.pop())

                elif dirty_cnt == 0 and sec.attack_heat < 0.5:
                    sec.state = Sector.ST_PEACEFUL
                    while len(sec.ready_tokens) > 2:
                        self.surplus_tokens.append(sec.ready_tokens.pop())

                elif dirty_cnt > 0 and sec.resistance_ema < LOW_RESIST_THRESHOLD:
                    sec.state = Sector.ST_LOW_RESIST

                else:
                    sec.state = Sector.ST_CONTESTED

            sec.window_paints = 0
            sec.window_counterattacks = 0.0
            sec.same_tick_losses = 0

    def _assign_token_for(
        self, sec: Sector, target_ridx: int, now_mono: float, allow_reinforce: bool
    ) -> Optional[int]:
        """
        为多矩形战区挑选画笔：
        1. 优先使用本战区驻留画笔；
        2. 其次派遣从未落笔的新画笔 (全图任意矩形 0 距离延迟)；
        3. 最后从机动预备队中挑选已蓄满曼哈顿半径 (wait <= MAX_LOCK_WAIT_SEC) 的画笔跨区支援，
           避免远距离矩形调兵长时间锁死目标像素。
        """
        q = sec.ready_tokens
        if q:
            scan_n = min(len(q), 16)
            best_tid = -1
            best_wait = 999999.0
            for _ in range(scan_n):
                tid = q.popleft()
                if self.token_state[tid] != self.TOK_READY:
                    continue
                wait = self.token_wait_sec(tid, target_ridx, now_mono)
                if wait <= 0.0:
                    if best_tid != -1:
                        q.appendleft(best_tid)
                    return tid
                if wait < best_wait:
                    if best_tid != -1:
                        q.append(best_tid)
                    best_tid = tid
                    best_wait = wait
                else:
                    q.append(tid)

            if best_tid != -1:
                if best_wait <= MAX_LOCK_WAIT_SEC:
                    self.token_locked_ridx[best_tid] = target_ridx
                    self.px_in_flight[target_ridx] = True
                    self._enqueue_cooling(best_tid, now_mono + best_wait)
                    return None
                else:
                    q.appendleft(best_tid)

        if not allow_reinforce:
            return None

        # 增援 1：从未落笔的新 Token (全图 0 距离冷却)
        while self.fresh_tokens:
            tid = self.fresh_tokens.popleft()
            if self.token_state[tid] == self.TOK_READY:
                self.token_sec[tid] = sec.sec_id
                return tid

        # 增援 2：从全局机动预备队中挑选距离冷却已就绪或接近就绪的画笔
        sq = self.surplus_tokens
        if sq:
            scan_n = min(len(sq), 32)
            best_tid = -1
            best_wait = 999999.0
            for _ in range(scan_n):
                tid = sq.popleft()
                if self.token_state[tid] != self.TOK_READY:
                    continue
                wait = self.token_wait_sec(tid, target_ridx, now_mono)
                if wait <= 0.0:
                    if best_tid != -1:
                        sq.appendleft(best_tid)
                    self.token_sec[tid] = sec.sec_id
                    return tid
                if wait < best_wait:
                    if best_tid != -1:
                        sq.append(best_tid)
                    best_tid = tid
                    best_wait = wait
                else:
                    sq.append(tid)

            if best_tid != -1:
                if best_wait <= MAX_LOCK_WAIT_SEC:
                    self.token_sec[best_tid] = sec.sec_id
                    self.token_locked_ridx[best_tid] = target_ridx
                    self.px_in_flight[target_ridx] = True
                    self._enqueue_cooling(best_tid, now_mono + best_wait)
                else:
                    # 距离较远，放回预备队继续静默扩大可达菱形半径，不提前锁死目标像素
                    sq.append(best_tid)
        return None

    async def recv_loop(self, ws: aiohttp.ClientWebSocketResponse) -> None:
        async for msg in ws:
            if msg.type == aiohttp.WSMsgType.BINARY:
                payload = self.dctx.decompress(
                    msg.data, max_output_size=16 * 1024 * 1024
                )
                if not payload:
                    continue
                t = payload[0]
                if t == 0x81:  # TICK
                    self.handle_tick(payload)
                elif t == 0x84:  # RULES
                    self.handle_rules(payload)
            elif msg.type in (
                aiohttp.WSMsgType.CLOSE,
                aiohttp.WSMsgType.CLOSED,
                aiohttp.WSMsgType.ERROR,
            ):
                print(f"[!] WebSocket 收到关闭帧: code={ws.close_code}, extra={msg.extra}")
                break

    async def send_loop(self, ws: aiohttp.ClientWebSocketResponse) -> None:
        await self.rules_ready.wait()
        heap = self.cooling_heap
        zero_token = b"\x00" * 16
        last_tactic_eval = time.monotonic()

        while not ws.closed:
            t0 = time.monotonic()
            now_mono = t0

            if now_mono - last_tactic_eval >= 0.25:
                self.update_tactical_states()
                last_tactic_eval = now_mono

            # 背压流控，防止底层 Socket 缓冲区溢出
            transport = getattr(ws._writer, "transport", None)
            write_buf_size = transport.get_write_buffer_size() if transport else 0
            if (
                len(self.pending_records) >= MAX_IN_FLIGHT_RECORDS
                or write_buf_size > 262144
            ):
                await asyncio.sleep(0.008)
                continue

            # 1. 装载新申领到的 Token
            while self.empty_tids and not self.token_mgr.queue.empty():
                tid = self.empty_tids.popleft()
                tok = self.token_mgr.queue.get_nowait()
                self.token_bytes[tid] = tok
                self.token_state[tid] = self.TOK_READY
                self.ready_token_count += 1
                self.fresh_tokens.append(tid)
                self.unslotted_tids.append(tid)

            # 2. 弹出冷却完毕的 Token
            ready_tasks: List[Tuple[int, int]] = []
            while (
                heap
                and heap[0][0] <= now_mono
                and len(ready_tasks) < MAX_PAINTS_PER_BATCH
            ):
                _ready_t, tid, gen = heapq.heappop(heap)
                if (
                    self.token_state[tid] != self.TOK_COOLING
                    or self.token_gen[tid] != gen
                ):
                    continue

                locked_ridx = self.token_locked_ridx[tid]
                if locked_ridx != -1:
                    sec = self.sectors[self.ridx_to_sec[locked_ridx]]
                    if (
                        sec.state == Sector.ST_OVERWHELMED
                        and locked_ridx not in sec.canary_pair
                    ):
                        self.px_in_flight[locked_ridx] = False
                        self.token_locked_ridx[tid] = -1
                        self.token_state[tid] = self.TOK_READY
                        self.surplus_tokens.append(tid)
                    else:
                        self.token_state[tid] = self.TOK_IN_FLIGHT
                        ready_tasks.append((tid, locked_ridx))
                else:
                    self.token_state[tid] = self.TOK_READY
                    if self.token_brush_x[tid] == -1:
                        self.fresh_tokens.append(tid)
                    else:
                        sec = self.sectors[self.token_sec[tid]]
                        if sec.state == Sector.ST_OVERWHELMED and len(sec.ready_tokens) >= 1:
                            self.surplus_tokens.append(tid)
                        elif sec.state == Sector.ST_PEACEFUL and len(sec.ready_tokens) >= 2:
                            self.surplus_tokens.append(tid)
                        else:
                            sec.ready_tokens.append(tid)

            # 3. 按四级战术优先级分配绘画任务
            # (A) 低优先级区：和平区 (PEACEFUL) 维护声呐 & 撤退区 (OVERWHELMED) 探针观察
            for sec in self.sectors:
                if sec.state == Sector.ST_PEACEFUL:
                    while len(sec.ready_tokens) > 2:
                        self.surplus_tokens.append(sec.ready_tokens.pop())
                    if now_mono >= sec.next_probe_mono:
                        ridx = sec.next_anchor()
                        if not self.px_in_flight[ridx]:
                            tid = self._assign_token_for(
                                sec, ridx, now_mono, allow_reinforce=False
                            )
                            if tid is not None:
                                self.token_state[tid] = self.TOK_IN_FLIGHT
                                self.token_locked_ridx[tid] = ridx
                                self.px_in_flight[ridx] = True
                                ready_tasks.append((tid, ridx))
                                sec.next_probe_mono = now_mono + PEACE_SONAR_INTERVAL

                elif sec.state == Sector.ST_OVERWHELMED:
                    while len(sec.ready_tokens) > 1:
                        self.surplus_tokens.append(sec.ready_tokens.pop())
                    if now_mono >= sec.next_probe_mono:
                        ridx = sec.next_canary()
                        if not self.px_in_flight[ridx]:
                            tid = self._assign_token_for(
                                sec, ridx, now_mono, allow_reinforce=True
                            )
                            if tid is not None:
                                self.token_state[tid] = self.TOK_IN_FLIGHT
                                self.token_locked_ridx[tid] = ridx
                                self.px_in_flight[ridx] = True
                                ready_tasks.append((tid, ridx))
                                sec.next_probe_mono = now_mono + OVERWHELM_SCOUT_INTERVAL

            # (B) 高优先级区：先排 LOW_RESIST (非白且少反抗，1000+分)，再排 CONTESTED (激战增援，200+分)
            active_secs = [
                s
                for s in self.sectors
                if s.state in (Sector.ST_LOW_RESIST, Sector.ST_CONTESTED)
            ]
            active_secs.sort(key=lambda s: s.priority_score, reverse=True)

            for sec in active_secs:
                if len(ready_tasks) >= MAX_PAINTS_PER_BATCH:
                    break
                if sec.dirty_set:
                    if (
                        not sec.ready_tokens
                        and not self.fresh_tokens
                        and not self.surplus_tokens
                    ):
                        continue
                    candidates = sorted(
                        (r for r in sec.dirty_set if not self.px_in_flight[r]),
                        key=lambda r: self.px_heat[r],
                        reverse=True,
                    )
                    for ridx in candidates:
                        if len(ready_tasks) >= MAX_PAINTS_PER_BATCH:
                            break
                        if (
                            not sec.ready_tokens
                            and not self.fresh_tokens
                            and not self.surplus_tokens
                        ):
                            break
                        tid = self._assign_token_for(
                            sec, ridx, now_mono, allow_reinforce=True
                        )
                        if tid is not None:
                            self.token_state[tid] = self.TOK_IN_FLIGHT
                            self.token_locked_ridx[tid] = ridx
                            self.px_in_flight[ridx] = True
                            ready_tasks.append((tid, ridx))
                elif now_mono >= sec.next_probe_mono:
                    ridx = sec.next_anchor()
                    if not self.px_in_flight[ridx]:
                        tid = self._assign_token_for(
                            sec, ridx, now_mono, allow_reinforce=False
                        )
                        if tid is not None:
                            self.token_state[tid] = self.TOK_IN_FLIGHT
                            self.token_locked_ridx[tid] = ridx
                            self.px_in_flight[ridx] = True
                            ready_tasks.append((tid, ridx))
                            sec.next_probe_mono = now_mono + CONTEST_SONAR_INTERVAL

            # 4. 槽位分配与空闲槽位预绑定 (32768 槽位支持)
            unbinds: List[Tuple[int, bytes]] = []
            new_binds: List[Tuple[int, bytes]] = []
            paints: List[Tuple[int, int]] = []

            unbind_recs: List[Tuple[int, int, int]] = []
            bind_recs: List[Tuple[int, int, int]] = []
            paint_recs: List[Tuple[int, int, int]] = []

            used_slots: Set[int] = set()
            for tid, _ in ready_tasks:
                s = self.token_slot[tid]
                if 0 <= s < self.active_slots:
                    used_slots.add(s)

            act_slots = self.active_slots
            rr = self.rr_slot

            for tid, ridx in ready_tasks:
                s = self.token_slot[tid]
                if s < 0 or s >= act_slots:
                    if len(unbinds) + len(new_binds) + 2 > self.max_slots:
                        self._enqueue_cooling(tid, now_mono)
                        continue

                    if self.free_slots:
                        s = self.free_slots.popleft()
                        used_slots.add(s)
                    else:
                        while rr in used_slots:
                            rr = (rr + 1) % act_slots
                        s = rr
                        rr = (rr + 1) % act_slots
                        used_slots.add(s)

                    old_tid = self.slot_token[s]
                    if old_tid != -1:
                        self.token_slot[old_tid] = -1
                        unbinds.append((s, zero_token))
                        unbind_recs.append((0, old_tid, s))

                    self.slot_token[s] = tid
                    self.token_slot[tid] = s
                    new_binds.append((s, self.token_bytes[tid]))
                    bind_recs.append((1, tid, s))

                bidx = self.ridx_to_bidx[ridx]
                paints.append((s, bidx))
                paint_recs.append((2, tid, ridx))

            self.rr_slot = rr

            # 空闲带宽预绑定
            while (
                self.free_slots
                and self.unslotted_tids
                and len(unbinds) + len(new_binds) < min(512, self.max_slots)
            ):
                tid = self.unslotted_tids.popleft()
                if self.token_slot[tid] == -1 and self.token_bytes[tid]:
                    s = self.free_slots.popleft()
                    self.slot_token[s] = tid
                    self.token_slot[tid] = s
                    new_binds.append((s, self.token_bytes[tid]))
                    bind_recs.append((1, tid, s))

            binds = unbinds + new_binds

            if (binds or paints) and not ws.closed:
                self.pending_records.extend(unbind_recs)
                self.pending_records.extend(bind_recs)
                self.pending_records.extend(paint_recs)
                frame = self.encode_batch(binds, paints)
                try:
                    await ws.send_bytes(frame)
                except Exception as e:
                    print(f"[!] 发送帧异常 ({e})，准备重连...")
                    break

            elapsed = time.monotonic() - t0
            if elapsed < BATCH_INTERVAL_SEC:
                await asyncio.sleep(BATCH_INTERVAL_SEC - elapsed)

    async def run_forever(self, ws_session: aiohttp.ClientSession) -> None:
        while True:
            self.reset_conn_state()
            try:
                ws_url = (
                    f"wss://{FAKE_HOST}:{FAKE_PORT}/ws?public=0"
                    if FAKE_MODE
                    else SERVER_WS
                )
                ssl_arg = False if FAKE_MODE else True
                async with ws_session.ws_connect(
                    ws_url, autoping=True, max_msg_size=16 * 1024 * 1024, ssl=ssl_arg
                ) as ws:
                    recv_t = asyncio.create_task(self.recv_loop(ws))
                    send_t = asyncio.create_task(self.send_loop(ws))
                    done, pending = await asyncio.wait(
                        [recv_t, send_t], return_when=asyncio.FIRST_COMPLETED
                    )
                    for t in pending:
                        t.cancel()
            except Exception as e:
                print(f"[!] WebSocket 连接断开 ({e})，2秒后重连...")
            await asyncio.sleep(2.0)


async def main() -> None:
    # 解析命令行参数
    parser = argparse.ArgumentParser(description="Ikapb 压测脚本")
    parser.add_argument("--fake", action="store_true", help="适配假服务端模式")
    parser.add_argument("--fake-host", default="127.0.0.1", help="假服务端监听地址（默认 127.0.0.1）")
    parser.add_argument("--fake-port", type=int, default=18443, help="假服务端监听端口（默认 18443）")
    parser.add_argument("--no-ssl-verify", action="store_true", help="跳过 SSL 证书验证（假服务端用）")
    args = parser.parse_args()

    global FAKE_MODE, FAKE_HOST, FAKE_PORT, SSL_VERIFY
    if args.fake:
        FAKE_MODE = True
        FAKE_HOST = args.fake_host
        FAKE_PORT = args.fake_port
        if args.no_ssl_verify:
            SSL_VERIFY = False

    # 汇总配置的矩形列表（若 PAINT_RECTS 为空则回退使用 Paintxl/xr/yl/yr）
    target_rects = (
        list(PAINT_RECTS)
        if PAINT_RECTS
        else [(Paintxl, Paintxr, Paintyl, Paintyr)]
    )

    http_conn = aiohttp.TCPConnector(limit=128, ssl=SSL_VERIFY)
    ws_conn = aiohttp.TCPConnector(limit=4)
    async with aiohttp.ClientSession(connector=http_conn) as http_session, aiohttp.ClientSession(
        connector=ws_conn
    ) as ws_session:
        if FAKE_MODE:
            print(f"[*] 伪服务端模式：连接 {FAKE_HOST}:{FAKE_PORT}")
            # 伪服务端不实现 /api/meta，使用固定参数或从 WS RULES 读取
            # 这里使用固定的小画布参数，便于快速启动
            board_w, board_h = 32, 32
            c0_us, k_us = 500000, 5000  # 0.5s 基础CD，5ms/px
            sonar_r = 2
            max_slots = 64
            print(
                f"[*] 固定参数: 画布={board_w}x{board_h}, "
                f"基础CD={c0_us/1e6:.2f}s, 距离CD={k_us/1e6:.2f}s/px, "
                f"声呐半径={sonar_r}, 槽位上限={max_slots}"
            )
        else:
            print(f"[*] 正在请求 {SERVER_HTTP}/api/meta ...")
            async with http_session.get(f"{SERVER_HTTP}/api/meta") as resp:
                meta = await resp.json()

            board_w = meta["board"]["width"]
            board_h = meta["board"]["height"]
            c0_us = meta["rules"]["cooldown_base_us"]
            k_us = meta["rules"]["cooldown_per_px_us"]
            sonar_r = meta["rules"]["sonar_radius_px"]
            max_slots = meta["limits"]["max_slots"]

            print(
                f"[*] 服务器参数: 画布={board_w}x{board_h}, "
                f"基础CD={c0_us/1e6:.2f}s, 距离CD={k_us/1e6:.2f}s/px, "
                f"声呐半径={sonar_r}, 槽位上限={max_slots}"
            )

        total_tokens = max(1, TOTAL_TOKENS)
        token_mgr = TokenManager(total_tokens)
        token_mgr.load_cache()
        fetch_tasks = [
            asyncio.create_task(token_mgr.fetch_worker(http_session))
            for _ in range(TOKEN_FETCH_CONCURRENCY)
        ]

        painter = TacticalPainter(
            target_rects,
            total_tokens,
            token_mgr,
            board_w,
            board_h,
            c0_us,
            k_us,
            sonar_r,
            max_slots,
        )
        ws_task = asyncio.create_task(painter.run_forever(ws_session))

        rects_desc = ", ".join(
            f"({xl},{yl})~({xr},{yr})" for xl, xr, yl, yr in painter.normalized_rects
        )
        print(
            f"[*] 目标矩形数: {len(painter.normalized_rects)} 个 [{rects_desc}] | "
            f"去重后总像素: {painter.num_pixels}, 划分为 {len(painter.sectors)} 个战术战区 | "
            f"Token池: {total_tokens} (活动槽位上限: {painter.active_slots})"
        )

        last_ok = 0
        last_time = time.monotonic()
        while True:
            await asyncio.sleep(1.0)
            now = time.monotonic()
            dt = now - last_time
            speed = (painter.ok_count - last_ok) / dt if dt > 0 else 0.0
            bound_slots = sum(
                1 for s in range(painter.active_slots) if painter.slot_token[s] != -1
            )

            n_low_res = sum(
                1 for s in painter.sectors if s.state == Sector.ST_LOW_RESIST
            )
            n_contest = sum(
                1 for s in painter.sectors if s.state == Sector.ST_CONTESTED
            )
            n_peace = sum(1 for s in painter.sectors if s.state == Sector.ST_PEACEFUL)
            n_overwhelm = sum(
                1 for s in painter.sectors if s.state == Sector.ST_OVERWHELMED
            )
            total_dirty = sum(len(s.dirty_set) for s in painter.sectors)

            print(
                f"[监控] Token:{painter.ready_token_count}/{total_tokens} "
                f"(槽位:{bound_slots}/{painter.active_slots}) | "
                f"战区[软柿子:{n_low_res} 激战:{n_contest} 巡逻:{n_peace} 撤退:{n_overwhelm}] | "
                f"待涂:{total_dirty}px | 速率:{speed:.1f}笔/s | "
                f"OK:{painter.ok_count} 敌情:{painter.enemy_detections} COOL:{painter.cooling_count}"
            )
            last_ok = painter.ok_count
            last_time = now


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        print("\n[*] 压测脚本已安全停止。")
