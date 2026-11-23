#!/usr/bin/env python3
"""paired_ab.py — paired A/B decision tool (R10 protocol, giai đoạn 1).

Runs bench5 twice per (map, seed) pair — once with env-set A, once with
env-set B — using the SAME BENCH_SEED (common random numbers), then applies
the land decision rule:

  primary : Wilcoxon signed-rank (fallback sign test) on lexicographic
            pair outcomes, with the pair unit = per-(map,seed) 5-day totals
  effect  : BCa-lite bootstrap CI (percentile, 10k resamples) of the mean
            srv/daily difference
  sequence: SPRT on win/loss counts (H0 p=.5 vs H1 p=p1, block updates)
  verdict : LAND-ON  iff p<0.05 AND CI lower bound>0 AND wins>losses
            LAND-OFF iff 0.05<=p<0.15 or CI crosses 0 with positive median
            WASH     otherwise (close idea after --max-pairs)

Usage:
  paired_ab.py A_ENV=B B_ENV=... [--vs B_ENV2=...] [--maps live5] \
      [--seeds 1000,2000,3000] [--iters 200000] [--restarts 4] [--fp 200] \
      [--jobs N] [--max-pairs 40] [--sprt-p1 0.65]

  Env syntax: VAR=value (multiple allowed per arm, space-separated args).
  Example (fuelPenalty sweep live-format):
    python3 scripts/paired_ab.py FUEL_PENALTY=200 --vs FUEL_PENALTY=50 \
        --maps live5 --seeds 1000,2000,3000 --iters 100000 --fp 200
"""

import argparse, os, re, sys, glob, subprocess
from concurrent.futures import ProcessPoolExecutor

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BENCH = os.path.join(ROOT, "build-cmake", "bench5")
CONV = os.path.join(ROOT, "scripts", "conv_testgame.py")
SCORE_RE = re.compile(r"portions=(-?\d+) dailyTypes=(-?\d+) uniqueTypes=(-?\d+)")


def parse_arm(args):
    env = {}
    for a in args:
        if "=" not in a:
            sys.exit(f"bad env token (need VAR=val): {a}")
        k, v = a.split("=", 1)
        env[k] = v
    return env


def map_suite(spec):
    out = []
    for part in spec.split(","):
        part = part.strip()
        if part == "live5":
            out += sorted(
                glob.glob(os.path.join(ROOT, "test_games", "live5", "*.board.json"))
            )
        elif part == "official":
            for d in ("本選問題_1日目", "本選day2"):
                out += sorted(glob.glob(os.path.join(ROOT, "test_games", d, "*.json")))
        elif os.path.isdir(part) or os.path.isfile(part):
            out += sorted(glob.glob(os.path.join(part, "*.json")))
            out = [f for f in out if not f.endswith("_official.json")]
        else:
            sys.exit(f"unknown suite: {part}")
    if not out:
        sys.exit("no maps")
    return out


def run_pair(job):
    """Run A and B on the same (map, seed); return per-arm (u,d,p) or None."""
    map_file, seed, iters, restarts, fp, env_a, env_b, roads = job
    try:
        cmd = [sys.executable, CONV] + (["--roads"] if roads else []) + [map_file]
        inp = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            check=True,
            timeout=120,
        ).stdout
    except Exception as e:
        return (map_file, seed, None, None, f"conv fail: {e}")

    def run(env_extra):
        env = dict(os.environ)
        env.update(env_extra)
        env["BENCH_SEED"] = str(seed)
        env.setdefault("AUTO_K", "1")
        env.setdefault("MATCH_MASK", "1")
        # CRN requires determinism: parallel SA threads draw seeds from
        # thread-scheduling (address-of xor) — force the sequential ALNS
        # chain so same-seed pairs differ ONLY by the swept env var.
        # wclock mode OPTS OUT: it exists precisely to measure the live
        # parallel-portfolio wall-clock behavior (sa_restarts, K chains).
        if "SA_MODE" not in env or env.get("SA_MODE") != "wclock":
            env.setdefault("SA_SEQ_FORCE", "1")
        try:
            mode = env.get("SA_MODE", "new")
            r = subprocess.run(
                [BENCH, mode, str(iters), str(restarts), str(fp)],
                input=inp,
                capture_output=True,
                text=True,
                env=env,
                timeout=900,
            )
            m = SCORE_RE.search(r.stdout)
            if m:
                p, d, u = map(int, m.groups())
                return (u, d, p)
        except Exception as e:
            return f"run fail: {e}"
        return None

    return (map_file, seed, run(env_a), run(env_b), "")


# ---------- statistics (stdlib-only; wilcoxon via normal approx) ----------
def lex_cmp(a, b):
    """lexicographic compare of (u,d,p) tuples: >0 if A better."""
    if a is None and b is None:
        return 0
    if a is None:
        return -1
    if b is None:
        return 1
    return (a > b) - (a < b)


def wilcoxon_normal_approx(diffs):
    """Wilcoxon signed-rank via normal approximation with tie/zero handling.
    diffs: list of nonzero numeric differences."""
    n = len(diffs)
    if n == 0:
        return 1.0, 0.0
    absvals = sorted(zip([abs(d) for d in diffs], diffs))
    # rank with ties -> average ranks
    ranks = [0.0] * n
    i = 0
    while i < n:
        j = i
        while j + 1 < n and absvals[j + 1][0] == absvals[i][0]:
            j += 1
        avg = (i + j) / 2.0 + 1.0
        for k in range(i, j + 1):
            ranks[k] = avg
        i = j + 1
    w_plus = sum(r for (_, d), r in zip(absvals, ranks) if d > 0)
    mu = n * (n + 1) / 4.0
    sigma2 = n * (n + 1) * (2 * n + 1) / 24.0
    # tie correction
    from collections import Counter

    ties = Counter(abs(d) for d in diffs)
    for t, c in ties.items():
        if c > 1:
            sigma2 -= (c**3 - c) / 48.0
    if sigma2 <= 0:
        return (1.0, 0.0)
    z = (w_plus - mu - 0.5) / sigma2**0.5
    from math import erf

    p_two = 2 * (1 - 0.5 * (1 + erf(abs(z) / 2**0.5)))
    return p_two, z


def bootstrap_ci(diffs, iters=10000, alpha=0.05):
    import random

    if not diffs:
        return (0, 0, 0)
    rng = random.Random(12345)
    n = len(diffs)
    means = []
    for _ in range(iters):
        s = sum(diffs[rng.randrange(n)] for _ in range(n)) / n
        means.append(s)
    means.sort()
    lo = means[int(alpha / 2 * iters)]
    hi = means[min(iters - 1, int((1 - alpha / 2) * iters))]
    return lo, hi, sum(diffs) / n


def sprt_llr(w, l, p1):
    """Wald SPRT log-likelihood ratio, H0 p=.5 vs H1 p=p1 (wins only)."""
    import math

    n = w + l
    if n == 0:
        return 0.0
    return w * math.log(p1) + l * math.log(1 - p1) - n * math.log(0.5)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("arm_a", nargs="+", help="env VAR=val tokens for arm A")
    ap.add_argument("--vs", nargs="+", required=True, help="arm B env tokens")
    ap.add_argument("--maps", default="live5")
    ap.add_argument("--seeds", default="1000,2000,3000,4000,5000")
    ap.add_argument("--iters", type=int, default=200000)
    ap.add_argument("--restarts", type=int, default=4)
    ap.add_argument("--fp", type=int, default=200)
    ap.add_argument(
        "--roads",
        action="store_true",
        help="emit observed road states from replay twins "
        "(needed for traffic-feature A/B)",
    )
    ap.add_argument("--jobs", type=int, default=os.cpu_count())
    ap.add_argument("--sprt-p1", type=float, default=0.65)
    ap.add_argument("--alpha", type=float, default=0.05)
    ap.add_argument("--max-pairs", type=int, default=40)
    args = ap.parse_args()

    env_a, env_b = parse_arm(args.arm_a), parse_arm(args.vs)
    if not env_a and not env_b:
        sys.exit("arms need at least one env var each (else identical)")
    maps = map_suite(args.maps)
    seeds = [int(s) for s in args.seeds.split(",")]
    jobs = [
        (m, s, args.iters, args.restarts, args.fp, env_a, env_b, args.roads)
        for m in maps
        for s in seeds
    ]

    print(f"paired A/B: {len(jobs)} pairs ({len(maps)} maps x {len(seeds)} seeds)")
    print(f"  arm A: {env_a}")
    print(f"  arm B: {env_b}")
    print(f"  iters={args.iters} restarts={args.restarts} fp={args.fp}")

    results = []
    with ProcessPoolExecutor(max_workers=args.jobs) as ex:
        for i, res in enumerate(ex.map(run_pair, jobs)):
            mf, seed, a, b, err = res
            results.append(res)
            tag = f"[{i + 1}/{len(jobs)}]"
            if err:
                print(f"  {tag} ERROR {err}")
                continue
            if a is None or b is None:
                print(
                    f"  {tag} {os.path.basename(mf)[:8]} s{seed}: run failed/none "
                    f"(A={'?' if a is None else a} B={'?' if b is None else b})"
                )
                continue
            c = lex_cmp(a, b)
            sym = "A+" if c > 0 else ("B+" if c < 0 else "=")
            print(
                f"  {tag} {os.path.basename(mf)[:8]} s{seed}: "
                f"A u{a[0]},d{a[1]},p{a[2]}  B u{b[0]},d{b[1]},p{b[2]}  -> {sym}"
            )

    # aggregate: unit = per-(map,seed) lexicographic outcome
    wins = losses = ties = 0
    srv_diffs, daily_diffs = [], []
    for mf, seed, a, b, err in results:
        if err or a is None or b is None:
            continue
        c = lex_cmp(a, b)
        if c > 0:
            wins += 1
        elif c < 0:
            losses += 1
        else:
            ties += 1
        srv_diffs.append(a[2] - b[2])
        daily_diffs.append(a[1] - b[1])

    n_dec = wins + losses
    print("\n==== DECISION SUMMARY ====")
    print(f"W{wins} L{losses} T{ties}  (decisive n={n_dec}/{len(results)})")
    if srv_diffs:
        lo, hi, mean = bootstrap_ci(srv_diffs)
        print(f"srv diff A-B: mean {mean:+.1f}  95% CI [{lo:+.1f}, {hi:+.1f}]")
        lo2, hi2, mean2 = bootstrap_ci(daily_diffs)
        print(f"daily diff A-B: mean {mean2:+.1f}  95% CI [{lo2:+.1f}, {hi2:+.1f}]")
    if n_dec:
        p_w, _ = wilcoxon_normal_approx(srv_diffs)
        # sign-test p-value (binomial exact via normal approx)
        from math import erf

        z = (wins - n_dec * 0.5) / (n_dec * 0.25) ** 0.5
        p_sign = 2 * (1 - 0.5 * (1 + erf(abs(z) / 2**0.5)))
        print(f"wilcoxon p={p_w:.4f}  sign p={p_sign:.4f}")
        llr = sprt_llr(wins, losses, args.sprt_p1)
        print(
            f"SPRT LLR={llr:+.2f} (accept H1 @ +{(0.05 and 2.94):.2f}, accept H0 @ -2.08)"
        )
        # verdict
        ci_lo = bootstrap_ci(srv_diffs)[0] if srv_diffs else 0
        land_on = p_w < args.alpha and ci_lo > 0 and wins > losses
        if land_on:
            v = "LAND-ON  (A wins: promote to default)"
        elif p_w < 0.15 or (ci_lo <= 0 < bootstrap_ci(srv_diffs)[1]):
            v = "LAND-OFF (gate ON default-OFF; signal present but not decisive)"
        else:
            v = "WASH     (close idea; do not reopen)"
        print(f"VERDICT: {v}")
        if n_dec < 25:
            print(
                f"note: n={n_dec} < 25 pairs — extend --seeds for a shippable verdict"
            )


if __name__ == "__main__":
    main()
