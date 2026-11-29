#!/usr/bin/env python3
"""gen25_stratified.py — 25 configs stratified along 3 axes for the
PROACTIVE_MEET verdict tournament (25 configs x 2 arms = 50 games):
  AXIS 1 fuel band (fuel/daySteps[0]): loose >=2.5 | med 1.5-2.5 | tight 1.0-1.4
  AXIS 2 agent count:                lo 3-4 | mid 5-6 | hi 7-8
  AXIS 3 map size (max dim):        small 8-12 | med 16-24 | large 28-32
3x3x3 = 27 strata; 25 slots fill strata round-robin (2 largest maps in
small/med fuel bands skipped — PM rarely matters when fuel is loose AND map
tiny). Same official constraint envelope as gen50.py. Deterministic.
"""

import json, os, random, sys

OUT = sys.argv[1] if len(sys.argv) > 1 else "/tmp/local50pm"
os.makedirs(OUT, exist_ok=True)
rng = random.Random(20261215)

TEAMS = [
    {"name": "ours", "token": "token-ours"},
    {"name": "proton37", "token": "token-p37"},
    {"name": "c_staged", "token": "token-cstaged"},
]

FUEL_BANDS = [("loose", 2.5, 3.0), ("med", 1.5, 2.5), ("tight", 1.0, 1.4)]
AGENT_BANDS = [("lo", 3, 4), ("mid", 5, 6), ("hi", 7, 8)]
SIZE_BANDS = [("small", 8, 12), ("med", 16, 24), ("large", 28, 32)]


def dim_in(band):
    return rng.randint(band[1], band[2])


def gen_config(fuel_band, agent_band, size_band):
    W = dim_in(size_band)
    H = dim_in(size_band)
    N = H * W
    road_pct = rng.uniform(0.05, 0.30)
    mtn_pct = rng.uniform(0.05, 0.25)
    pond_pct = rng.uniform(0.03, 0.15)
    cells = []
    for y in range(H):
        row = []
        for x in range(W):
            r = rng.random()
            if r < road_pct:
                row.append(1)
            elif r < road_pct + mtn_pct:
                row.append(2)
            elif r < road_pct + mtn_pct + pond_pct:
                row.append(3)
            else:
                row.append(0)
        cells.append(row)
    cells[0][0] = 0
    cells[0][1] = 1
    cells[1][0] = 2
    cells[1][1] = 3
    for y in range(0, H, 3):
        for x in range(W):
            if cells[y][x] == 2:
                cells[y][x] = 0
    for x in range(0, W, 3):
        for y in range(H):
            if cells[y][x] == 2:
                cells[y][x] = 0
    n_days = rng.choice([5, 7, 10, 10, 10])
    lo_s, hi_s = W + H, 4 * (W + H)
    day_steps = [rng.randint(lo_s, hi_s) for _ in range(n_days)]
    day_secs = [rng.choice([10, 15, 20, 30, 45]) for _ in range(n_days)]
    f_lo = max(day_steps[0], int(day_steps[0] * fuel_band[1]))
    f_hi = min(768, int(day_steps[0] * fuel_band[2]))
    fuel = rng.randint(min(f_lo, f_hi), max(f_lo, f_hi))
    busy = rng.randint(2, 5)
    jammed = rng.randint(6, 10)
    n_agents = rng.randint(agent_band[1], agent_band[2])
    hi = min(32, max(H, W))
    n_chains = rng.randint(6, min(24, hi))
    lo = max(n_agents, min(n_chains, hi))
    if lo > hi:
        lo = hi
    n_spots = rng.randint(lo, hi)
    spots = []
    used = set()
    for i in range(n_spots):
        for _try in range(500):
            p = rng.randrange(N)
            if p not in used and cells[p // W][p % W] == 0:
                used.add(p)
                spots.append(
                    {
                        "brand": rng.randrange(n_chains),
                        "pos": p,
                        "stocks": rng.randint(1, n_agents),
                    }
                )
                break
    starts = []
    for _a in range(n_agents):
        for _try in range(500):
            p = rng.randrange(N)
            if p not in used and cells[p // W][p % W] == 0:
                used.add(p)
                starts.append(p)
                break
    return {
        "problem": {
            "width": W,
            "height": H,
            "cells": cells,
            "spots": spots,
            "agentStarts": starts,
            "fuelLimits": fuel,
            "daySteps": day_steps,
            "daySeconds": day_secs,
            "busyThreshold": busy,
            "jammedThreshold": jammed,
        },
        "teams": TEAMS,
    }


# round-robin over strata in an order that prioritizes fuel-tight first
order = []
for fb in [FUEL_BANDS[2], FUEL_BANDS[1], FUEL_BANDS[0]]:
    for ab in AGENT_BANDS:
        for sb in SIZE_BANDS:
            order.append((fb, ab, sb))
order = order[:25]

for i, (fb, ab, sb) in enumerate(order):
    cfg = gen_config(fb, ab, sb)
    cfg["_stratum"] = {
        "fuel": fb[0],
        "agents": ab[0],
        "size": sb[0],
    }
    with open(f"{OUT}/cfg_{i:02d}.json", "w") as f:
        json.dump(cfg, f)
print(f"wrote {len(order)} stratified configs to {OUT}")
for i, (fb, ab, sb) in enumerate(order):
    print(f"  cfg_{i:02d}: fuel={fb[0]} agents={ab[0]} size={sb[0]}")
