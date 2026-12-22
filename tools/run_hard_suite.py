#!/usr/bin/env python3
"""高区分度硬配置评测套件（--preset hard）。

对每个 seed 并行运行全部调度器，合并为 docs/scheduler-eval/hard/seed_<seed>.csv，
再生成 scheduler_leaderboard_hard.html（--suite hard，fill/attack/hotspot/collapse/burst）。

用法：
  python3 tools/run_hard_suite.py --jobs 4
  python3 tools/run_hard_suite.py --seeds 20261217,20261218,20261219 --html scheduler_leaderboard_hard.html
"""

import argparse
import csv
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_SCHEDULERS = [
    "classic", "newsch1122", "ref-py", "ref-go", "full-go",
    "chaos-guard", "chaos-guard-p02", "chaos-guard-v3", "chaos-guard-v4",
    "naive",
]
SCENARIO_ORDER = ["fill", "attack", "hotspot", "collapse", "burst"]


def run_one(exe, seed, sched, out_csv):
    cmd = [str(exe), "--preset", "hard", "--scheduler", sched,
           "--seed", str(seed), "--csv", str(out_csv)]
    proc = subprocess.run(cmd, cwd=str(ROOT), stdout=subprocess.DEVNULL,
                          stderr=subprocess.PIPE, timeout=900)
    if proc.returncode != 0:
        raise RuntimeError(
            f"scheduler-eval failed seed={seed} sched={sched} rc={proc.returncode}: "
            + proc.stderr.decode("utf-8", "replace")[-500:])
    if not out_csv.exists():
        raise RuntimeError(f"missing output CSV {out_csv}")
    return seed, sched, out_csv


def merge_seed_csv(paths_in_order, dest):
    header = None
    rows = []
    for p in paths_in_order:
        with p.open(newline="") as fh:
            reader = csv.reader(fh)
            h = next(reader, None)
            if h is None:
                continue
            if header is None:
                header = h
            elif h != header:
                raise RuntimeError(f"CSV header mismatch in {p}")
            rows.extend(reader)
    # 按场景固定顺序、调度器顺序排序，便于人工查看与复核
    scen_rank = {s: i for i, s in enumerate(SCENARIO_ORDER)}
    rows.sort(key=lambda r: (scen_rank.get(r[0], 99), r[1]))
    with dest.open("w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(header)
        w.writerows(rows)


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--seeds", default="20261217,20261218,20261219")
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--exe", default=str(ROOT / "scheduler-eval"))
    ap.add_argument("--out-dir", default=str(ROOT / "docs/scheduler-eval/hard"))
    ap.add_argument("--html", default=str(ROOT / "scheduler_leaderboard_hard.html"))
    ap.add_argument("--no-leaderboard", action="store_true")
    args = ap.parse_args(argv)

    seeds = [s.strip() for s in args.seeds.split(",") if s.strip()]
    if not seeds:
        print("no seeds", file=sys.stderr)
        return 2
    exe = Path(args.exe)
    if not exe.exists():
        print(f"missing executable: {exe} (run: make scheduler-eval)", file=sys.stderr)
        return 2
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(prefix="hard_eval_"))
    try:
        tasks = []
        with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            futs = []
            for seed in seeds:
                sdir = tmp / seed
                sdir.mkdir(parents=True, exist_ok=True)
                for sched in DEFAULT_SCHEDULERS:
                    out_csv = sdir / f"{sched}.csv"
                    tasks.append((seed, sched, out_csv))
                    futs.append(pool.submit(run_one, exe, seed, sched, out_csv))
            done = 0
            for fut in futs:
                seed, sched, _ = fut.result()
                done += 1
                print(f"[{done}/{len(futs)}] seed={seed} sched={sched}", flush=True)
        merged = []
        for seed in seeds:
            dest = out_dir / f"seed_{seed}.csv"
            paths = [tmp / seed / f"{s}.csv" for s in DEFAULT_SCHEDULERS]
            merge_seed_csv(paths, dest)
            merged.append(str(dest))
            print(f"wrote {dest}", flush=True)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    if not args.no_leaderboard:
        cmd = [sys.executable, str(ROOT / "tools/scheduler_leaderboard.py"),
               *merged, "--suite", "hard", "--width", "48", "--height", "36",
               "--html", args.html]
        print("+ " + " ".join(cmd))
        subprocess.run(cmd, cwd=str(ROOT), check=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
