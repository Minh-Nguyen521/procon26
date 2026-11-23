#!/usr/bin/env python3
"""Convert 本選 test_games problem JSON to the solver's stdin format.
Emits: H W / terrain row / #spots / (cell chain stocks)... / #agents / starts /
Fmax / DAY n + NONE per day. (Fmax token added after the F203 benchmark bug.)

--roads: if a replay twin "<id>.json" (same dir, same stem minus .board)
exists with observed road_condition data, emit those instead of NONE
(paired A/B of traffic-aware features needs non-CLEAR roads to bite)."""

import json, sys, os

TMAP = {0: "PLAIN", 1: "ROAD", 2: "MOUNTAIN", 3: "POND"}

roads = "--roads" in sys.argv[1:]
paths = [a for a in sys.argv[1:] if not a.startswith("--")]
d = json.load(open(paths[0]))
p = d["problem"]
H, W = p["height"], p["width"]
flat = [c for row in p["cells"] for c in row]
out = f"{H} {W}\n" + " ".join(TMAP[c] for c in flat) + "\n"
out += f"{len(p['spots'])}\n"
for s in p["spots"]:
    out += f"{s['pos']} {s['brand']} {s['stocks']}\n"
out += f"{len(p['agentStarts'])}\n{' '.join(map(str, p['agentStarts']))}\n"
out += f"{p['fuelLimits']}\n"

replay_days = None
if roads:
    twin = paths[0].replace(".board.json", ".json")
    if os.path.exists(twin):
        rd = json.load(open(twin))
        if "days" in rd:
            replay_days = rd["days"]

for i, ds in enumerate(p["daySteps"]):
    out += f"DAY {ds}\n"
    if replay_days and i < len(replay_days):
        rc = replay_days[i].get("road_condition", {})
        nz = {int(k): int(v) for k, v in rc.items() if int(v) != 0}
        if nz:
            # tokens: "<cell> <state>" pairs until END (matches bench5/main
            # parsers: atoi(token) then a separate state token)
            toks = []
            for k, v in sorted(nz.items()):
                toks.append(f"{k} {v}")
            out += "ROADSTATES " + " ".join(toks) + " END\n"
            continue
    out += "NONE\n"
sys.stdout.write(out)
