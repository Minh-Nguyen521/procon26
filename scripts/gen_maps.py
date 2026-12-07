#!/usr/bin/env python3
"""Random map generator for PROCON26 hexudon benchmarking.

Synthesizes rule-valid problems in the same JSON shape as
test_games/*/​*.json ('problem' + 'teams'), varying the dimensions that
matter for solver stress:

  - size (16/24/32), terrain mix (plain/road/pond/wall ratios)
  - spot count / brand count / stock levels
  - fuelLimits vs total step demand (fuel-tight .. fuel-rich)
  - agents (3-7), days (5-10), busy/jammed thresholds

Validity guarantees:
  - walls only where 6-connectivity of walkable cells still holds
    (greedy: never seal off; spots + agent starts always reachable)
  - every brand has >=1 spot; stocks >= 1
  - all agent starts on walkable non-spot cells

Usage:
  python3 gen_maps.py --n 30 --seed 42 --out /tmp/genmaps
  # then benchmark each with conv_testgame.py + bench5 (see gen_bench.sh)
"""

import argparse, json, os, random

DIRS_EVEN_R = [(1, 0), (-1, 0), (0, 1), (0, -1), (-1, 1), (1, -1)]
DIRS_ODD_R = [(1, 0), (-1, 0), (0, 1), (0, -1), (1, 1), (-1, -1)]


def neighbors(r, c, H, W):
    dirs = DIRS_EVEN_R if r % 2 == 0 else DIRS_ODD_R
    for dr, dc in dirs:
        rr, cc = r + dr, c + dc
        if 0 <= rr < H and 0 <= cc < W:
            yield rr, cc


def gen_problem(rng, size=None, fuel_mode=None, edge_case=None, plain_only=False):
    # EDGE CASES (explicit stress axes; when None -> the classic random mix)
    # - tiny: 10x10, A2-3 — small boards, cramped clusters
    # - huge: 40x40, A7 — long hauls, sparse coverage
    # - wallmaze: 45% walls — corridor routing, connectivity fragile
    # - watery: 35% ponds — APSP detours forced
    # - mountainous: 40% mountains — slow steps, 3-cost cells
    # - clustered: spots drawn in k tight clusters — high pass-through odds
    # - stocklow: all stocks=1 — strict 1-serve/spot/day
    # - one_brand_each: 1 spot per chain, many chains — coverage-dominated
    # - fewdays: 3 days, long steps — endgame positioning matters
    # - longdays: 12 days short steps — repeat-harvest economics
    ec = edge_case or (rng.choice(ECASES) if rng.random() < 0.55 else None)
    # SPEC: boards are 8x8 .. 32x32. Clamp every axis here — an earlier
    # 40x40 'huge' variant segfaulted the solver (buffers sized 1024 cells).
    H = W = size or {
        None: rng.choice([16, 16, 24, 24, 32]),
        "tiny": 10,
        "huge": 32,
        "wallmaze": rng.choice([24, 32]),
        "watery": rng.choice([16, 24]),
        "mountainous": rng.choice([16, 24]),
        "clustered": rng.choice([24, 32]),
        "stocklow": rng.choice([16, 24]),
        "one_brand_each": rng.choice([16, 24, 32]),
        "fewdays": rng.choice([24, 32]),
        "longdays": rng.choice([16, 24]),
    }.get(ec)
    # SPEC: W and H are independently 8..32 — rectangular boards are legal
    # (PROBLEM_OVERVIEW §2) and stress row/col math square maps never hit.
    # 40% of maps skew one axis by 20-50%, clamped back into range below.
    if rng.random() < 0.4:
        lo = max(8, H // 2)
        hi = max(lo, (H * 4) // 5)
        shrink = rng.randint(lo, hi)
        if rng.random() < 0.5:
            H = shrink
        else:
            W = shrink
    H = max(8, min(32, H))
    W = max(8, min(32, W))
    n_cells = H * W

    tw = {
        None: [45, 25, 20, 10],
        "wallmaze": [45, 15, 15, 25],
        "watery": [40, 20, 35, 5],
        "mountainous": [30, 40, 25, 5],
    }.get(ec, [45, 25, 20, 10])
    cells = [
        [rng.choices([0, 1, 2, 3], weights=tw)[0] for _ in range(W)] for _ in range(H)
    ]

    if ec in ("tiny", "huge"):
        A = 3 if ec == "tiny" else 7
        n_spots = 6 if ec == "tiny" else max(10, n_cells // 26)
    elif ec == "one_brand_each":
        A = rng.randint(4, 6)
        n_spots = A * rng.randint(2, 4)  # chains == spots count
    else:
        A = min(7, max(3, n_spots_base := 0 or rng.randint(3, 7)))
        n_spots = max(8, (H * W) // 20 + rng.randint(-3, 3))

    if ec == "clustered":
        # draw k clusters; each cluster = 3-5 spots near a center
        n_spots = max(9, A * rng.randint(2, 3))
    # OFFICIAL CONSTRAINT (kyogi json_input.hpp + procon37 validator):
    # spot count in [A, max(W,H)]; stocks per spot <= A; daySteps in
    # [W+H, (W+H)*4]; fuelLimits in [daySteps[0], daySteps[0]*3].
    # The old free-form generator produced boards the real server never
    # sends — keep edge cases but clamp to the legal envelope.
    n_spots = min(n_spots, max(H, W))
    n_brands = max(4, n_spots // 2)
    if ec == "one_brand_each":
        n_brands = n_spots  # 1 chain per spot

    free = [
        (r, c)
        for r in range(H)
        for c in range(W)
        if (cells[r][c] != 3) and (not plain_only or cells[r][c] == 0)
    ]
    rng.shuffle(free)

    spot_pos = []
    if ec == "clustered":
        centers = free[: n_spots // 3]
        ci = 0
        pool = list(free)
        rng.shuffle(pool)
        while len(spot_pos) < n_spots:
            cr, cc = pool[ci % len(pool)]
            ci += 1
            near = [
                (cr + dr, cc + dc)
                for dr in (-1, 0, 1)
                for dc in (-2, -1, 0, 1, 2)
                if 0 <= cr + dr < H
                and 0 <= cc + dc < W
                and cells[cr + dr][cc + dc] != 3
                and (cr + dr) * W + (cc + dc) not in {r * W + c for r, c in spot_pos}
            ]
            rng.shuffle(near)
            for r, c in near[:3]:
                if len(spot_pos) < n_spots:
                    spot_pos.append((r, c))
    else:
        spot_pos = free[:n_spots]

    spots = []
    for i, (r, c) in enumerate(spot_pos):
        stocks = (
            1
            if ec == "stocklow"
            else rng.randint(1, min(4, A))  # spec: stocks <= agentCount
        )
        spots.append(
            {
                "brand": i % n_brands if ec != "one_brand_each" else i,
                "pos": r * W + c,
                "stocks": stocks,
            }
        )
    taken = {r * W + c for r, c in spot_pos}

    # agents on walkable non-spot cells (prefer separated starts)
    starts = []
    if ec in ("tiny", "huge", "one_brand_each"):
        A = A  # fixed above
    step = max(1, len(free) // max(1, A * 3))
    i0 = 0
    while len(starts) < A and i0 < len(free):
        r, c = free[i0]
        i0 += step
        p = r * W + c
        if p not in taken and p not in starts:
            starts.append(p)
    for r in range(H):
        for c in range(W):
            p = r * W + c
            if (
                cells[r][c] != 3
                and p not in taken
                and p not in starts
                and len(starts) < A
            ):
                starts.append(p)

    if ec == "fewdays":
        days = 3
        base = max(60, (H + W) + rng.randint(10, 40))
        daySteps = [max(48, base + rng.randint(-10, 30)) for _ in range(days)]
    elif ec == "longdays":
        days = 12
        base = max(24, (H + W) // 2)
        daySteps = [max(20, base + rng.randint(-6, 10)) for _ in range(days)]
    else:
        days = rng.randint(5, 10)
        base = max(32, (H + W) + rng.randint(-8, 16))
        daySteps = [max(24, base + rng.randint(-12, 20)) for _ in range(days)]
    # spec envelope: daySteps in [W+H, (W+H)*4]
    spec_lo, spec_hi = H + W, (H + W) * 4
    daySteps = [min(max(s, spec_lo), spec_hi) for s in daySteps]
    total_steps = sum(daySteps)

    demand_est = total_steps * 3 // 2  # ~1.5/step
    if fuel_mode is None:
        fuel_mode = rng.choice(["tight", "normal", "rich"])
        if ec in ("tiny",):
            fuel_mode = rng.choice(["normal", "rich"])
        if ec == "huge":
            fuel_mode = rng.choice(["tight", "normal"])
    if fuel_mode == "tight":
        fuelLimits = max(20, demand_est // (2 * A))
    elif fuel_mode == "rich":
        fuelLimits = demand_est  # K=A barely fits; refuel mostly optional
    else:
        fuelLimits = max(30, demand_est // A)
    # spec envelope: fuelLimits in [daySteps[0], daySteps[0]*3]
    fuelLimits = min(max(fuelLimits, daySteps[0]), daySteps[0] * 3)

    return {
        "spots": spots,
        "agentStarts": starts,
        "fuelLimits": fuelLimits,
        "daySteps": daySteps,
        # per-day wall window 30-45s (server live games observed in this band)
        "daySeconds": [rng.randint(30, 45) for _ in range(days)],
        "busyThreshold": rng.randint(1, 4),
        "jammedThreshold": rng.randint(busyX := 2, busyX + 6),
        "width": W,
        "height": H,
        "cells": cells,
        "_fuelMode": fuel_mode,
        "_edge": ec or "",
    }



# ============================================================
# OFFICIAL MODE PRESETS (2026-12-07, V1-V3 config table):
#   easy(V1) medium(V1) hard(V1) very_hard(V1) medium(V3) hard(V3)
# Fixed axes from the official format spec; random terrain/spot layout.
MODE_PRESETS = {
    "easy":      dict(w=32, h=32, days=6,  spd=30, spots=32, agents=7,
                      brands=None, cap=None, fuel="rich"),
    "medium":    dict(w=20, h=20, days=7,  spd=45, spots=20, agents=4,
                      brands=16, cap=4,    fuel="normal"),
    "hard":      dict(w=26, h=26, days=8,  spd=45, spots=26, agents=5,
                      brands=24, cap=5,    fuel="normal"),
    "very_hard": dict(w=32, h=32, days=10, spd=45, spots=32, agents=5,
                      brands=32, cap=5,    fuel="tight"),
    "medium_v3": dict(w=24, h=24, days=7, spd=60, spots=24, agents=5,
                      brands=18, cap=5,    fuel="normal"),
    "hard_v3":   dict(w=32, h=32, days=8, spd=60, spots=32, agents=7,
                      brands=26, cap=7,    fuel="normal"),
}

ECASES = [
    "tiny",
    "huge",
    "wallmaze",
    "watery",
    "mountainous",
    "clustered",
    "stocklow",
    "one_brand_each",
    "fewdays",
    "longdays",
]


def to_official(prob):
    """Same problem in the OFFICIAL MatchSetting shape (2-D cells, `agents`,
    `players`) so archive opponents can self-play it via --play-game-json."""
    return {
        "map": {
            "width": prob["width"],
            "height": prob["height"],
            "cells": prob["cells"],
        },
        "spots": prob["spots"],
        "agents": prob["agentStarts"],
        "players": 10,
        "fuelLimits": prob["fuelLimits"],
        "daySteps": prob["daySteps"],
        "daySeconds": prob["daySeconds"],
        "busyThreshold": prob["busyThreshold"],
        "jammedThreshold": prob["jammedThreshold"],
    }


def connectivity_ok(prob):
    H, W, cells = prob["height"], prob["width"], prob["cells"]
    walk = {(r, c) for r in range(H) for c in range(W) if cells[r][c] != 3}
    if not walk:
        return False
    start = next(iter(walk))
    seen = {start}
    stack = [start]
    while stack:
        r, c = stack.pop()
        for rr, cc in neighbors(r, c, H, W):
            if (rr, cc) in walk and (rr, cc) not in seen:
                seen.add((rr, cc))
                stack.append((rr, cc))
    if len(seen) != len(walk):
        return False
    need = {s["pos"] // W for s in prob["spots"]}  # not used; keep simple
    # spots + starts all walkable (guaranteed at construction) and connected
    for s in prob["spots"]:
        p = s["pos"]
        if (p // W, p % W) not in walk:
            return False
    for p in prob["agentStarts"]:
        if (p // W, p % W) not in walk:
            return False
    return True



def gen_problem_mode(rng, mode_cfg, plain_only=False):
    """Generate a problem matching one OFFICIAL mode preset (V1/V3 table).
    Random terrain mix + spot layout; fixed dims/days/steps/agents/brands."""
    W, H = mode_cfg["w"], mode_cfg["h"]
    days, spd = mode_cfg["days"], mode_cfg["spd"]
    A, n_spots = mode_cfg["agents"], mode_cfg["spots"]
    n_brands = mode_cfg["brands"] or max(4, n_spots // 2)
    cap = mode_cfg["cap"]

    tw = [45, 25, 20, 10]
    cells = [[rng.choices([0,1,2,3], weights=tw)[0] for _ in range(W)]
             for _ in range(H)]
    free = [(r,c) for r in range(H) for c in range(W) if cells[r][c] != 3]
    rng.shuffle(free)

    spot_pos = free[:n_spots]
    spots = [{
        "brand": i % n_brands,
        "pos": r*W + c,
        "stocks": cap if cap else rng.randint(1, A),
    } for i,(r,c) in enumerate(spot_pos)]
    taken = {r*W+c for r,c in spot_pos}

    starts = []
    step = max(1, len(free)//(A*3))
    i0 = 0
    while len(starts) < A and i0 < len(free):
        r,c = free[i0]; i0 += step
        p = r*W+c
        if p not in taken and p not in starts:
            starts.append(p)
    for r in range(H):
        for c in range(W):
            p = r*W+c
            if cells[r][c]!=3 and p not in taken and p not in starts and len(starts)<A:
                starts.append(p)

    # steps_per_day: [(w+h), 4*(w+h)] — draw high for meaningful days
    lo, hi = W+H, (W+H)*4
    daySteps = [rng.randint(lo*2, hi*3//4) for _ in range(days)]
    total = sum(daySteps)
    demand = total*3//2
    fm = mode_cfg["fuel"]
    if fm == "tight":   fuel = max(demand//(2*A), 20)
    elif fm == "rich":  fuel = demand
    else:               fuel = max(demand//A, 30)
    fuel = min(max(fuel, daySteps[0]), daySteps[0]*3)

    return {
        "spots": spots, "agentStarts": starts,
        "fuelLimits": fuel, "daySteps": daySteps,
        "daySeconds": [spd]*days,
        "busyThreshold": rng.randint(1,4),
        "jammedThreshold": rng.randint(3,8),
        "width": W, "height": H, "cells": cells,
        "_fuelMode": fm, "_edge": "",
    }

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--n", type=int, default=30)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--out", default="/tmp/genmaps")
    ap.add_argument("--mode", default=None,
                    help="official mode preset: easy|medium|hard|very_hard|medium_v3|hard_v3 (V1/V3 table)")
    ap.add_argument(
        "--plain-spots",
        action="store_true",
        help="spots and agent starts only on PLAIN cells (kyogi/okinawa-compatible)",
    )
    args = ap.parse_args()
    rng = random.Random(args.seed)
    os.makedirs(args.out, exist_ok=True)
    made = 0
    i = 0
    while made < args.n:
        if args.mode:
            if args.mode not in MODE_PRESETS:
                raise SystemExit(f"unknown mode {args.mode}; pick from {list(MODE_PRESETS)}")
            prob = gen_problem_mode(rng, MODE_PRESETS[args.mode],
                                    plain_only=args.plain_spots)
        else:
            prob = gen_problem(rng, plain_only=args.plain_spots)

        i += 1
        if not connectivity_ok(prob):
            continue
        mode = prob.pop("_fuelMode")
        ec = prob.pop("_edge", "")
        ecTag = f"_ec-{ec}" if ec else ""
        doc = {"problem": prob, "teams": {"82": {"id": 82, "name": "gen"}}}
        fn = os.path.join(
            args.out,
            f"gen_{made:03d}_{prob['height']}x{prob['width']}_A{len(prob['agentStarts'])}_F{prob['fuelLimits']}_{mode}{ecTag}.json",
        )
        json.dump(doc, open(fn, "w"))
        # official-shape twin for archive opponents (--play-game-json)
        json.dump(to_official(prob), open(fn.replace(".json", "_official.json"), "w"))
        made += 1
    print(f"generated {made} maps in {args.out} (seed={args.seed})")


if __name__ == "__main__":
    main()
