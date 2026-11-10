#!/usr/bin/env python3
"""Convert a gen_maps 'problem' JSON to replay_foreign stdin format:
MAP H W / terrain ints / #spots / spot lines / #agents / starts / Fmax /
DAYS n / daySteps list. The caller appends the plan JSON blob."""

import json, sys

d = json.load(open(sys.argv[1]))
p = d["problem"] if "problem" in d else d
H, W = p["height"], p["width"]
flat = [c for row in p["cells"] for c in row]
out = f"MAP {H} {W}\n" + " ".join(map(str, flat)) + "\n"
out += f"{len(p['spots'])}\n"
for s in p["spots"]:
    out += f"{s['pos']} {s['brand']} {s['stocks']}\n"
out += f"{len(p['agentStarts'])}\n{' '.join(map(str, p['agentStarts']))}\n"
out += f"{p['fuelLimits']}\n"
ds = p["daySteps"]
out += f"DAYS {len(ds)}\n{' '.join(map(str, ds))}\n"
sys.stdout.write(out)
