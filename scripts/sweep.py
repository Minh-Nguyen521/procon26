#!/usr/bin/env python3
"""sweep.py — offline parameter sweep harness over bench5.

Runs the full greedy->beam->SA pipeline over the official 本選 maps (+ an
optional generated-map suite), varying one or two env-overridable parameters,
aggregating the lexicographic score (uniqueTypes, dailyTypes, portions) per
configuration, and appending every row to sweep_results.csv.

Usage:
  python3 scripts/sweep.py W_UDON 500 1000 2000
  python3 scripts/sweep.py BEAM_WIDTH 32 64 128 --maps official,gen:42
  python3 scripts/sweep.py W_UDON 500 1000 --with W_DAILY_CHAIN 50000 100000
  python3 scripts/sweep.py FP 100 200 400 --iters 200000 --jobs 8

Overridable params (bench5 env vars): W_CHAIN, W_DAILY (alias W_DAILY_CHAIN),
W_UDON, W_ROAD_JAM, W_ROAD_STOPS, BEAM_MS, BEAM_WIDTH, BEAM_BRANCH,
SA_RESTARTS (argv), FP (argv), ENDGAME_*, HORIZON, plus any other env var
consumed by bench5.
"""

import argparse
import csv
import glob
import itertools
import os
import re
import subprocess
import sys
from concurrent.futures import ProcessPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BENCH = os.path.join(ROOT, "build-cmake", "bench5")
CONV = os.path.join(ROOT, "scripts", "conv_testgame.py")
OUT_CSV = os.path.join(ROOT, "sweep_results.csv")

SCORE_RE = re.compile(r"portions=(\-?\d+) dailyTypes=(\-?\d+) uniqueTypes=(\-?\d+)")


def official_maps():
    maps = []
    for d in ("本選問題_1日目", "本選day2"):
        maps += sorted(glob.glob(os.path.join(ROOT, "test_games", d, "*.json")))
    return maps


def live5_maps():
    # The 5 live H2H practice boards (Nov-20 batch): *.board.json saved from
    # /api/game/config, converted with conv_testgame.py. Excludes raw
    # replay-frame dumps (*.json without .board).
    return sorted(glob.glob(os.path.join(ROOT, "test_games", "live5", "*.board.json")))


def gen_maps(seed):
    out = f"/tmp/genmaps_s{seed}"
    if not glob.glob(os.path.join(out, "gen_*.json")):
        subprocess.run(
            [
                sys.executable,
                os.path.join(ROOT, "scripts", "gen_maps.py"),
                "--n",
                "30",
                "--seed",
                str(seed),
                "--out",
                out,
            ],
            check=True,
            capture_output=True,
        )
    # skip *_official.json twins (same maps, different format) to avoid dupes
    return [
        f
        for f in sorted(glob.glob(os.path.join(out, "gen_*.json")))
        if not f.endswith("_official.json")
    ]


def parse_map_suite(spec):
    suites = []
    for part in spec.split(","):
        part = part.strip()
        if part == "official":
            suites += official_maps()
        elif part == "live5":
            suites += live5_maps()
        elif part.startswith("gen:"):
            suites += gen_maps(int(part[4:]))
        else:
            sys.exit(f"unknown map suite: {part}")
    if not suites:
        sys.exit("no maps selected")
    return suites


def run_one(args):
    map_json, iters, env_extra = args
    env = dict(os.environ)
    env.update(env_extra)
    env.setdefault("AUTO_K", "1")
    env.setdefault("MATCH_MASK", "1")
    try:
        inp = subprocess.run(
            [sys.executable, CONV, map_json], capture_output=True, text=True, check=True
        ).stdout
        # PAIRED replicates: same seeds across configs => diffs isolate the
        # swept param from SA noise. Median over replicates is robust.
        reps = int(env.get("SWEEP_REPEATS", "1"))
        scores = []
        for r in range(reps):
            renv = dict(env)
            if reps > 1:
                renv["BENCH_SEED"] = str(1000 * (r + 1))
            rr = subprocess.run(
                [BENCH, "new", str(iters), "4", "200"],
                input=inp,
                capture_output=True,
                text=True,
                env=renv,
                timeout=600,
            )
            m = SCORE_RE.search(rr.stdout)
            if m:
                p, d, u = map(int, m.groups())
                scores.append((u, d, p))  # lexicographic: unique > daily > portions
        if scores:
            # median by lexicographic tuple: sort and take middle
            scores.sort()
            return scores[len(scores) // 2]
    except Exception:
        pass
    return (-1, -1, -1)  # failed run: sink it to the bottom of every metric


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("param", help="env var to sweep (e.g. W_UDON)")
    ap.add_argument("values", nargs="+", help="values for the primary param")
    ap.add_argument(
        "--with",
        dest="param2",
        metavar="VAR",
        help="secondary param (1-D cross product)",
    )
    ap.add_argument(
        "--with-values",
        nargs="+",
        type=str,
        default=None,
        help="values for the secondary param",
    )
    ap.add_argument(
        "--maps",
        default="official",
        help="official, gen:<seed>, or comma list (default: official)",
    )
    ap.add_argument("--iters", type=int, default=200000)
    ap.add_argument(
        "--repeats",
        type=int,
        default=1,
        help="seeded SA replicates per (map,config); reports median",
    )
    ap.add_argument("--jobs", type=int, default=os.cpu_count())
    ap.add_argument("--tag", default="", help="label appended to each CSV row")
    args = ap.parse_args()
    if args.param2 and not args.with_values:
        sys.exit("--with requires --with-values")

    maps = parse_map_suite(args.maps)
    combos = [
        (args.param, v, args.param2, v2)
        for v in args.values
        for v2 in (args.with_values if args.with_values else [None])
    ]

    rows = []
    for pname, pval, qname, qval in combos:
        env_extra = {pname: str(pval)}
        if qname:
            env_extra[qname] = str(qval)
        if args.repeats > 1:
            env_extra["SWEEP_REPEATS"] = str(args.repeats)
        label = f"{pname}={pval}" + (f" {qname}={qval}" if qname else "")
        print(f"=== sweep {label} over {len(maps)} maps @ {args.iters} iters ===")
        with ProcessPoolExecutor(max_workers=args.jobs) as ex:
            results = list(ex.map(run_one, [(m, args.iters, env_extra) for m in maps]))
        us = [r[0] for r in results]
        ds = [r[1] for r in results]
        ps = [r[2] for r in results]
        # worst map under the lexicographic tuple (ignoring failed runs)
        valid = [r for r in results if r[0] >= 0]
        worst = min(valid) if valid else (-1, -1, -1)
        row = {
            "tag": args.tag,
            "param1": pname,
            "value1": pval,
            "param2": qname or "",
            "value2": qval if qval is not None else "",
            "maps": len(maps),
            "iters": args.iters,
            "mean_unique": round(sum(us) / len(us), 2),
            "mean_daily": round(sum(ds) / len(ds), 2),
            "mean_portions": round(sum(ps) / len(ps), 2),
            "worst_unique": worst[0],
            "worst_daily": worst[1],
            "worst_portions": worst[2],
            "failures": sum(1 for r in results if r[0] < 0),
        }
        rows.append(row)
        print(
            f"    {label}: unique={row['mean_unique']} daily={row['mean_daily']}"
            f" portions={row['mean_portions']}"
            f" worst=({row['worst_unique']},{row['worst_daily']},{row['worst_portions']})"
            f" fails={row['failures']}"
        )

    new_file = not os.path.exists(OUT_CSV)
    with open(OUT_CSV, "a", newline="") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        if new_file:
            w.writeheader()
        w.writerows(rows)
    print(f"appended {len(rows)} rows -> {OUT_CSV}")

    best = max(
        rows, key=lambda r: (r["mean_unique"], r["mean_daily"], r["mean_portions"])
    )
    print(
        "BEST:",
        f"{best['param1']}={best['value1']}"
        + (f" {best['param2']}={best['value2']}" if best["param2"] else ""),
    )


if __name__ == "__main__":
    main()
