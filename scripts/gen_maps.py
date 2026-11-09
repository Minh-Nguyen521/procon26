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


def gen_problem(rng, size=None, fuel_mode=None):
    H = W = size or rng.choice([16, 16, 24, 24, 32])
    n_cells = H * W
    cells = [
        [rng.choices([0, 1, 2, 3], weights=[45, 25, 20, 10])[0] for _ in range(W)]
        for _ in range(H)
    ]

    # spot geometry scales with board; brands slightly fewer than spots/2
    n_spots = max(8, (H * W) // 20 + rng.randint(-3, 3))
    n_brands = max(4, n_spots // 2)
    free = [(r, c) for r in range(H) for c in range(W) if cells[r][c] != 3]
    rng.shuffle(free)
    spot_pos = free[:n_spots]
    spots = []
    for i, (r, c) in enumerate(spot_pos):
        spots.append(
            {
                "brand": i % n_brands,
                "pos": r * W + c,
                "stocks": rng.randint(1, 4),
            }
        )
    taken = {r * W + c for r, c in spot_pos}

    # agents on walkable non-spot cells
    A = min(7, max(3, n_spots // 4 + rng.randint(-1, 1)))
    starts = []
    for r, c in free:
        p = r * W + c
        if p not in taken and p not in starts and len(starts) < A:
            # spread: accept with prob to avoid clumping in shuffled head
            starts.append(p)
    if len(starts) < A:
        for r in range(H):
            for c in range(W):
                p = r * W + c
                if cells[r][c] != 3 and p not in taken and p not in starts:
                    starts.append(p)
                    if len(starts) >= A:
                        break
            if len(starts) >= A:
                break

    days = rng.randint(5, 10)
    # step counts grow with board size; keep some variance per day
    base = max(32, (H + W) + rng.randint(-8, 16))
    daySteps = [max(24, base + rng.randint(-12, 20)) for _ in range(days)]
    total_steps = sum(daySteps)

    # fuel modes: tight forces refuel planning; rich lets all-patrol shine
    demand_est = total_steps * 3 // 2  # ~1.5/step
    if fuel_mode is None:
        fuel_mode = rng.choice(["tight", "normal", "rich"])
    if fuel_mode == "tight":
        fuelLimits = max(20, demand_est // (2 * A))
    elif fuel_mode == "rich":
        fuelLimits = demand_est  # K=A barely fits; refuel mostly optional
    else:
        fuelLimits = max(30, demand_est // A)

    return {
        "spots": spots,
        "agentStarts": starts,
        "fuelLimits": fuelLimits,
        "daySteps": daySteps,
        "daySeconds": [30] * days,
        "busyThreshold": rng.randint(1, 4),
        "jammedThreshold": rng.randint(busyX := 2, busyX + 6),
        "width": W,
        "height": H,
        "cells": cells,
        "_fuelMode": fuel_mode,
    }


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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--n", type=int, default=30)
    ap.add_argument("--seed", type=int, default=42)
    ap.add_argument("--out", default="/tmp/genmaps")
    args = ap.parse_args()
    rng = random.Random(args.seed)
    os.makedirs(args.out, exist_ok=True)
    made = 0
    i = 0
    while made < args.n:
        prob = gen_problem(rng)
        i += 1
        if not connectivity_ok(prob):
            continue
        mode = prob.pop("_fuelMode")
        doc = {"problem": prob, "teams": {"82": {"id": 82, "name": "gen"}}}
        fn = os.path.join(
            args.out,
            f"gen_{made:03d}_{prob['height']}x{prob['width']}_A{len(prob['agentStarts'])}_F{prob['fuelLimits']}_{mode}.json",
        )
        json.dump(doc, open(fn, "w"))
        # official-shape twin for archive opponents (--play-game-json)
        json.dump(to_official(prob), open(fn.replace(".json", "_official.json"), "w"))
        made += 1
    print(f"generated {made} maps in {args.out} (seed={args.seed})")


if __name__ == "__main__":
    main()
