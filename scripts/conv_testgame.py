#!/usr/bin/env python3
"""Convert 本選 test_games problem JSON to the solver's stdin format.
Emits: H W / terrain row / #spots / (cell chain stocks)... / #agents / starts /
Fmax / DAY n + NONE per day. (Fmax token added after the F203 benchmark bug.)"""

import json, sys

TMAP = {0: "PLAIN", 1: "ROAD", 2: "MOUNTAIN", 3: "POND"}
d = json.load(open(sys.argv[1]))
p = d["problem"]
H, W = p["height"], p["width"]
flat = [c for row in p["cells"] for c in row]
out = f"{H} {W}\n" + " ".join(TMAP[c] for c in flat) + "\n"
out += f"{len(p['spots'])}\n"
for s in p["spots"]:
    out += f"{s['pos']} {s['brand']} {s['stocks']}\n"
out += f"{len(p['agentStarts'])}\n{' '.join(map(str, p['agentStarts']))}\n"
out += f"{p['fuelLimits']}\n"
for ds in p["daySteps"]:
    out += f"DAY {ds}\nNONE\n"
sys.stdout.write(out)
