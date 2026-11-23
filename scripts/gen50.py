#!/usr/bin/env python3
"""gen50.py — Generate 50 diverse PROCON26 match configs for the local
official server (simplified 簡易サーバー format), honoring the FULL official
constraint envelope enforced by the c_staged replay validator (PDF rules):
  - H, W >= 8; days >= 4; agents 3..8
  - daySteps[i] in [W+H, 4*(W+H)]
  - fuelLimits in [daySteps[0], 3*daySteps[0]] and <= 768
  - every terrain type present (plain/road/mountain/pond)
  - spot count in [agents, max(H,W)]; every spot on its own PLAIN cell
  - agents start on distinct PLAIN cells
Sweeps: map size, terrain mix, spots/chains/stocks, agents, fuel,
day counts/steps, busy/jammed thresholds. Deterministic (seeded).
Output: <out>/cfg_<NN>.json with teams token-ours/p37/cstaged.
"""

import json, os, random, sys

OUT = sys.argv[1] if len(sys.argv) > 1 else "/tmp/local50"
os.makedirs(OUT, exist_ok=True)
rng = random.Random(20261122)

TEAMS = [
    {"name": "ours", "token": "token-ours"},
    {"name": "proton37", "token": "token-p37"},
    {"name": "c_staged", "token": "token-cstaged"},
]


def gen_config(idx):
    # --- dimensions ---
    W = rng.choice([8, 10, 12, 16, 20, 24, 28, 30, 32])
    H = rng.choice([8, 10, 12, 16, 20, 24, 28, 30, 32])
    N = H * W
    # --- terrain: every type must exist ---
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
    # enforce presence of all four terrains
    cells[0][0] = 0
    cells[0][1] = 1
    cells[1][0] = 2
    cells[1][1] = 3
    # connectivity corridor: clear mountains on a coarse grid
    for y in range(0, H, 3):
        for x in range(W):
            if cells[y][x] == 2:
                cells[y][x] = 0
    for x in range(0, W, 3):
        for y in range(H):
            if cells[y][x] == 2:
                cells[y][x] = 0
    # --- schedule (daySteps constrained by map size) ---
    n_days = rng.choice([5, 7, 10, 10, 10])
    lo_s, hi_s = W + H, 4 * (W + H)
    day_steps = [rng.randint(lo_s, hi_s) for _ in range(n_days)]
    day_secs = [rng.choice([10, 15, 20, 30, 45]) for _ in range(n_days)]
    # --- physics: fuel in [day_steps[0], 3*day_steps[0]], cap 768 ---
    fuel = rng.randint(day_steps[0], min(768, 3 * day_steps[0]))
    busy = rng.randint(2, 5)
    jammed = rng.randint(6, 10)
    # --- agents ---
    n_agents = rng.randint(3, 8)
    # --- spots: [n_agents, max(H,W)], own PLAIN cell ---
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
                        # c_staged validator: stocks in [1, n_agents]
                        "stocks": rng.randint(1, n_agents),
                    }
                )
                break
    # --- agent starts (distinct PLAIN cells) ---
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


for i in range(50):
    cfg = gen_config(i)
    with open(f"{OUT}/cfg_{i:02d}.json", "w") as f:
        json.dump(cfg, f)
print(f"wrote 50 configs to {OUT}")
