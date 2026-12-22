#!/usr/bin/env python3
"""scheduler-eval 结果综合量化 + 可视化报告。

输入：一个或多个 `./scheduler-eval --csv <file>` 产生的 CSV（多个文件视为重复
运行 / 不同 seed，自动聚合为均值与标准差）。

输出：
  * 终端摘要（每个场景/槽位组的排名与总分）
  * `--html <file>` 单文件 HTML 报告（内联 CSS/SVG，无外部依赖）：
      - 综合评分表 + 各维度得分
      - 维度得分条形图 / 雷达图
      - 关键原始指标对比
      - 多槽位配置热力总览（当 CSV 含多组槽位配置时）
      - 评分模型说明
  * `--csv <file>` 评分明细 CSV

评分模型（0~1，最后乘 100）：
  每个 (scenario, paint_slots, repair_slots, sonar_slots, scale) 为一评分组，
  组内各调度器按维度归一化，再加权几何平均（对短板敏感）。

  反对数稳健 Z（v2，默认）：
    * cost/gain 等比例尺度指标先取对数：cost 用 y=-ln(x)，gain 用 y=ln(x)，
      使「快 2 倍 / 慢 2 倍」对称，压缩长尾；
    * 以组内中位数 median(y) 为中心、MAD/IQR 为尺度（下限 LOG_FLOOR），
      得 z=(y-median)/scale 并截断到 ±Z_CLIP，score = sigmoid(LOGIT_K*z)；
      单点异常/极端离群值不再主导整组分数，且全维度量纲一致；
    * 所有候选同值（退化）时统一记 1.0；缺失值记 0.0；
    * 百分比/比例/次数类指标（invert_pct/gain_pct/frac/abs_inv）本身已有
      绝对 0~1 语义，保持绝对映射，不再做组内相对归一化。

  通用维度：throughput(ok/s), cool_eff(冷却), noop_eff(空转), locality(平均跳距)
  fill  专属：fill_speed, fill_t90
  attack专属：repair_mean, repair_p95, repair_out, coverage(声呐覆盖%)
  burst 专属：burst_mean, burst_max, unrecovered
  hotspot / wipe / collapse 专属：与 burst 同构（局部方块 / 大面积随机覆盖 / 开局一次性重创的恢复率与恢复时间）

权重在脚本顶部 COMMON_DIMS / SCENARIO_DIMS 中，可按自己的目标调整。
"""

import argparse
import csv
import html
import math
import statistics
import sys
from collections import defaultdict
from datetime import datetime

# ---------------------------------------------------------------------------
# 指标定义
# ---------------------------------------------------------------------------
COMMON_DIMS = [
    # (key, label, kind, weight, unit, getter, cover)
    # kind: cost(越小越好) / gain(越大越好) —— 两者走反对数稳健 Z 归一化
    #       invert_pct(1-x/100) / gain_pct(x/100) / frac(绝对 0..1)
    #       / abs_inv(1/(1+x)) —— 保留绝对语义
    # cover: 可选覆盖因子 0..1，乘在归一化得分上（防止“修得少反而均值低”）
    ("throughput", "吞吐 ok/s", "gain", 1.0, "ops/s",
     lambda r: r.get("ok_per_s"), None),
    ("cool_eff", "冷却效率", "invert_pct", 0.6, "%",
     lambda r: r.get("cool_pct"), None),
    ("noop_eff", "空转效率", "invert_pct", 0.6, "%",
     lambda r: r.get("noop_pct"), None),
    ("locality", "局部性", "cost", 0.6, "hop",
     lambda r: r.get("avg_hop"), None),
]


def _repair_cover(r):
    """战损被恢复的比例：修得越少，延迟分越不能拿满。"""
    if r.get("corruptions", 0) <= 0:
        return 0.0
    return min(1.0, r["repair_n"] / r["corruptions"])


def _burst_cover(r):
    total = r.get("burst_n", 0) + r.get("burst_unrecovered", 0)
    if total <= 0:
        return 0.0
    return min(1.0, r["burst_n"] / total)


SCENARIO_DIMS = {
    "fill": [
        ("fill_speed", "铺满耗时", "cost", 1.2, "ms",
         lambda r: r.get("fill_ms") if r.get("completed", 0) >= 0.5 else None,
         None),
        ("fill_t90", "铺满 p90", "cost", 0.5, "ms",
         lambda r: r.get("fill90_ms") if r.get("completed", 0) >= 0.5 else None,
         None),
    ],
    "attack": [
        ("resolved", "战损恢复率", "frac", 1.3, "ratio",
         lambda r: (max(0.0, 1.0 - r["dirty_end"] / r["corruptions"])
                    if r.get("corruptions", 0) > 0 else None), None),
        ("repair_mean", "修复均值", "cost", 0.8, "ms",
         lambda r: r.get("repair_mean_ms") if r.get("repair_n", 0) > 0 else None,
         _repair_cover),
        ("repair_p95", "修复 p95", "cost", 0.8, "ms",
         lambda r: r.get("repair_p95_ms") if r.get("repair_n", 0) > 0 else None,
         _repair_cover),
        ("repair_out", "修复槽产出", "gain", 0.6, "ops",
         lambda r: r.get("ok_repair"), None),
        ("coverage", "声呐覆盖", "gain_pct", 0.4, "%",
         lambda r: r.get("sonar_known_pct"), None),
    ],
    "burst": [
        ("resolved", "爆发恢复率", "frac", 1.4, "ratio",
         lambda r: (r["burst_n"] / (r["burst_n"] + r["burst_unrecovered"])
                    if (r.get("burst_n", 0) + r.get("burst_unrecovered", 0)) > 0
                    else None), None),
        ("burst_mean", "爆发恢复均值", "cost", 0.8, "ms",
         lambda r: r.get("burst_mean_ms") if r.get("burst_n", 0) > 0 else None,
         _burst_cover),
        ("burst_max", "爆发恢复最大", "cost", 0.6, "ms",
         lambda r: r.get("burst_max_ms") if r.get("burst_n", 0) > 0 else None,
         _burst_cover),
        ("unrecovered", "未恢复爆发", "abs_inv", 1.0, "次",
         lambda r: r.get("burst_unrecovered"), None),
    ],
    "hotspot": [
        ("resolved", "热点恢复率", "frac", 1.4, "ratio",
         lambda r: (r["burst_n"] / (r["burst_n"] + r["burst_unrecovered"])
                    if (r.get("burst_n", 0) + r.get("burst_unrecovered", 0)) > 0
                    else None), None),
        ("burst_mean", "热点恢复均值", "cost", 0.8, "ms",
         lambda r: r.get("burst_mean_ms") if r.get("burst_n", 0) > 0 else None,
         _burst_cover),
        ("burst_max", "热点恢复最大", "cost", 0.6, "ms",
         lambda r: r.get("burst_max_ms") if r.get("burst_n", 0) > 0 else None,
         _burst_cover),
        ("unrecovered", "未恢复热点", "abs_inv", 1.0, "次",
         lambda r: r.get("burst_unrecovered"), None),
    ],
    "wipe": [
        ("resolved", "大覆盖恢复率", "frac", 1.4, "ratio",
         lambda r: (r["burst_n"] / (r["burst_n"] + r["burst_unrecovered"])
                    if (r.get("burst_n", 0) + r.get("burst_unrecovered", 0)) > 0
                    else None), None),
        ("burst_mean", "大覆盖恢复均值", "cost", 0.8, "ms",
         lambda r: r.get("burst_mean_ms") if r.get("burst_n", 0) > 0 else None,
         _burst_cover),
        ("burst_max", "大覆盖恢复最大", "cost", 0.6, "ms",
         lambda r: r.get("burst_max_ms") if r.get("burst_n", 0) > 0 else None,
         _burst_cover),
        ("unrecovered", "未恢复大覆盖", "abs_inv", 1.0, "次",
         lambda r: r.get("burst_unrecovered"), None),
    ],
    "collapse": [
        ("resolved", "重创恢复率", "frac", 2.4, "ratio",
         lambda r: (r["burst_n"] / (r["burst_n"] + r["burst_unrecovered"])
                    if (r.get("burst_n", 0) + r.get("burst_unrecovered", 0)) > 0
                    else None), None),
        ("burst_mean", "重创恢复时长", "cost", 1.4, "ms",
         lambda r: r.get("burst_mean_ms") if r.get("burst_n", 0) > 0 else None,
         _burst_cover),
        ("burst_max", "重创恢复上限", "cost", 0.6, "ms",
         lambda r: r.get("burst_max_ms") if r.get("burst_n", 0) > 0 else None,
         _burst_cover),
        ("unrecovered", "未恢复重创", "abs_inv", 1.2, "次",
         lambda r: r.get("burst_unrecovered"), None),
        ("dirty_avg", "重创脏像素均值", "cost", 1.2, "px",
         lambda r: (r.get("dirty_avg")
                    if r.get("corruptions", 0) > 0 else None), None),
    ],
}

# 维护导向（attack）维度权重覆盖：主要抓战损恢复率、修复延迟与产出，
# 弱化吞吐/局部性/空转等偏首遍效率的通用指标（其余维度沿用原权重）。
SCENARIO_WEIGHT_OVERRIDES = {
    "attack": {
        "throughput": 0.4,
        "cool_eff": 0.1,
        "noop_eff": 0.3,
        "locality": 0.2,
        "resolved": 3.0,
        "repair_mean": 1.5,
        "repair_p95": 1.5,
        "repair_out": 0.4,
        "coverage": 0.3,
    },
    "hotspot": {
        "throughput": 0.4,
        "cool_eff": 0.1,
        "noop_eff": 0.3,
        "locality": 0.2,
        "resolved": 2.0,
        "burst_mean": 1.2,
        "burst_max": 0.8,
        "unrecovered": 1.2,
    },
    "wipe": {
        "throughput": 0.4,
        "cool_eff": 0.1,
        "noop_eff": 0.3,
        "locality": 0.2,
        "resolved": 2.0,
        "burst_mean": 1.2,
        "burst_max": 0.8,
        "unrecovered": 1.2,
    },
    # 重创恢复：一次性大面积损坏后能否尽快回到全图正确，
    # 重点看恢复率、恢复时长与整窗脏像素面积（平均积压）。
    "collapse": {
        "throughput": 0.4,
        "cool_eff": 0.1,
        "noop_eff": 0.2,
        "locality": 0.2,
        "resolved": 2.4,
        "burst_mean": 1.4,
        "burst_max": 0.6,
        "unrecovered": 1.2,
        "dirty_avg": 1.2,
    },
}


# 每个场景的“关键原始指标”明细表列： (字段, 标签, 格式)
KEY_FIELDS = {
    "fill": [
        ("completed", "完成", "{:.0f}"),
        ("fill_ms", "fill_ms", "{:.0f}"),
        ("fill50_ms", "t50_ms", "{:.0f}"),
        ("fill90_ms", "t90_ms", "{:.0f}"),
        ("ok_per_s", "ok/s", "{:.2f}"),
        ("cool_pct", "cool%", "{:.1f}"),
        ("noop_pct", "noop%", "{:.1f}"),
        ("avg_hop", "hop", "{:.2f}"),
        ("ok_paint", "ok_paint", "{:.0f}"),
        ("bind_failures", "bind_fail", "{:.0f}"),
    ],
    "attack": [
        ("repair_n", "repair_n", "{:.0f}"),
        ("repair_mean_ms", "mean_ms", "{:.0f}"),
        ("repair_p95_ms", "p95_ms", "{:.0f}"),
        ("dirty_end", "dirty_end", "{:.0f}"),
        ("dirty_avg", "dirty_avg", "{:.1f}"),
        ("ok_paint", "ok_paint", "{:.0f}"),
        ("ok_repair", "ok_repair", "{:.0f}"),
        ("ok_sonar", "ok_sonar", "{:.0f}"),
        ("noop_pct", "noop%", "{:.1f}"),
        ("sonar_known_pct", "sonar%", "{:.0f}"),
        ("ok_per_s", "ok/s", "{:.2f}"),
        ("avg_hop", "hop", "{:.2f}"),
    ],
    "burst": [
        ("burst_n", "burst_n", "{:.0f}"),
        ("burst_mean_ms", "mean_ms", "{:.0f}"),
        ("burst_max_ms", "max_ms", "{:.0f}"),
        ("burst_unrecovered", "unrecov", "{:.0f}"),
        ("dirty_end", "dirty_end", "{:.0f}"),
        ("ok_repair", "ok_repair", "{:.0f}"),
        ("ok_sonar", "ok_sonar", "{:.0f}"),
        ("noop_pct", "noop%", "{:.1f}"),
        ("ok_per_s", "ok/s", "{:.2f}"),
        ("avg_hop", "hop", "{:.2f}"),
    ],
}

PALETTE = {
    "classic": "#d97706",
    "newsch1122": "#2563eb",
    "roundrobin": "#059669",
    "naive": "#64748b",
    "singlepool": "#7c3aed",
    "ref-go": "#0d9488",
    "full-go": "#ea580c",
    "chaos-guard": "#be123c",
    "chaos-guard-p02": "#f43f5e",
    "chaos-guard-v3": "#c026d3",
    "chaos-guard-v4": "#86198f",
    "ref-py": "#7c3aed",
}
FALLBACK_COLORS = ["#7c3aed", "#db2777", "#0891b2", "#65a30d", "#ea580c"]


KEY_FIELDS["hotspot"] = list(KEY_FIELDS["burst"])
KEY_FIELDS["wipe"] = list(KEY_FIELDS["burst"])
KEY_FIELDS["collapse"] = [
    ("burst_n", "burst_n", "{:.0f}"),
    ("burst_mean_ms", "mean_ms", "{:.0f}"),
    ("burst_max_ms", "max_ms", "{:.0f}"),
    ("burst_unrecovered", "unrecov", "{:.0f}"),
    ("corruptions", "corruptions", "{:.0f}"),
    ("dirty_avg", "dirty_avg", "{:.1f}"),
    ("dirty_max", "dirty_max", "{:.0f}"),
    ("repair_mean_ms", "repair_mean", "{:.0f}"),
    ("repair_p95_ms", "repair_p95", "{:.0f}"),
    ("ok_repair", "ok_repair", "{:.0f}"),
    ("ok_sonar", "ok_sonar", "{:.0f}"),
    ("noop_pct", "noop%", "{:.1f}"),
    ("ok_per_s", "ok/s", "{:.2f}"),
    ("avg_hop", "hop", "{:.2f}"),
]



def esc(text):
    return html.escape(str(text))


def to_float(value):
    try:
        if value is None or value == "":
            return None
        return float(value)
    except (TypeError, ValueError):
        return None


# ---------------------------------------------------------------------------
# 载入与聚合
# ---------------------------------------------------------------------------
def load_rows(paths):
    rows = []
    for path in paths:
        with open(path, newline="") as fh:
            reader = csv.DictReader(fh)
            for raw in reader:
                row = {}
                for key, value in raw.items():
                    if key in ("scenario", "scheduler"):
                        row[key] = value
                    else:
                        row[key] = to_float(value)
                if row.get("scenario") and row.get("scheduler"):
                    rows.append(row)
    return rows


def group_key(row):
    return (
        row["scenario"],
        int(row["paint_slots"]),
        int(row["repair_slots"]),
        int(row["sonar_slots"]),
        round(float(row["scale"]), 4),
    )


def aggregate(rows):
    """group_key -> scheduler -> 聚合指标（重复运行取均值并记录标准差）。"""
    raw = defaultdict(lambda: defaultdict(list))
    for row in rows:
        raw[group_key(row)][row["scheduler"]].append(row)

    groups = {}
    for key, by_sched in raw.items():
        groups[key] = {}
        for sched, lst in by_sched.items():
            agg = {
                "scenario": key[0],
                "scheduler": sched,
                "paint_slots": key[1],
                "repair_slots": key[2],
                "sonar_slots": key[3],
                "scale": key[4],
                "runs": len(lst),
            }
            fields = set()
            for row in lst:
                fields.update(row.keys())
            for field in fields:
                if field in ("scenario", "scheduler"):
                    continue
                # 延迟类聚合只统计“确实发生过”的样本：否则未恢复/未修复的
                # run 以 0 混入均值，会把恢复/修复耗时算得异常小（失败反而
                # 显得更快），覆盖因子也拉不回来。
                if field in ("burst_mean_ms", "burst_max_ms"):
                    values = [
                        r[field] for r in lst
                        if isinstance(r.get(field), (int, float))
                        and (r.get("burst_n") or 0) > 0
                    ]
                elif field in ("repair_mean_ms", "repair_p95_ms",
                               "repair_max_ms"):
                    values = [
                        r[field] for r in lst
                        if isinstance(r.get(field), (int, float))
                        and (r.get("repair_n") or 0) > 0
                    ]
                else:
                    values = [
                        r[field] for r in lst
                        if isinstance(r.get(field), (int, float))
                    ]
                if not values:
                    continue
                agg[field] = sum(values) / len(values)
                agg[field + "_sd"] = (
                    statistics.pstdev(values) if len(values) > 1 else 0.0
                )
            agg["completed"] = (
                1.0 if all(r.get("completed", 0.0) >= 0.5 for r in lst) else 0.0
            )
            groups[key][sched] = agg
    return groups


# ---------------------------------------------------------------------------
# 评分
# ---------------------------------------------------------------------------
# ---------------------------------------------------------------------------
# 归一化 v2：反对数稳健 Z（Robust Log-Z）
#   cost/gain 指标先取对数（cost 取 -ln，gain 取 ln），再以中位数为中心、
#   MAD/IQR 为尺度做稳健标准化，截断后经 sigmoid 映射到 0..1。
#   相比旧版 best/x / x/best：
#     1) 对数空间让倍率差异对称、对长尾不敏感；
#     2) 中心/尺度用 median/MAD+IQR，不取决于是否恰好有离群最优/最差；
#     3) 截断 + sigmoid 有界平滑，既防单点拉爆，也保留单调区分度；
#     4) 百分比/比例/次数类指标保留绝对映射，避免量纲混用。
# ---------------------------------------------------------------------------
LOG_FLOOR = 0.15      # 对数尺度下限（≈ 16% 相对差异 ≈ 1σ）
Z_CLIP = 2.5          # 稳健 Z 截断
LOGIT_K = 1.0         # sigmoid 斜率


def _sigmoid(z):
    if z >= 0:
        e = math.exp(-z)
        return 1.0 / (1.0 + e)
    e = math.exp(z)
    return e / (1.0 + e)


def _quantile(sorted_vals, q):
    """线性插值分位数（对样本量小也稳定）。"""
    n = len(sorted_vals)
    if n == 0:
        return 0.0
    if n == 1:
        return sorted_vals[0]
    pos = (n - 1) * q
    lo = int(math.floor(pos))
    hi = int(math.ceil(pos))
    if lo == hi:
        return sorted_vals[lo]
    frac = pos - lo
    return sorted_vals[lo] * (1.0 - frac) + sorted_vals[hi] * frac


def normalize(values, kind):
    """把一组原始指标值映射到 0..1（越高越好）；None 记 0。"""
    valid = [v for v in values if v is not None]
    if kind == "invert_pct":
        return [
            max(0.0, min(1.0, 1.0 - (v or 0.0) / 100.0))
            if v is not None else 0.0
            for v in values
        ]
    if kind == "gain_pct":
        return [
            max(0.0, min(1.0, (v or 0.0) / 100.0))
            if v is not None else 0.0
            for v in values
        ]
    if kind == "frac":
        return [
            max(0.0, min(1.0, v)) if v is not None else 0.0
            for v in values
        ]
    if kind == "abs_inv":
        return [
            1.0 / (1.0 + v) if v is not None and v >= 0 else 0.0
            for v in values
        ]
    if kind not in ("cost", "gain"):
        raise ValueError("unknown metric kind: " + kind)

    if not valid:
        return [0.0] * len(values)

    # 方向化对数「好度」：越大越好
    def goodness(v):
        if kind == "cost":
            return -math.log(max(v, 1e-9)) if v > 0 else float("inf")
        return math.log(max(v, 1e-9)) if v > 0 else float("-inf")

    # 极端边界：cost 的 0/负值恒为最好；gain 的 0 恒为最差
    finite = [v for v in valid if v > 0]
    if not finite:
        # 全是 0/负值：cost 记最好，gain 记最差（无收益）
        base = 1.0 if kind == "cost" else 0.0
        return [base if v is not None else 0.0 for v in values]

    ys = [goodness(v) for v in finite]
    if max(ys) - min(ys) < 1e-12:
        # 退化并列：所有有效值同等对待
        return [1.0 if v is not None else 0.0 for v in values]

    med = statistics.median(ys)
    mad = statistics.median([abs(y - med) for y in ys]) * 1.4826
    sy = sorted(ys)
    q25 = _quantile(sy, 0.25)
    q75 = _quantile(sy, 0.75)
    iqr_sigma = (q75 - q25) / 1.349
    scale = max(mad, iqr_sigma, LOG_FLOOR)

    out = []
    for v in values:
        if v is None:
            out.append(0.0)
            continue
        if kind == "cost":
            if v <= 0:
                out.append(1.0)
                continue
        else:
            if v <= 0:
                out.append(0.0)
                continue
        z = (goodness(v) - med) / scale
        z = max(-Z_CLIP, min(Z_CLIP, z))
        out.append(_sigmoid(LOGIT_K * z))
    return out

def dims_for(scenario):
    overrides = SCENARIO_WEIGHT_OVERRIDES.get(scenario, {})
    dims = []
    for name, label, kind, weight, unit, getter, cover in (
        COMMON_DIMS + SCENARIO_DIMS.get(scenario, [])
    ):
        dims.append((name, label, kind, overrides.get(name, weight),
                     unit, getter, cover))
    return dims


def score_group(group):
    """对一个评分组里的所有调度器计算维度分、总分和组内排名。"""
    scheds = sorted(group.keys())
    if not scheds:
        return {}
    scenario = group[scheds[0]]["scenario"]
    dims = dims_for(scenario)
    result = {
        s: {"dims": {}, "total": 0.0, "rank": 0}
        for s in scheds
    }

    for name, label, kind, weight, unit, getter, cover in dims:
        values = [
            getter(group[s]) if group[s] is not None else None
            for s in scheds
        ]
        # 该维度全部不适用（例如爆发场景没有发生爆发）：跳过
        if all(v is None for v in values):
            for s in scheds:
                result[s]["dims"][name] = {
                    "label": label, "score": 1.0, "raw": None,
                    "weight": weight, "unit": unit, "skipped": True,
                }
            continue
        scores = normalize(values, kind)
        for s, sc, raw in zip(scheds, scores, values):
            cover_factor = 1.0
            if cover is not None and group[s] is not None:
                try:
                    cover_factor = max(0.0, min(1.0, cover(group[s])))
                except (KeyError, TypeError, ZeroDivisionError):
                    cover_factor = 0.0
            result[s]["dims"][name] = {
                "label": label, "score": sc * cover_factor, "raw": raw,
                "weight": weight, "unit": unit, "skipped": False,
                "cover": cover_factor, "base": sc,
            }

    for s in scheds:
        total_w = 0.0
        acc = 0.0
        for name, label, kind, weight, unit, getter, cover in dims:
            info = result[s]["dims"][name]
            if info.get("skipped"):
                continue
            total_w += weight
            acc += weight * math.log(max(info["score"], 1e-4))
        result[s]["total"] = math.exp(acc / total_w) if total_w else 0.0

    order = sorted(scheds, key=lambda s: (-result[s]["total"], s))
    for rank, s in enumerate(order, 1):
        result[s]["rank"] = rank
    return result


# ---------------------------------------------------------------------------
# SVG 图表（纯字符串，无外部依赖）
# ---------------------------------------------------------------------------
def color_for(sched, index):
    if sched in PALETTE:
        return PALETTE[sched]
    return FALLBACK_COLORS[index % len(FALLBACK_COLORS)]


def svg_dim_bars(scheds, colors, scored, width=640):
    """按维度分组，每个调度器一根水平条（0~100 分）。"""
    first = scored[scheds[0]]["dims"]
    dim_names = [n for n, info in first.items() if not info.get("skipped")]
    if not dim_names:
        return ""
    left = 118
    right = 44
    bar_w = width - left - right
    row_h = 15
    dim_gap = 10
    y = 4
    parts = []
    for name in dim_names:
        label = first[name]["label"]
        parts.append(
            f'<text x="0" y="{y + 11}" font-size="11" fill="#334155">'
            f'{esc(label)}</text>'
        )
        for s in scheds:
            score = scored[s]["dims"][name]["score"]
            w = max(2, round(bar_w * score))
            parts.append(
                f'<rect x="{left}" y="{y + 1}" width="{bar_w}" height="10" '
                f'rx="2" fill="#eef1f5"/>'
            )
            parts.append(
                f'<rect x="{left}" y="{y + 1}" width="{w}" height="10" '
                f'rx="2" fill="{colors[s]}"/>'
            )
            parts.append(
                f'<text x="{left + bar_w + 6}" y="{y + 10}" font-size="10" '
                f'fill="#475569">{score * 100:.0f}</text>'
            )
            y += row_h
        y += dim_gap
    height = y + 4
    return (
        f'<svg viewBox="0 0 {width} {height}" width="100%" '
        f'style="max-width:{width}px" role="img" '
        f'aria-label="dimension scores">{"".join(parts)}</svg>'
    )


def svg_radar(scheds, colors, scored, size=420):
    first = scored[scheds[0]]["dims"]
    names = [n for n, info in first.items() if not info.get("skipped")]
    n = len(names)
    if n < 3:
        return ""
    cx = size / 2
    cy = size / 2 + 6
    radius = size * 0.29

    def point(i, frac):
        angle = -math.pi / 2 + 2 * math.pi * i / n
        return cx + radius * frac * math.cos(angle), cy + radius * frac * math.sin(angle)

    parts = []
    for ring in (0.25, 0.5, 0.75, 1.0):
        pts = " ".join(
            f"{x:.1f},{y:.1f}" for x, y in (point(i, ring) for i in range(n))
        )
        parts.append(
            f'<polygon points="{pts}" fill="none" stroke="#e2e8f0" '
            f'stroke-width="1"/>'
        )
    for i in range(n):
        x, y = point(i, 1.0)
        parts.append(
            f'<line x1="{cx:.1f}" y1="{cy:.1f}" x2="{x:.1f}" y2="{y:.1f}" '
            f'stroke="#e2e8f0" stroke-width="1"/>'
        )
        lx, ly = point(i, 1.16)
        anchor = "middle"
        if lx < cx - radius * 0.35:
            anchor = "end"
        elif lx > cx + radius * 0.35:
            anchor = "start"
        parts.append(
            f'<text x="{lx:.1f}" y="{ly + 4:.1f}" font-size="11" '
            f'text-anchor="{anchor}" fill="#334155">'
            f'{esc(first[names[i]]["label"])}</text>'
        )
    for s in scheds:
        scores = [scored[s]["dims"][nm]["score"] for nm in names]
        pts = " ".join(
            f"{x:.1f},{y:.1f}"
            for x, y in (point(i, fr) for i, fr in enumerate(scores))
        )
        parts.append(
            f'<polygon points="{pts}" fill="{colors[s]}" fill-opacity="0.14" '
            f'stroke="{colors[s]}" stroke-width="2"/>'
        )
        for i, fr in enumerate(scores):
            x, y = point(i, fr)
            parts.append(
                f'<circle cx="{x:.1f}" cy="{y:.1f}" r="2.6" '
                f'fill="{colors[s]}"/>'
            )
    return (
        f'<svg viewBox="0 0 {size} {size}" width="100%" '
        f'style="max-width:{size}px" role="img" '
        f'aria-label="dimension radar">{"".join(parts)}</svg>'
    )


def hex_mix(a, b, t):
    """在 a、b 两个 #rrggbb 之间线性插值。"""
    t = max(0.0, min(1.0, t))
    pa = [int(a[i:i + 2], 16) for i in (1, 3, 5)]
    pb = [int(b[i:i + 2], 16) for i in (1, 3, 5)]
    pc = [round(x + (y - x) * t) for x, y in zip(pa, pb)]
    return "#{:02x}{:02x}{:02x}".format(*pc)


def heat_color(score):
    # 0 -> 淡红, 0.5 -> 淡黄, 1 -> 淡绿
    if score >= 0.5:
        return hex_mix("#fff3c4", "#bbf7d0", (score - 0.5) * 2)
    return hex_mix("#fee2e2", "#fff3c4", score * 2)


# ---------------------------------------------------------------------------
# HTML 报告
# ---------------------------------------------------------------------------
CSS = """
* { box-sizing: border-box; }
body { margin: 0; padding: 28px 20px 60px; background: #f1f5f9; color: #0f172a;
       font: 14px/1.55 -apple-system, "Noto Sans CJK SC", "Microsoft YaHei", sans-serif; }
.wrap { max-width: 1180px; margin: 0 auto; }
h1 { font-size: 22px; margin: 0 0 6px; }
h2 { font-size: 17px; margin: 0 0 12px; }
h3 { font-size: 14px; margin: 18px 0 8px; color: #334155; }
.meta { color: #64748b; font-size: 12.5px; margin-bottom: 20px; }
.meta code { background: #e2e8f0; padding: 1px 6px; border-radius: 4px; }
.card { background: #fff; border: 1px solid #e2e8f0; border-radius: 12px;
        padding: 20px 22px; margin-bottom: 18px; box-shadow: 0 1px 2px rgba(15,23,42,.04); }
.tag { display: inline-block; font-size: 12px; color: #475569; background: #f1f5f9;
       border: 1px solid #e2e8f0; border-radius: 999px; padding: 1px 10px; margin-left: 8px;
       vertical-align: 2px; }
table { border-collapse: collapse; width: 100%; font-size: 13px; }
th, td { text-align: left; padding: 7px 9px; border-bottom: 1px solid #eef2f6; }
th { color: #64748b; font-weight: 600; font-size: 12px; white-space: nowrap; }
td.num, th.num { text-align: right; font-variant-numeric: tabular-nums; white-space: nowrap; }
tr:last-child td { border-bottom: none; }
.rank { display: inline-flex; align-items: center; justify-content: center;
        width: 22px; height: 22px; border-radius: 50%; font-size: 12px; font-weight: 700;
        color: #fff; background: #94a3b8; }
.rank.r1 { background: #2563eb; }
.rank.r2 { background: #64748b; }
.total { font-weight: 700; font-size: 16px; font-variant-numeric: tabular-nums; }
.total-bar { height: 6px; border-radius: 3px; background: #eef1f5; margin-top: 4px; width: 110px; }
.total-bar > i { display: block; height: 6px; border-radius: 3px; }
.legend { display: flex; flex-wrap: wrap; gap: 14px; font-size: 12.5px; color: #475569;
          margin-bottom: 10px; }
.swatch { display: inline-block; width: 10px; height: 10px; border-radius: 2px;
          margin-right: 6px; vertical-align: -1px; }
.charts { display: flex; flex-wrap: wrap; gap: 20px; align-items: flex-start; margin-top: 6px; }
.chart { flex: 1 1 380px; min-width: 300px; }
.chart-title { font-size: 12px; color: #64748b; margin-bottom: 4px; }
.dim-note { font-size: 11.5px; color: #94a3b8; margin-top: 6px; }
details { margin-top: 8px; }
summary { cursor: pointer; color: #475569; font-size: 13px; }
.small { font-size: 12px; color: #64748b; }
.heat td.cell { text-align: center; font-variant-numeric: tabular-nums; font-weight: 600; }
h3 + table { margin-top: 2px; }
ul.rules { margin: 6px 0 0 18px; padding: 0; color: #475569; font-size: 13px; }
ul.rules li { margin-bottom: 4px; }
code { font-family: ui-monospace, "SF Mono", Menlo, monospace; font-size: 12px; }
@media (max-width: 720px) { body { padding: 14px 10px 40px; } .card { padding: 14px; }
  .table-scroll { overflow-x: auto; } }
"""


def build_report(rows, groups, scored_groups, sources):
    sched_list = []
    for group in groups.values():
        for sched in group:
            if sched not in sched_list:
                sched_list.append(sched)
    sched_list.sort()
    colors = {s: color_for(s, i) for i, s in enumerate(sched_list)}

    key_order = ["fill", "attack", "hotspot", "collapse", "burst", "wipe"]
    group_keys = sorted(
        groups.keys(),
        key=lambda k: (
            key_order.index(k[0]) if k[0] in key_order else 99,
            k[1], k[2], k[3], k[4],
        ),
    )

    out = []
    out.append("<!doctype html>")
    out.append('<html lang="zh-CN"><head><meta charset="utf-8">')
    out.append('<meta name="viewport" content="width=device-width,initial-scale=1">')
    out.append("<title>scheduler-eval 报告</title>")
    out.append(f"<style>{CSS}</style></head><body><div class=\"wrap\">")
    out.append("<h1>调度器策略测评报告</h1>")
    out.append(
        f'<div class="meta">生成于 {esc(datetime.now().strftime("%Y-%m-%d %H:%M"))}'
        f' · 源文件 <code>{esc(", ".join(sources))}</code>'
        f' · 观测 {len(rows)} 行 / {len(groups)} 个评分组'
        f' · 调度器 <code>{esc(", ".join(sched_list))}</code></div>'
    )

    # 多配置热力总览
    if len(groups) > 1:
        out.append('<div class="card"><h2>多配置总览'
                   '<span class="tag">综合分 0–100</span></h2>')
        out.append('<div class="table-scroll"><table class="heat"><thead><tr>')
        out.append('<th>场景</th><th>槽位 paint/repair/sonar</th><th class="num">scale</th>')
        for s in sched_list:
            out.append(f'<th class="num">{esc(s)}</th>')
        out.append("</tr></thead><tbody>")
        for key in group_keys:
            scenario = key[0]
            scored = scored_groups[key]
            out.append("<tr>")
            out.append(f"<td>{esc(scenario)}</td>")
            out.append(
                f"<td>{key[1]} / {key[2]} / {key[3]}</td>"
                f'<td class="num">{key[4]:g}</td>'
            )
            for s in sched_list:
                if s in scored:
                    total = scored[s]["total"]
                    out.append(
                        f'<td class="cell" style="background:{heat_color(total)}">'
                        f"{total * 100:.0f} <span class=\"small\">#{scored[s]['rank']}</span></td>"
                    )
                else:
                    out.append('<td class="cell">–</td>')
            out.append("</tr>")
        out.append("</tbody></table></div>")
        out.append('<div class="dim-note">同一评分组内归一化，跨组（槽位数 / 场景 / '
                   'scale 不同）不可直接比较总分，仅作分配扫描参考；'
                   '跨槽位比较请看“每槽位效率”或固定总槽位。</div></div>')

    # 每个评分组一张卡片
    for key in group_keys:
        scenario, paint_slots, repair_slots, sonar_slots, scale = key
        group = groups[key]
        scored = scored_groups[key]
        scheds = sorted(group.keys(), key=lambda s: (scored[s]["rank"], s))

        out.append('<div class="card">')
        out.append(
            f'<h2>{esc(scenario)} · 槽位 {paint_slots}/{repair_slots}/{sonar_slots}'
            f'<span class="tag">scale {scale:g}</span>'
            f'<span class="tag">{len(scheds)} 个策略</span></h2>'
        )
        out.append(
            '<div class="legend">'
            + "".join(
                f'<span><i class="swatch" style="background:{colors[s]}"></i>'
                f"{esc(s)}</span>"
                for s in scheds
            )
            + "</div>"
        )

        # 综合评分表
        out.append('<div class="table-scroll"><table><thead><tr>')
        out.append('<th>排名</th><th>调度器</th><th>综合分</th><th>总分条</th>')
        out.append('<th class="num">槽位</th><th class="num">runs</th></tr></thead><tbody>')
        for s in scheds:
            info = scored[s]
            total = info["total"]
            rank_cls = "r1" if info["rank"] == 1 else ("r2" if info["rank"] == 2 else "")
            out.append("<tr>")
            out.append(
                f'<td><span class="rank {rank_cls}">{info["rank"]}</span></td>'
                f"<td><b>{esc(s)}</b></td>"
                f'<td class="total">{total * 100:.1f}</td>'
                f'<td><div class="total-bar"><i style="width:{total * 100:.0f}%;'
                f'background:{colors[s]}"></i></div></td>'
                f'<td class="num">{paint_slots}/{repair_slots}/{sonar_slots}</td>'
                f'<td class="num">{int(group[s].get("runs", 1))}</td>'
                "</tr>"
            )
        out.append("</tbody></table></div>")

        # 图表：维度条 + 雷达
        first = scored[scheds[0]]["dims"]
        skipped = {n for n, info in first.items() if info.get("skipped")}
        bars = svg_dim_bars(scheds, colors, scored)
        radar = svg_radar(scheds, colors, scored) if len(scheds) >= 2 else ""
        if bars:
            out.append('<div class="charts">')
            out.append(f'<div class="chart"><div class="chart-title">各维度得分（0–100，'
                       f'反对数稳健 Z 归一化）</div>{bars}'
                       + ('<div class="dim-note">已跳过不适用维度：'
                          + "、".join(esc(first[n]["label"]) for n in skipped)
                          + "</div>" if skipped else "")
                       + "</div>")
            if radar:
                out.append(f'<div class="chart"><div class="chart-title">维度雷达</div>'
                           f'{radar}</div>')
            out.append("</div>")

        # 维度明细
        out.append("<details><summary>维度得分明细（权重 / 原始值 / 得分）</summary>")
        out.append('<div class="table-scroll" style="margin-top:8px">'
                   '<table><thead><tr><th>维度</th><th>方向</th><th class="num">权重</th>')
        for s in scheds:
            out.append(f'<th class="num">{esc(s)} 原始</th><th class="num">得分</th>')
        out.append("</tr></thead><tbody>")
        kind_label = {
            "cost": "越小越好", "gain": "越大越好",
            "invert_pct": "占比越低越好", "gain_pct": "占比越高越好",
        }
        for name, label, kind, weight, unit, getter, cover in dims_for(scenario):
            info0 = first[name]
            if info0.get("skipped"):
                continue
            out.append(f"<tr><td>{esc(label)}</td><td class='small'>{kind_label.get(kind, kind)}</td>"
                       f'<td class="num">{weight:g}</td>')
            for s in scheds:
                info = scored[s]["dims"][name]
                raw = info["raw"]
                raw_text = "–" if raw is None else (
                    f"{raw:.2f}" if unit in ("hop", "ratio") else f"{raw:.0f}"
                )
                out.append(f'<td class="num">{raw_text} {esc(unit) if raw is not None else ""}</td>'
                           f'<td class="num">{info["score"] * 100:.0f}</td>')
            out.append("</tr>")
        out.append("</tbody></table></div></details>")

        # 关键原始指标
        fields = KEY_FIELDS.get(scenario, [])
        if fields:
            out.append("<h3>关键原始指标</h3>")
            out.append('<div class="table-scroll"><table><thead><tr>')
            out.append("<th>调度器</th>")
            for _f, label, _spec in fields:
                out.append(f'<th class="num">{esc(label)}</th>')
            out.append("</tr></thead><tbody>")
            for s in scheds:
                row = group[s]
                out.append(f"<tr><td><b>{esc(s)}</b></td>")
                for f, _label, spec in fields:
                    value = row.get(f)
                    if value is None:
                        text = "–"
                    else:
                        text = spec.format(value)
                        sd = row.get(f + "_sd", 0.0)
                        if row.get("runs", 1) > 1 and sd > 0:
                            text += " ±" + spec.format(sd)
                    out.append(f'<td class="num">{text}</td>')
                out.append("</tr>")
            out.append("</tbody></table></div>")

        out.append("</div>")

    # 评分模型说明
    out.append('<div class="card"><h2>评分模型</h2><ul class="rules">')
    out.append("<li>每个 <code>(scenario, paint_slots, repair_slots, sonar_slots, scale)</code> "
               "为一个评分组，只做组内归一化与排名；跨组总分不可直接比较。</li>")
    out.append("<li><b>反对数稳健 Z 归一化（v2）</b>：对 cost/gain 指标先取方向化对数 "
               "<code>y = −ln(x)</code>（cost）或 <code>y = ln(x)</code>（gain）；"
               "以组内 <code>median(y)</code> 为中心、<code>max(1.4826·MAD, IQR/1.349, 0.15)</code> "
               "为尺度，得 <code>z</code> 并截断到 ±2.5，再用 "
               "<code>score = sigmoid(z)</code> 映射到 0–1；所有候选同值时记 1，缺失记 0。"
               "百分比型仍用绝对 <code>1 − x/100</code> / <code>x/100</code>。</li>")
    out.append("<li>维度：通用 = 吞吐 <code>ok_per_s</code>（权 1.0）、冷却效率（0.6）、"
               "空转效率（0.6）、局部性 <code>avg_hop</code>（0.6）；"
               "fill = 铺满耗时（1.2）、p90（0.5）；"
               "attack（维护导向）= 战损恢复率 <code>1−dirty_end/corruptions</code>（3.0）、"
               "修复均值（1.5）、p95（1.5）、修复槽产出 <code>ok_repair</code>（0.4）、"
               "声呐覆盖（0.3），通用维度降权为吞吐 0.4 / 冷却 0.1 / 空转 0.3 / 局部性 0.2；"
               "burst = 爆发恢复率（1.4）、恢复均值（0.8）、最大（0.6）、"
               "未恢复次数（绝对分 <code>1/(1+x)</code>，1.0）。</li>")
    out.append("<li><b>修复延迟类维度乘覆盖因子</b>（修复均值/p95 × "
               "<code>min(1, repair_n/corruptions)</code>，爆发恢复 × "
               "<code>burst_n/(burst_n+unrecovered)</code>），"
               "避免“修得少→均值低→反超”的幸存者偏差；"
               "恢复率与未恢复次数用绝对分，避免“双方都差却拿满分”。</li>")
    out.append("<li>总分 = 加权<b>几何平均</b>（对短板敏感），再乘 100；"
               "任一候选缺失某维度（如 repair_n=0）该维度记 0 分。"
               "稳健对数归一化让倍率差异对称、抗离群值，且不同量纲（ms、hop、ops/s）"
               "可在统一尺度上合并。</li>")
    out.append("<li>同一配置重复运行（多 <code>--seed</code>）时取均值，关键指标显示 "
               "均值 ±标准差；<code>runs</code> 列给出样本数。建议同一配置跑 3～5 个 "
               "seed 再比较，避免单次波动误判。</li>")
    out.append("<li>权重集中在 <code>tools/scheduler_report.py</code> 顶部的 "
               "<code>COMMON_DIMS</code> / <code>SCENARIO_DIMS</code>，可按目标调整。</li>")
    out.append("</ul></div>")

    # 原始数据
    out.append("<details><summary>原始观测数据（" + str(len(rows)) + " 行）</summary>")
    out.append('<div class="table-scroll" style="margin-top:8px"><table><thead><tr>')
    cols = ["scenario", "scheduler", "paint_slots", "repair_slots", "sonar_slots",
            "scale", "duration_ms", "fill_ms", "ok_per_s", "cool_pct", "noop_pct",
            "avg_hop", "ok", "ok_paint", "ok_repair", "ok_sonar", "cooling", "noop",
            "repair_n", "repair_mean_ms", "repair_p95_ms", "dirty_end",
            "sonar_known_pct", "burst_n", "burst_mean_ms", "burst_unrecovered"]
    for c in cols:
        out.append(f"<th>{esc(c)}</th>")
    out.append("</tr></thead><tbody>")
    for row in rows:
        out.append("<tr>")
        for c in cols:
            v = row.get(c)
            if isinstance(v, float):
                text = f"{v:.0f}" if abs(v) >= 100 or v.is_integer() else f"{v:.2f}"
            else:
                text = "–" if v is None else str(v)
            out.append(f'<td class="num">{esc(text)}</td>')
        out.append("</tr>")
    out.append("</tbody></table></div></details>")

    out.append("</div></body></html>")
    return "\n".join(out)


def write_scored_csv(path, group_keys, scored_groups, groups):
    with open(path, "w", newline="") as fh:
        writer = csv.writer(fh)
        writer.writerow([
            "scenario", "paint_slots", "repair_slots", "sonar_slots", "scale",
            "scheduler", "rank", "total",
            "d_throughput", "d_cool_eff", "d_noop_eff", "d_locality",
            "d_fill_speed", "d_fill_t90", "d_resolved", "d_repair_mean",
            "d_repair_p95", "d_repair_out", "d_coverage", "d_burst_mean",
            "d_burst_max", "d_unrecovered", "d_dirty_avg",
        ])
        for key in group_keys:
            scored = scored_groups[key]
            for sched in sorted(scored.keys()):
                info = scored[sched]
                row = [
                    key[0], key[1], key[2], key[3], key[4], sched,
                    info["rank"], f"{info['total']:.4f}",
                ]
                for dim in ("throughput", "cool_eff", "noop_eff", "locality",
                            "fill_speed", "fill_t90", "resolved", "repair_mean",
                            "repair_p95", "repair_out", "coverage", "burst_mean",
                            "burst_max", "unrecovered", "dirty_avg"):
                    d = info["dims"].get(dim)
                    row.append("" if d is None or d.get("skipped")
                               else f"{d['score']:.4f}")
                writer.writerow(row)


def main(argv):
    parser = argparse.ArgumentParser(
        description="scheduler-eval CSV → 综合量化评分 + HTML 可视化报告")
    parser.add_argument("csv", nargs="+", help="scheduler-eval --csv 生成的文件")
    parser.add_argument("--html", default="scheduler_report.html",
                        help="HTML 报告输出路径（默认 scheduler_report.html）")
    parser.add_argument("--csv", dest="scored_csv", default="",
                        help="可选：输出评分明细 CSV")
    args = parser.parse_args(argv)

    rows = load_rows(args.csv)
    if not rows:
        print("no rows loaded from " + ", ".join(args.csv), file=sys.stderr)
        return 1

    groups = aggregate(rows)
    scored_groups = {key: score_group(group) for key, group in groups.items()}

    key_order = ["fill", "attack", "hotspot", "collapse", "burst", "wipe"]
    group_keys = sorted(
        groups.keys(),
        key=lambda k: (
            key_order.index(k[0]) if k[0] in key_order else 99,
            k[1], k[2], k[3], k[4],
        ),
    )

    # 终端摘要
    print(f"Scheduler evaluation report — {len(rows)} rows, {len(groups)} groups")
    for key in group_keys:
        scenario, p, r, s, scale = key
        scored = scored_groups[key]
        print(f"\n[{scenario}] slots {p}/{r}/{s}  scale={scale:g}")
        for sched in sorted(scored.keys(), key=lambda x: (scored[x]["rank"], x)):
            info = scored[sched]
            dims = " ".join(
                f"{n}={info['dims'][n]['score'] * 100:.0f}"
                for n in info["dims"] if not info["dims"][n].get("skipped")
            )
            print(f"  #{info['rank']} {sched:<12} total={info['total'] * 100:5.1f}  "
                  f"[{dims}]")

    with open(args.html, "w") as fh:
        fh.write(build_report(rows, groups, scored_groups, args.csv))
    print(f"\nHTML report: {args.html}")

    if args.scored_csv:
        write_scored_csv(args.scored_csv, group_keys, scored_groups, groups)
        print(f"Scored CSV: {args.scored_csv}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
