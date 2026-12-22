#!/usr/bin/env python3
"""调度器测评排行榜（Artificial Analysis 风格的单一量化榜单）。

输入：多次 `./scheduler-eval --csv <file>` 的结果（每个文件一个 seed）。
输出：单文件 HTML 排行榜，含
  * 综合指数排名（维护导向：fill 10% / attack 65% / burst 25%）、95% CI
  * 排行榜表格（综合指数 + 关键原始指标）
  * 分场景维度得分条（每个维度两个调度器对照）
  * 关键原始指标对照条（越小/越大越好标注）
  * 分场景明细表（多 seed 均值 ± 标准差）
  * 方法说明

评分函数复用 tools/scheduler_report.py（同目录）。
"""

import argparse
import html
import math
import statistics
import sys
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import scheduler_report as sr  # noqa: E402

SCENARIOS = ["fill", "attack", "burst"]
SCENARIO_LABEL = {
    "fill": "首遍铺满",
    "attack": "持续抗扰",
    "hotspot": "局部热点",
    "collapse": "重创恢复",
    "burst": "突发恢复",
    "wipe": "大面积覆盖",
}
SCENARIO_DESC = {
    "fill": "空画布铺满合成目标（仅 paint 槽）",
    "attack": "铺满后持续随机覆盖 known 像素（默认 10 px/等效秒，60 s）",
    "hotspot": "铺满后按周期随机覆盖一个局部方块（--hotspot-side 边长，复用 --burst-* 周期/窗口）",
    "collapse": "铺满后开局一次性静默覆盖 45% known 像素（--collapse-frac），槽位降为 8/8/4，测全图重新正确的恢复时间（窗口 --collapse-ms 默认 120 s）",
    "burst": "铺满后周期性一次性覆盖若干随机像素（默认 30 px / 20 s，60 s）",
    "wipe": "铺满后按周期一次性随机覆盖 frac × known 像素（--wipe-frac，复用 --burst-* 周期/窗口）",
}
WEIGHTS = {"fill": 0.10, "attack": 0.65, "burst": 0.25}  # 维护导向：铺满 10%，攻击 65%，突发 25%

# 展示名：标注策略来源（对照基准或移植自哪个仓库）
DISPLAY_NAME = {
    "classic": "classic · 本仓库",
    "newsch1122": "newsch1122 · 本仓库",
    "ref-py": "concertb · ref-py",
    "ref-go": "zzwdsj · ref-go（主干）",
    "full-go": "zzwdsj · full-go（完整）",
    "chaos-guard": "chaosGuard v1 · 阈值恢复",
    "chaos-guard-p02": "chaosGuard v2 · P0-2 Belief/duty",
    "chaos-guard-v3": "chaosGuard v3 · 软区域+尾匹配",
    "chaos-guard-v4": "chaosGuard v4 · 守卫也走软区域",
    "naive": "naive · 对照基线",
}


def disp(s):
    return DISPLAY_NAME.get(s, s)

RAW_TABLES = {
    "fill": [
        ("completed", "完成", "{:.0f}", ""),
        ("fill_ms", "铺满耗时", "ms", ""),
        ("fill50_ms", "t50", "ms", ""),
        ("fill90_ms", "t90", "ms", ""),
        ("ok_per_s", "首遍吞吐", "{:.2f} ops/s", ""),
        ("cool_pct", "冷却占比", "{:.1f} %", ""),
        ("noop_pct", "空转占比", "{:.1f} %", ""),
        ("avg_hop", "平均跳距", "{:.2f} 格", ""),
        ("ok_paint", "paint OK", "{:.0f}", ""),
        ("bind_failures", "绑定失败", "{:.0f}", ""),
    ],
    "attack": [
        ("corruptions", "总覆盖", "{:.0f}", ""),
        ("repair_n", "恢复次数", "{:.0f}", ""),
        ("repair_mean_ms", "修复均值", "ms", ""),
        ("repair_p95_ms", "修复 p95", "ms", ""),
        ("repair_max_ms", "修复最大", "ms", ""),
        ("dirty_avg", "脏像素均值", "{:.1f}", ""),
        ("dirty_max", "脏像素峰值", "{:.0f}", ""),
        ("dirty_end", "末端脏像素", "{:.0f}", ""),
        ("ok_paint", "paint OK", "{:.0f}", ""),
        ("ok_repair", "repair OK", "{:.0f}", ""),
        ("ok_sonar", "sonar OK", "{:.0f}", ""),
        ("noop_pct", "空转占比", "{:.1f} %", ""),
        ("sonar_known_pct", "声呐覆盖", "{:.0f} %", ""),
        ("ok_per_s", "吞吐", "{:.2f} ops/s", ""),
        ("avg_hop", "平均跳距", "{:.2f} 格", ""),
    ],
    "burst": [
        ("burst_n", "已恢复爆发", "{:.0f}", ""),
        ("burst_mean_ms", "爆发恢复均值", "ms", ""),
        ("burst_max_ms", "爆发恢复最大", "ms", ""),
        ("burst_unrecovered", "未恢复爆发", "{:.0f}", ""),
        ("dirty_end", "末端脏像素", "{:.0f}", ""),
        ("repair_n", "恢复次数", "{:.0f}", ""),
        ("ok_repair", "repair OK", "{:.0f}", ""),
        ("ok_sonar", "sonar OK", "{:.0f}", ""),
        ("noop_pct", "空转占比", "{:.1f} %", ""),
        ("ok_per_s", "吞吐", "{:.2f} ops/s", ""),
        ("avg_hop", "平均跳距", "{:.2f} 格", ""),
    ],
}
RAW_TABLES["collapse"] = [
    ("burst_n", "已恢复重创", "{:.0f}", ""),
    ("burst_mean_ms", "重创恢复时长", "ms", ""),
    ("burst_max_ms", "重创恢复上限", "ms", ""),
    ("burst_unrecovered", "未恢复重创", "{:.0f}", ""),
    ("corruptions", "覆盖像素", "{:.0f}", ""),
    ("dirty_avg", "脏像素均值", "{:.1f}", ""),
    ("dirty_max", "脏像素峰值", "{:.0f}", ""),
    ("dirty_end", "末端脏像素", "{:.0f}", ""),
    ("repair_n", "恢复次数", "{:.0f}", ""),
    ("repair_mean_ms", "修复均值", "ms", ""),
    ("repair_p95_ms", "修复 p95", "ms", ""),
    ("ok_repair", "repair OK", "{:.0f}", ""),
    ("ok_sonar", "sonar OK", "{:.0f}", ""),
    ("noop_pct", "空转占比", "{:.1f} %", ""),
    ("ok_per_s", "吞吐", "{:.2f} ops/s", ""),
    ("avg_hop", "平均跳距", "{:.2f} 格", ""),
]
RAW_TABLES["hotspot"] = RAW_TABLES["burst"]
RAW_TABLES["wipe"] = RAW_TABLES["burst"]


def esc(s):
    return html.escape(str(s))


def fmt_ms(v):
    return "–" if v is None else f"{v / 1000:.1f} s"


def fmt_raw(field, spec, v):
    if v is None:
        return "–"
    if spec == "ms":
        return f"{v / 1000:.1f} s"
    return spec.format(v)


def pick_key(groups, scenario):
    keys = [k for k in groups if k[0] == scenario]
    if not keys:
        return None
    keys.sort(key=lambda k: (len(groups[k]), k[1] + k[2] + k[3], k))
    return keys[-1]


def overall_from(g, sc, sched):
    per = {}
    acc = 0.0
    wsum = 0.0
    for scen in SCENARIOS:
        k = pick_key(g, scen)
        if k is None or sched not in sc.get(k, {}):
            continue
        t = sc[k][sched]["total"]
        per[scen] = t
        acc += WEIGHTS[scen] * t
        wsum += WEIGHTS[scen]
    return (acc / wsum if wsum else None), per


CSS = """
* { box-sizing: border-box; }
html { scroll-behavior: smooth; }
body { margin:0; background:#f5f6f8; color:#0b1220;
  font:14px/1.55 -apple-system, BlinkMacSystemFont, "Segoe UI", "Noto Sans SC", "PingFang SC", "Microsoft YaHei", sans-serif;
  -webkit-font-smoothing: antialiased; }
a { color: inherit; text-decoration: none; }
.topbar { background:#0b1220; color:#fff; }
.topbar-inner { max-width:1180px; margin:0 auto; padding:14px 20px; display:flex; align-items:center; gap:14px; }
.logo { font-weight:800; letter-spacing:.3px; font-size:15px; }
.logo span { color:#60a5fa; }
.topbar .right { margin-left:auto; color:#94a3b8; font-size:12px; }
.wrap { max-width:1180px; margin:0 auto; padding:26px 20px 70px; }
.hero { display:flex; flex-wrap:wrap; align-items:flex-end; gap:14px 26px; margin-bottom:6px; }
h1 { font-size:26px; margin:0; letter-spacing:-.3px; }
.hero-sub { color:#52607a; font-size:13px; margin:6px 0 0; max-width:780px; }
.chips { display:flex; flex-wrap:wrap; gap:8px; margin:14px 0 22px; }
.chip { font-size:12px; color:#334155; background:#fff; border:1px solid #e2e8f0;
  border-radius:999px; padding:3px 11px; }
.chip b { color:#0b1220; }
.card { background:#fff; border:1px solid #e2e8f0; border-radius:14px;
  box-shadow:0 1px 2px rgba(15,23,42,.04); }
.podium { display:grid; grid-template-columns:repeat(auto-fit, minmax(360px, 1fr)); gap:16px; margin-bottom:24px; }
.rank-card { padding:20px 22px 18px; position:relative; overflow:hidden; }
.rank-card.gold { border-top:4px solid #f59e0b; }
.rank-card.silver { border-top:4px solid #94a3b8; }
.rank-card.plain { border-top:4px solid #cbd5e1; }
.rank-card.bronze { border-top:4px solid #b45309; }
.medal { display:inline-flex; align-items:center; gap:6px; font-size:12px; font-weight:700;
  padding:2px 10px; border-radius:999px; background:#f1f5f9; color:#334155; }
.rank-card.gold .medal { background:#fef3c7; color:#92400e; }
.rank-card.silver .medal { background:#e2e8f0; color:#334155; }
.card-name { display:flex; align-items:center; gap:9px; margin-top:12px; font-size:19px; font-weight:750; }
.dot { width:11px; height:11px; border-radius:3px; display:inline-block; }
.index-line { display:flex; align-items:baseline; gap:10px; margin-top:8px; }
.big-index { font-size:54px; font-weight:800; letter-spacing:-1.5px; line-height:1; font-variant-numeric:tabular-nums; }
.index-cap { font-size:12px; color:#64748b; }
.ci { font-size:12px; color:#64748b; margin-top:3px; font-variant-numeric:tabular-nums; }
.scenario-rows { margin-top:16px; display:flex; flex-direction:column; gap:7px; }
.srow { display:grid; grid-template-columns:74px 1fr 44px; gap:9px; align-items:center; font-size:12.5px; }
.srow .lbl { color:#475569; }
.srow .val { text-align:right; font-weight:650; font-variant-numeric:tabular-nums; }
.track { height:7px; border-radius:4px; background:#eef2f7; overflow:hidden; }
.fill { height:100%; border-radius:4px; }
.card-foot { margin-top:14px; padding-top:11px; border-top:1px dashed #e2e8f0; color:#64748b;
  font-size:12px; display:flex; flex-wrap:wrap; gap:4px 14px; }
h2 { font-size:18px; margin:28px 0 12px; letter-spacing:-.2px; }
h2 .hint { font-size:12px; font-weight:400; color:#64748b; margin-left:8px; }
.table-wrap { overflow-x:auto; border-radius:14px; }
table { border-collapse:collapse; width:100%; font-size:13px; background:#fff; }
th { text-align:left; font-size:11.5px; letter-spacing:.3px; color:#64748b; font-weight:650;
  padding:11px 12px; border-bottom:1px solid #e2e8f0; white-space:nowrap; background:#fbfcfe; }
td { padding:12px; border-bottom:1px solid #eef2f6; vertical-align:middle; }
tr:last-child td { border-bottom:none; }
tbody tr:hover { background:#fafbfd; }
td.num, th.num { text-align:right; font-variant-numeric:tabular-nums; white-space:nowrap; }
.big { font-size:16px; font-weight:700; font-variant-numeric:tabular-nums; }
.sub { font-size:11.5px; color:#64748b; margin-top:2px; white-space:nowrap; }
.rankbadge { display:inline-flex; width:26px; height:26px; border-radius:50%; align-items:center;
  justify-content:center; font-size:12px; font-weight:800; color:#fff; background:#94a3b8; }
.rankbadge.r1 { background:linear-gradient(135deg,#f59e0b,#d97706); }
.rankbadge.r2 { background:linear-gradient(135deg,#94a3b8,#64748b); }
.index-cell { min-width:150px; }
.index-cell .track { margin-top:6px; height:6px; }
.dim-grid { display:grid; grid-template-columns:repeat(auto-fit, minmax(320px, 1fr)); gap:16px; }
.dim-card { padding:16px 18px; }
.dim-head { display:flex; align-items:baseline; gap:8px; margin-bottom:3px; }
.dim-head b { font-size:15px; }
.dim-head .sc { font-size:11.5px; color:#64748b; }
.dim-desc { font-size:11.5px; color:#94a3b8; margin-bottom:12px; }
.dim-row { margin-bottom:11px; }
.dim-row:last-child { margin-bottom:0; }
.dim-label { display:flex; justify-content:space-between; font-size:12px; color:#475569; margin-bottom:3px; }
.dim-label .r { color:#94a3b8; font-size:11px; }
.dim-duel { display:flex; flex-direction:column; gap:3px; }
.dim-bar { display:grid; grid-template-columns: 122px 1fr 32px; gap:8px; align-items:center; font-size:11.5px; }
.dim-bar .name { color:#64748b; overflow:hidden; text-overflow:ellipsis; white-space:nowrap; }
.dim-bar .score { text-align:right; font-weight:650; font-variant-numeric:tabular-nums; color:#334155; }
.metric-duel { padding:18px 20px 6px; }
.mrow { display:grid; grid-template-columns: 190px 1fr 1fr; gap:16px; padding:9px 0; border-bottom:1px dashed #eef2f6; align-items:center; }
.mrow:last-child { border-bottom:none; }
.mrow .mlabel { font-size:12.5px; color:#334155; }
.mrow .mlabel .dir { font-size:10.5px; color:#94a3b8; margin-left:4px; }
.mcell { display:grid; grid-template-columns: 1fr 72px; gap:8px; align-items:center; }
.mcell .val { text-align:right; font-size:12.5px; font-weight:650; font-variant-numeric:tabular-nums; white-space:nowrap; }
.mcell .track { height:8px; }
.legend { display:flex; flex-wrap:wrap; gap:16px; font-size:12px; color:#475569; margin-bottom:10px; }
.legend .sw { width:10px; height:10px; border-radius:2px; display:inline-block; margin-right:6px; vertical-align:-1px; }
.notes { padding:18px 22px; color:#475569; font-size:12.5px; }
.notes ul { margin:6px 0 0 18px; padding:0; }
.notes li { margin-bottom:4px; }
.notes code { background:#f1f5f9; border-radius:4px; padding:1px 5px; font-size:11.5px;
  font-family: ui-monospace, "SF Mono", Menlo, monospace; }
details { margin-top:10px; }
summary { cursor:pointer; color:#334155; font-size:13px; font-weight:600; }
.raw-table { margin-top:10px; font-size:12.5px; }
.raw-table th, .raw-table td { padding:7px 10px; }
.scen-tag { display:inline-block; font-size:11px; font-weight:700; padding:1px 8px; border-radius:999px;
  background:#eff6ff; color:#1d4ed8; margin-right:6px; }
.footer { text-align:center; color:#94a3b8; font-size:11.5px; margin-top:34px; }
@media (max-width: 700px) {
  .big-index { font-size:42px; }
  .mrow { grid-template-columns: 1fr; gap:6px; }
  .mcell { grid-template-columns: 1fr 70px; }
  .dim-bar { grid-template-columns: 108px 1fr 30px; }
}
"""


def dims_of(scored_for_sched):
    return [(k, v["label"], v.get("skipped", False))
            for k, v in scored_for_sched["dims"].items()]


def dim_card(scen, key, scored, scheds, colors):
    if key is None:
        return ""
    dims = [(k, v["label"])
            for k, v in scored[scheds[0]]["dims"].items() if not v.get("skipped")]
    rows = []
    for name, label in dims:
        bars = []
        for s in scheds:
            sc = scored[s]["dims"][name]["score"] * 100
            bars.append(
                f'<div class="dim-bar"><span class="name" title="{esc(disp(s))}">{esc(disp(s))}</span>'
                f'<div class="track"><div class="fill" style="width:{max(1, sc):.1f}%;'
                f'background:{colors[s]}"></div></div>'
                f'<span class="score">{sc:.0f}</span></div>'
            )
        rows.append(
            f'<div class="dim-row"><div class="dim-label"><span>{esc(label)}</span>'
            f'<span class="r"></span></div>'
            f'<div class="dim-duel">{"".join(bars)}</div></div>'
        )
    return (
        f'<div class="card dim-card"><div class="dim-head"><b>{esc(SCENARIO_LABEL[scen])}</b>'
        f'<span class="sc">{esc(scen)} · 槽位 {key[1]}/{key[2]}/{key[3]}</span></div>'
        f'<div class="dim-desc">{esc(SCENARIO_DESC[scen])}</div>'
        f'{"".join(rows)}</div>'
    )


def metric_float(scored, sched, scen_name, dim):
    return scored.get(scen_name, {}).get(sched, {}).get("dims", {}).get(dim, {}).get("raw")


def metric_duel_chart(rows, scheds, colors, raw_by_scen):
    # rows: list of (scenario, field, label, dir_good, fmt) ; raw_by_scen: scen -> {sched: agg}
    out = []
    for scen, field, label, direction, fmt in rows:
        vals = []
        texts = []
        for s in scheds:
            row = raw_by_scen.get(scen, {}).get(s, {})
            v = row.get(field)
            vals.append(v)
            texts.append(fmt(v))
        maxv = max([v for v in vals if v is not None], default=0) or 0
        cells = []
        for s, v, t in zip(scheds, vals, texts):
            w = (v / maxv * 100) if (maxv and v is not None) else 0
            cells.append(
                f'<div class="mcell"><div class="track"><div class="fill" '
                f'style="width:{max(0.8, w):.1f}%;background:{colors[s]}"></div></div>'
                f'<span class="val">{esc(t)}</span></div>'
            )
        out.append(
            f'<div class="mrow"><div class="mlabel">{esc(label)}'
            f'<span class="dir">{esc(direction)}</span></div>{"".join(cells)}</div>'
        )
    return "".join(out)


def build_html(paths, groups, scored, per_seed, scheds, colors, args,
               history=None):
    hard_suite = getattr(args, "suite", "default") == "hard"
    page_title = "调度器硬配置排行榜（高区分度）" if hard_suite else "调度器测评排行榜"
    weight_txt = " + ".join(
        f"{SCENARIO_LABEL[scen]} {WEIGHTS[scen] * 100:.0f}%" for scen in SCENARIOS)
    scen_count_cn = {3: "三", 4: "四", 5: "五"}.get(len(SCENARIOS),
                                                    str(len(SCENARIOS)))
    keys = {scen: pick_key(groups, scen) for scen in SCENARIOS}
    raw_by_scen = {scen: groups[keys[scen]] if keys[scen] else {} for scen in SCENARIOS}

    # 每个调度器的综合指数（按 seed 计算 mean/sd/CI）
    overall_series = {s: [] for s in scheds}
    per_seed_scen = {s: {scen: [] for scen in SCENARIOS} for s in scheds}
    for g, sc in per_seed:
        for s in scheds:
            val, per = overall_from(g, sc, s)
            if val is not None:
                overall_series[s].append(val)
            for scen in SCENARIOS:
                if scen in per:
                    per_seed_scen[s][scen].append(per[scen])

    def mean_sd(vals):
        if not vals:
            return None, None
        m = sum(vals) / len(vals)
        sd = statistics.pstdev(vals) if len(vals) > 1 else 0.0
        return m, sd

    overall = {}
    for s in scheds:
        m, sd = mean_sd(overall_series[s])
        n = len(overall_series[s])
        ci = 1.96 * sd / math.sqrt(n) if n > 1 and sd else 0.0
        overall[s] = {"mean": m, "sd": sd, "ci": ci, "n": n}
    ranked = sorted([s for s in scheds if overall[s]["mean"] is not None],
                    key=lambda s: -overall[s]["mean"])

    # 场景分（跨 seed 均值，换算成 0–100）
    scen_means = {}
    for s in scheds:
        scen_means[s] = {}
        for scen in SCENARIOS:
            m, sd = mean_sd(per_seed_scen[s][scen])
            scen_means[s][scen] = (m * 100.0) if m is not None else 0.0

    total_slots = None
    if keys.get("attack"):
        total_slots = sum(keys["attack"][1:4])

    def raw(scen, s, field):
        return raw_by_scen.get(scen, {}).get(s, {}).get(field)

    def raw_text(scen, s, field, spec):
        r = raw_by_scen.get(scen, {}).get(s, {})
        v = r.get(field)
        if v is None:
            return "–"
        t = fmt_raw(field, spec, v)
        sd = r.get(field + "_sd", 0.0)
        if r.get("runs", 1) > 1 and sd > 0 and (sd > abs(v) * 0.005 or v == 0):
            t += " ±" + fmt_raw(field, spec, sd)
        return t

    # ---------------- 头部 ----------------
    parts = []
    parts.append('<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">')
    parts.append('<meta name="viewport" content="width=device-width,initial-scale=1">')
    parts.append(f"<title>{esc(page_title)}</title>")
    parts.append(f"<style>{CSS}</style></head><body>")

    parts.append(
        '<div class="topbar"><div class="topbar-inner">'
        '<div class="logo">Paintboard<span> Eval</span></div>'
        '<div class="right">scheduler-eval · 离线可重复测评</div></div></div>'
    )
    parts.append('<div class="wrap">')

    k_any = keys.get("attack") or keys.get("fill") or next(iter(groups))
    hero_extra = (
        "硬配置：48×36 画布、槽位 24/32/8、corrupt 25 px/s、attack 60 s、"
        "事件窗口 70 s / 周期 15 s、burst 30 px、热点方块 10×10、"
        "重创一次性覆盖 45%（collapse，槽位 8/8/4，120 s 窗口）。"
        if hard_suite else "")
    parts.append(
        f'<div class="hero"><div><h1>{esc(page_title)}</h1>'
        f'<p class="hero-sub">真实客户端栈（WorkConnection / Board / TokenPainter / 调度器）对接进程内模拟服务端。'
        f'{scen_count_cn} 个场景各跑 {len(paths)} 个随机种子，场景得分 0–100，综合指数（维护导向）= {weight_txt}。{hero_extra}</p></div></div>'
    )
    parts.append(
        '<div class="chips">'
        f'<span class="chip">目标 <b>{args.width}×{args.height}</b></span>'
        f'<span class="chip">槽位 paint/repair/sonar <b>{k_any[1]}/{k_any[2]}/{k_any[3]}</b></span>'
        f'<span class="chip">时间加速 <b>{1.0 / k_any[4]:g}×</b>（scale {k_any[4]:g}；等效毫秒口径）</span>'
        f'<span class="chip">随机种子 <b>{len(paths)}</b> 个</span>'
        f'<span class="chip">冷却 <b>c0=1s · k=0.1s/px</b></span>'
        f'<span class="chip">生成于 <b>{esc(datetime.now().strftime("%Y-%m-%d %H:%M"))}</b></span>'
        '</div>'
    )

    # ---------------- 排名卡 ----------------
    parts.append('<div class="podium">')
    medals = {1: ("gold", "🏆 第 1 名"), 2: ("silver", "🥈 第 2 名"), 3: ("bronze", "🥉 第 3 名")}
    for rank, s in enumerate(ranked, 1):
        cls, label = medals.get(rank, ("plain", f"第 {rank} 名"))
        o = overall[s]
        ci_txt = f"±{o['ci'] * 100:.1f}" if o["ci"] else ""
        srows = []
        for scen in SCENARIOS:
            sc = scen_means[s][scen]
            srows.append(
                f'<div class="srow"><span class="lbl">{esc(SCENARIO_LABEL[scen])}</span>'
                f'<div class="track"><div class="fill" style="width:{max(1, sc):.1f}%;'
                f'background:{colors[s]}"></div></div><span class="val">{sc:.1f}</span></div>'
            )
        fill_txt = fmt_ms(raw("fill", s, "fill_ms"))
        dirty_txt = "–" if raw("attack", s, "dirty_end") is None else f"{raw('attack', s, 'dirty_end'):.0f}px"
        p95_txt = "–" if raw("attack", s, "repair_p95_ms") is None else f"p95 {raw('attack', s, 'repair_p95_ms') / 1000:.1f}s"
        parts.append(
            f'<div class="card rank-card {cls}">'
            f'<span class="medal">{esc(label)}</span>'
            f'<div class="card-name"><i class="dot" style="background:{colors[s]}"></i>{esc(disp(s))}</div>'
            f'<div class="index-line"><span class="big-index">{o["mean"] * 100:.1f}</span>'
            f'<span class="index-cap">综合指数 / 100</span></div>'
            f'<div class="ci">95% CI {ci_txt} · n={o["n"]} seeds</div>'
            f'<div class="scenario-rows">{"".join(srows)}</div>'
            f'<div class="card-foot"><span>首遍 {esc(fill_txt)}</span>'
            f'<span>攻击末端脏像素 {esc(dirty_txt)}</span><span>修复 {esc(p95_txt)}</span></div>'
            '</div>'
        )
    parts.append("</div>")

    # ---------------- 排行榜表 ----------------
    parts.append('<h2>排行榜<span class="hint">综合指数与关键指标；鼠标悬停查看更细指标见下方</span></h2>')
    parts.append('<div class="card table-wrap"><table><thead><tr>')
    hotspot_th = '<th class="num">局部热点</th>' if "hotspot" in SCENARIOS else ""
    collapse_th = '<th class="num">重创恢复</th>' if "collapse" in SCENARIOS else ""
    parts.append('<th>排名</th><th>调度器</th><th>综合指数</th><th class="num">首遍铺满</th>'
                 '<th class="num">持续抗扰</th>' + hotspot_th + collapse_th +
                 '<th class="num">突发恢复</th>'
                 '<th class="num">首遍吞吐</th><th class="num">局部性</th><th class="num">修复延迟 p95</th></tr></thead><tbody>')
    for rank, s in enumerate(ranked, 1):
        o = overall[s]
        rcls = "r1" if rank == 1 else ("r2" if rank == 2 else "")
        srows = ""
        parts.append(
            f'<tr><td><span class="rankbadge {rcls}">{rank}</span></td>'
            f'<td><div style="display:flex;align-items:center;gap:8px"><i class="dot" style="background:{colors[s]}"></i>'
            f'<b style="font-size:14px">{esc(disp(s))}</b></div></td>'
            f'<td class="index-cell"><span class="big">{o["mean"] * 100:.1f}</span>'
            f'<span class="sub"> / 100</span>'
            f'<div class="track"><div class="fill" style="width:{o["mean"] * 100:.1f}%;background:{colors[s]}"></div></div></td>'
            f'<td class="num"><div class="big">{esc(fmt_ms(raw("fill", s, "fill_ms")))}</div>'
            f'<div class="sub">t90 {esc(fmt_ms(raw("fill", s, "fill90_ms")))}</div></td>'
            f'<td class="num"><div class="big">{scen_means[s]["attack"]:.1f}<span class="sub"> / 100</span></div>'
            f'<div class="sub">末端脏 {raw_text("attack", s, "dirty_end", "{:.0f}")} px</div></td>'
            + (f'<td class="num"><div class="big">{scen_means[s]["hotspot"]:.1f}<span class="sub"> / 100</span></div>'
               f'<div class="sub">恢复均值 {raw_text("hotspot", s, "burst_mean_ms", "ms")}</div></td>'
               if "hotspot" in SCENARIOS else "")
            + f'<td class="num"><div class="big">{scen_means[s]["burst"]:.1f}<span class="sub"> / 100</span></div>'
            f'<div class="sub">未恢复 {raw_text("burst", s, "burst_unrecovered", "{:.0f}")} 次</div></td>'
            f'<td class="num"><div class="big">{raw_text("fill", s, "ok_per_s", "{:.1f}")}</div>'
            f'<div class="sub">ops/s</div></td>'
            f'<td class="num"><div class="big">{raw_text("fill", s, "avg_hop", "{:.2f}")}</div>'
            f'<div class="sub">格 / 笔</div></td>'
            f'<td class="num"><div class="big">{esc(fmt_ms(raw("attack", s, "repair_p95_ms")))}</div>'
            f'<div class="sub">n={raw_text("attack", s, "repair_n", "{:.0f}")}</div></td></tr>'
        )
    parts.append("</tbody></table></div>")

    # ---------------- 版本记录 ----------------
    if history:
        parts.append('<h2>版本记录<span class="hint">每个版本保留一栏；组内归一化会随候选集变化，跨版本比较请看同版本内相对位置或原始指标</span></h2>')
        version_labels = [v[0] for v in history]
        all_h_scheds = sorted({s for _, summary, _ in history for s in summary},
                              key=lambda s: (-(overall.get(s, {}).get("mean") or -1), s))
        parts.append('<div class="card table-wrap"><table><thead><tr><th>调度器</th>'
                     + "".join(f'<th class="num">{esc(v)}</th>' for v in version_labels)
                     + '</tr></thead><tbody>')
        for s in all_h_scheds:
            cells = []
            for _, summary, nseeds in history:
                val = summary.get(s)
                if val is None:
                    cells.append('<td class="num" style="color:#94a3b8">–</td>')
                else:
                    cells.append(
                        f'<td class="num"><span class="big">{val:.1f}</span>'
                        f'<span class="sub"> n={nseeds}</span></td>')
            parts.append(
                f'<tr><td><div style="display:flex;align-items:center;gap:8px">'
                f'<i class="dot" style="background:{colors.get(s, "#94a3b8")}"></i>'
                f'<b style="font-size:14px">{esc(disp(s))}</b></div></td>'
                + "".join(cells) + "</tr>")
        parts.append("</tbody></table></div>")

    # ---------------- 分场景维度得分 ----------------
    parts.append('<h2>分场景维度得分<span class="hint">反对数稳健 Z 归一化到 0–100</span></h2>')
    parts.append('<div class="legend">' + "".join(
        f'<span><i class="sw" style="background:{colors[s]}"></i>{esc(disp(s))}</span>' for s in scheds) + "</div>")
    parts.append('<div class="dim-grid">')
    for scen in SCENARIOS:
        k = keys[scen]
        if k:
            parts.append(dim_card(scen, k, scored[k], scheds, colors))
    parts.append("</div>")

    # ---------------- 关键原始指标对照 ----------------
    parts.append('<h2>关键原始指标对照<span class="hint">箭头 ↓ 越小越好 / ↑ 越大越好</span></h2>')
    duel_rows = [
        ("fill", "fill_ms", "首遍铺满耗时", "↓", fmt_ms),
        ("fill", "fill90_ms", "首遍铺满 t90", "↓", fmt_ms),
        ("fill", "ok_per_s", "首遍吞吐", "↑", lambda v: "–" if v is None else f"{v:.2f} ops/s"),
        ("fill", "avg_hop", "首遍平均跳距", "↓", lambda v: "–" if v is None else f"{v:.2f} 格"),
        ("fill", "noop_pct", "首遍空转占比", "↓", lambda v: "–" if v is None else f"{v:.1f} %"),
        ("attack", "dirty_end", "攻击窗口末端脏像素", "↓", lambda v: "–" if v is None else f"{v:.0f} px"),
        ("attack", "dirty_avg", "攻击窗口脏像素均值", "↓", lambda v: "–" if v is None else f"{v:.1f} px"),
        ("attack", "repair_p95_ms", "修复延迟 p95", "↓", fmt_ms),
        ("attack", "ok_repair", "repair 槽 OK 笔数", "↑", lambda v: "–" if v is None else f"{v:.0f}"),
        ("attack", "noop_pct", "攻击窗口空转占比", "↓", lambda v: "–" if v is None else f"{v:.1f} %"),
        ("attack", "ok_per_s", "攻击窗口吞吐", "↑", lambda v: "–" if v is None else f"{v:.2f} ops/s"),
        ("collapse", "burst_mean_ms", "重创恢复时长", "↓", fmt_ms),
        ("collapse", "burst_unrecovered", "未恢复重创次数", "↓", lambda v: "–" if v is None else f"{v:.1f} 次"),
        ("collapse", "dirty_avg", "重创窗口脏像素均值", "↓", lambda v: "–" if v is None else f"{v:.1f} px"),
        ("burst", "burst_unrecovered", "未恢复爆发次数", "↓", lambda v: "–" if v is None else f"{v:.1f} 次"),
        ("burst", "dirty_end", "爆发窗口末端脏像素", "↓", lambda v: "–" if v is None else f"{v:.0f} px"),
        ("burst", "ok_repair", "repair 槽 OK 笔数", "↑", lambda v: "–" if v is None else f"{v:.0f}"),
    ]
    parts.append('<div class="card metric-duel">' + metric_duel_chart(duel_rows, scheds, colors, raw_by_scen) + "</div>")

    # ---------------- 分场景明细 ----------------
    parts.append('<h2>分场景明细<span class="hint">多 seed 均值 ± 标准差（n>1 时显示）</span></h2>')
    for scen in SCENARIOS:
        r = raw_by_scen.get(scen, {})
        if not r:
            continue
        parts.append('<div class="card" style="padding:16px 18px 10px;margin-bottom:14px">'
                     f'<div style="display:flex;align-items:baseline;gap:8px">'
                     f'<span class="scen-tag">{esc(scen)}</span><b style="font-size:15px">{esc(SCENARIO_LABEL[scen])}</b>'
                     f'<span style="color:#94a3b8;font-size:12px">{esc(SCENARIO_DESC[scen])}</span></div>')
        parts.append('<div class="table-wrap"><table class="raw-table"><thead><tr><th>指标</th>'
                     + "".join(f'<th class="num">{esc(disp(s))}</th>' for s in scheds) + "</tr></thead><tbody>")
        for field, label, spec, _ in RAW_TABLES[scen]:
            cells = "".join(
                f'<td class="num">{esc(raw_text(scen, s, field, spec))}</td>' for s in scheds)
            parts.append(f"<tr><td>{esc(label)}</td>{cells}</tr>")
        parts.append("</tbody></table></div></div>")

    # ---------------- 方法说明 ----------------
    parts.append('<div class="card notes"><b>测评方法</b><ul>')
    parts.append('<li><b>被测对象</b>：真实客户端栈（WorkConnection + Board + TokenPainter + 调度器）；仅传输层替换为进程内模拟服务端（同协议 RULES/TICK/BATCH、按 uid 冷却、声呐菱形反馈、随机覆盖注入）。</li>')
    if hard_suite:
        scen_note = (
            f"硬配置（--preset hard）：fill = 空画布铺满 {args.width}×{args.height} 合成彩色目标（仅 paint 槽）；"
            "attack = 铺满后 60 s 内按 25 px/等效秒持续随机覆盖并观察恢复；"
            "hotspot = 铺满后每 15 s 随机覆盖一个 10×10 局部方块（70 s 窗口）；"
            "collapse = 铺满后开局一次性静默覆盖 45% known 像素、之后不再注入，槽位限定 8/8/4，测量全图重新正确的恢复时间与积分脏像素（120 s 窗口，所有策略自然恢复完成，避免 70 s 边界截断）；"
            "burst = 铺满后每 15 s 一次性覆盖 30 px（70 s 窗口）。")
    else:
        scen_note = (
            "fill = 空画布铺满 32×24 合成彩色目标（仅 paint 槽）；"
            "attack = 铺满后 60 s 内按 10 px/等效秒持续随机覆盖并观察恢复；"
            "burst = 铺满后每 20 s 一次性覆盖 30 px（60 s 窗口）。")
    parts.append(f'<li><b>场景</b>：{esc(scen_note)}</li>')
    parts.append(f'<li><b>评分</b>：每场景内按维度做<b>反对数稳健 Z 归一化</b>——cost/gain 指标取方向化对数（cost: −ln x，gain: ln x），以组内中位数为中心、max(1.4826·MAD, IQR/1.349, 0.15) 为尺度，截断到 ±2.5 后经 sigmoid 映射到 0–1（百分比/比例类保留绝对 1−x/100 或 x/100；修复延迟乘覆盖因子防止"修得少→均值低"的幸存者偏差）；再按维度权重加权几何平均 ×100。综合指数以<b>维护为主</b>：{weight_txt}；attack 权重向修复结果倾斜（战损恢复率 3.0、修复均值/p95 各 1.5、修复产出 0.4、覆盖 0.3；吞吐 0.4、冷却 0.1、空转 0.3、局部性 0.2）；collapse 权重向重创恢复倾斜（恢复率 2.4、恢复时长 1.4、恢复上限 0.6、未恢复 1.2、脏像素均值 1.2；吞吐 0.4、冷却 0.1、空转 0.2、局部性 0.2）。</li>')
    parts.append(f'<li><b>统计</b>：{len(paths)} 个随机种子独立运行；综合指数报 mean 与 95% CI（±1.96·σ/√n，n&lt;2 时为 0）；原始指标为多 seed 均值 ± 标准差。</li>')
    parts.append('<li><b>来源</b>：<code>ref-py</code> = concertb/lgs-paintboard-2027-py 的调度主干（单池、蛇形切片、96 格内最近 suspect 修复）；<code>ref-go</code> = zzwdsj/LGS-Paintboard-2027-GPT-plan 的调度主干（单池、Hilbert 切片、全局最近修复）；<code>full-go</code> = 同一 zzwdsj 的完整调度层移植（双层目标、六线工作区+邻区协防/拍卖、瓦片权重 VisualScore、token 前景/背景交接、duty 判定、scout 巡检；caption/选址/尺寸自适应属 Bot 层未测；离线模拟服务端无公共流，空闲 token 用声呐密铺中心巡逻取观测）；<code>naive</code> = 正确检查冷却的行序轮询基线（无局部性/修复/声呐）；<code>chaos-guard</code>（chaosGuard v1）= 本仓库阈值恢复基线（单池不预分区，初始/恢复全铺满，第一遍后全部 sonar+repair；30s 新鲜窗口估算合法像素率 &lt;60% 进恢复、&gt;65% 回守卫）；<code>chaos-guard-p02</code>（chaosGuard v2）= P0-2 状态模型（Belief tick 单调 + 乐观 OK + attempted + duty 2min 半衰判丢；阈值合法率由 Belief + 新鲜度重建）；<code>chaos-guard-v3</code>（chaosGuard v3）= 在 v2 上把全铺满/恢复选点改为动态软区域（按各 token 当前位置每 0.2s 等效重算全图 Voronoi 归属，本区 d、跨区 d+4+d/5 软代价）与尾部匹配（剩余候选 ≤2×槽位时全局距离升序贪心匹配）；<code>classic</code> / <code>newsch1122</code> 为本仓库策略。</li>')
    parts.append(f'<li><b>口径提示</b>：等效毫秒按时间加速比换算；槽位 {k_any[1]}/{k_any[2]}/{k_any[3]} 固定；不同配置（槽位/scale/场景）的综合指数不可直接比较；修复 p95 样本少时波动大，需结合恢复次数与脏像素一起看。</li>')
    parts.append('</ul></div>')
    parts.append('<div class="footer">generated by tools/scheduler_leaderboard.py · 数据源：'
                 + esc(", ".join(Path(p).name for p in paths)) + "</div>")
    parts.append("</div></body></html>")
    return "\n".join(parts)


def overall_by_scheduler(csv_paths):
    """一组 seed CSV 内每个调度器的综合指数均值（0–100）。"""
    per = []
    scheds = set()
    for p in csv_paths:
        rows = sr.load_rows([p])
        g = sr.aggregate(rows)
        sc = {k: sr.score_group(v) for k, v in g.items()}
        per.append((g, sc))
        for grp in g.values():
            scheds.update(grp)
    summary = {}
    for s in sorted(scheds):
        vals = []
        for g, sc in per:
            v, _ = overall_from(g, sc, s)
            if v is not None:
                vals.append(v * 100.0)
        if vals:
            summary[s] = sum(vals) / len(vals)
    return summary, len(per)


def discover_versions(root):
    """扫描 <root>/<version>/seed_*.csv，返回自然排序后的版本列表。"""
    import re
    out = []
    rootp = Path(root)
    if not rootp.is_dir():
        return out
    for d in sorted(rootp.iterdir(), key=lambda x: [int(t) if t.isdigit() else t
                                                     for t in re.split(r"(\d+)", x.name)]):
        if not d.is_dir() or d.name == "hard" or d.name.startswith("hard-"):
            # hard/ 与 hard-*/ 是独立硬配置套件（5 场景/不同权重），
            # 不并入默认版本记录
            continue
        csvs = sorted(str(p) for p in d.glob("*.csv"))
        if csvs:
            out.append((d.name, csvs))
    return out


def main(argv):
    ap = argparse.ArgumentParser(description="调度器测评排行榜（AA 风格）")
    ap.add_argument("csv", nargs="+", help="scheduler-eval --csv 产生的文件（每个可为一个 seed）")
    ap.add_argument("--html", default="scheduler_leaderboard.html")
    ap.add_argument("--suite", choices=["default", "hard"], default="default",
                    help="hard：高区分度硬配置（场景 fill/attack/hotspot/collapse/burst，权重 10/35/20/20/15）")
    ap.add_argument("--history-dir", default="",
                    help="版本归档目录：每个 <version>/*.csv 子目录算一个版本，排行榜额外输出每版本一栏的版本记录")
    ap.add_argument("--width", type=int, default=32)
    ap.add_argument("--height", type=int, default=24)
    args = ap.parse_args(argv)
    if args.suite == "hard":
        SCENARIOS[:] = ["fill", "attack", "hotspot", "collapse", "burst"]
        WEIGHTS.clear()
        WEIGHTS.update({"fill": 0.10, "attack": 0.35, "hotspot": 0.20,
                        "collapse": 0.20, "burst": 0.15})

    paths = args.csv
    per_seed = []
    all_rows = []
    for p in paths:
        rows = sr.load_rows([p])
        all_rows += rows
        g = sr.aggregate(rows)
        sc = {k: sr.score_group(v) for k, v in g.items()}
        per_seed.append((g, sc))
    groups = sr.aggregate(all_rows)
    scored = {k: sr.score_group(v) for k, v in groups.items()}
    scheds = sorted({s for g in groups.values() for s in g})
    if not scheds:
        print("no schedulers found in CSV", file=sys.stderr)
        return 1
    colors = {s: sr.color_for(s, i) for i, s in enumerate(scheds)}

    # 终端摘要
    overall_series = {s: [] for s in scheds}
    for g, sc in per_seed:
        for s in scheds:
            v, _ = overall_from(g, sc, s)
            if v is not None:
                overall_series[s].append(v)
    print("Scheduler leaderboard")
    print(f"seeds={len(paths)} schedulers={scheds}")
    rank = []
    for s in scheds:
        vals = overall_series[s]
        if vals:
            rank.append((sum(vals) / len(vals), s, vals))
    for i, (m, s, vals) in enumerate(sorted(rank, reverse=True), 1):
        sd = statistics.pstdev(vals) if len(vals) > 1 else 0.0
        print(f"  #{i} {s:<12} overall={m * 100:5.1f} (sd {sd * 100:.1f}, n={len(vals)})")

    history = []
    if args.history_dir:
        for label, csvs in discover_versions(args.history_dir):
            summary, nseeds = overall_by_scheduler(csvs)
            if summary:
                history.append((label, summary, nseeds))
        if history:
            print("versions: " + ", ".join(f"{label}({n})" for label, _, n in history))
    html_doc = build_html(paths, groups, scored, per_seed, scheds, colors, args,
                          history=history)
    with open(args.html, "w") as fh:
        fh.write(html_doc)
    print(f"leaderboard: {args.html}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
