#!/usr/bin/env python3
"""Sequential paired A/B (no ProcessPool): mirrors paired_ab.run_pair exactly.
Usage: python3 scripts/paired_ab_seq.py VAR=1 ... --vs VAR=0 ... [--maps live5] [--seeds ...] [--iters N] [--restarts N] [--fp N] [--max-pairs N]
Prints each pair as it finishes (unbuffered), aggregates at the end."""

import argparse, itertools, os, re, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "scripts"))
sys.path.insert(0, ROOT)
BENCH = os.environ.get("BENCH_OVERRIDE") or os.path.join(ROOT, "build-cmake", "bench5")
BENCH_B = os.environ.get("BENCH_B_OVERRIDE") or BENCH
CONV = os.path.join(ROOT, "scripts", "conv_testgame.py")

ap = argparse.ArgumentParser()
ap.add_argument("arm_a", nargs="+")
ap.add_argument("--vs", nargs="+", required=True)
ap.add_argument("--maps", default="live5")
ap.add_argument("--seeds", default="1000,2000,3000,4000,5000")
ap.add_argument("--iters", type=int, default=200000)
ap.add_argument("--restarts", type=int, default=4)
ap.add_argument("--fp", type=int, default=200)
ap.add_argument("--max-pairs", type=int, default=40)
ap.add_argument("--roads", action="store_true")
args = ap.parse_args()

# import map-listing logic from paired_ab
import importlib.util

spec = importlib.util.spec_from_file_location(
    "pab", os.path.join(ROOT, "scripts", "paired_ab.py")
)
pab = importlib.util.module_from_spec(spec)
try:
    spec.loader.exec_module(pab)
except SystemExit:
    pass


def parse_arm(items):
    d = {}
    for it in items:
        k, v = it.split("=", 1)
        d[k] = v
    return d


env_a = parse_arm(args.arm_a)
env_b = parse_arm(args.vs)
maps = pab.map_suite(args.maps)
seeds = [int(s) for s in args.seeds.split(",")]
jobs = [(m, s) for m, s in itertools.product(maps, seeds)][: args.max_pairs]


def parse_res(out):
    m = re.findall(r"portions=(\d+) dailyTypes=(\d+)", out)
    if not m:
        m = re.findall(r"portions=(\d+) daily=(\d+)", out)
    if not m:
        return None
    p, d = map(int, m[-1])
    return (0, d, p)  # unit placeholder


results = []
wins = losses = ties = 0
srv_diffs = []
for i, (mf, seed) in enumerate(jobs):
    env = {"AUTO_K": "1", "MATCH_MASK": "1", "BENCH_SEED": str(seed)}
    if "SA_MODE" not in env_a or env_a.get("SA_MODE") != "wclock":
        env.setdefault("SA_SEQ_FORCE", "1")
    try:
        inp = subprocess.run(
            [sys.executable, CONV] + (["--roads"] if args.roads else []) + [mf],
            capture_output=True,
            text=True,
        ).stdout
    except Exception as e:
        print(f"[{i + 1}/{len(jobs)}] conv ERROR {e}", flush=True)
        continue
    mode = env_a.get("SA_MODE", "new")
    res = {}
    ok = True
    t0 = time.time()
    for arm, ae in (("A", env_a), ("B", env_b)):
        e2 = dict(os.environ)
        e2.update({k: v for k, v in env.items()})
        e2.update({k: v for k, v in ae.items()})
        try:
            bench_bin = BENCH if arm == "A" else BENCH_B
            r = subprocess.run(
                [bench_bin, mode, str(args.iters), str(args.restarts), str(args.fp)],
                input=inp,
                capture_output=True,
                text=True,
                env=e2,
                timeout=1200,
            )
            val = parse_res(r.stdout)
        except subprocess.TimeoutExpired:
            val = None
            print(f"    arm {arm} TIMEOUT 1200s", flush=True)
        if val is None:
            print(
                f"    arm {arm} no-parse; rc={getattr(r, 'returncode', '?')}; stdout tail={(r.stdout[-200:] if getattr(r, 'stdout', None) else '(empty)')!r}",
                flush=True,
            )
            ok = False
            break
        res[arm] = val
    if not ok:
        continue
    a, b = res["A"], res["B"]
    if a > b:
        w = "A+"
        wins += 1
    elif a < b:
        w = "B+"
        losses += 1
    else:
        w = "="
        ties += 1
    srv_diffs.append(a[2] - b[2])
    print(
        f"[{i + 1}/{len(jobs)}] {os.path.basename(mf)[:8]} s{seed}: "
        f"A d{a[1]},p{a[2]}  B d{b[1]},p{b[2]}  -> {w}  ({time.time() - t0:.0f}s)",
        flush=True,
    )
    results.append((mf, seed, a, b))

n = wins + losses + ties
if srv_diffs:
    mean = sum(srv_diffs) / len(srv_diffs)
    print(
        f"\nW{wins} L{losses} T{ties}  n={n}  mean dPortions(A-B)={mean:+.1f}",
        flush=True,
    )
    try:
        import statistics

        sd = statistics.stdev(srv_diffs) if len(srv_diffs) > 1 else 1
        se = sd / len(srv_diffs) ** 0.5
        print(f"95% CI approx [{mean - 2 * se:+.1f}, {mean + 2 * se:+.1f}]", flush=True)
    except Exception:
        pass
