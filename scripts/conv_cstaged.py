#!/usr/bin/env python3
"""Convert a gen_maps 'problem' JSON to c_staged_competition inputs:
writes map.json (official setting shape under 'map_config') and day0.json
(clean board state). Usage: conv_cstaged.py problem.json outdir [day]"""
import json, sys, os

src, outdir = sys.argv[1], sys.argv[2]
day_no = int(sys.argv[3]) if len(sys.argv) > 3 else 0
os.makedirs(outdir, exist_ok=True)
d = json.load(open(src))
p = d["problem"] if "problem" in d else d
H, W = p["height"], p["width"]

# they validate contest constraints (daySteps>=W+H etc) like kyogi — pass through;
# clamp like conv_kyogi does when possible
base = H + W
daySteps = [min(max(s, base), base * 4) for s in p["daySteps"]]
F = min(max(p["fuelLimits"], daySteps[0]), daySteps[0] * 3)

map_cfg = {
    "startsAt": 0,
    "daySeconds": [int(x) for x in p.get("daySeconds", [30]*len(daySteps))],
    "daySteps": daySteps,
    "map": {"height": H, "width": W, "cells": p["cells"]},
    "spots": [{"brand": s["brand"], "pos": s["pos"], "stocks": min(s["stocks"], len(p["agentStarts"]))}
              for s in p["spots"]],
    "agents": p["agentStarts"],
    "fuelLimits": F,
    "players": 1,
    "busyThreshold": p.get("busyThreshold", 3),
    "jammedThreshold": p.get("jammedThreshold", p.get("busyThreshold", 3) + 1),
}
json.dump({"map_config": map_cfg}, open(os.path.join(outdir, "map.json"), "w"))

day = {
    "endsAt": 0,
    "day": day_no,
    "agents": [{"kind": 0, "pos": c, "fuel": F} for c in p["agentStarts"]],
    "others": [],
    "traffics": [{"pos": i, "status": 0}
               for i, t in enumerate(c for row in p["cells"] for c in row) if t == 1],
}
json.dump(day, open(os.path.join(outdir, "day.json"), "w"))
print("ok", outdir)
