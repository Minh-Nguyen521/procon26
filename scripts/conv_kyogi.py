#!/usr/bin/env python3
"""Convert a gen_maps 'problem' JSON into Procon37_Kyogi solver inputs:
writes match-setting.json + match-state-day0.json (clean board, no traffic).
The kyogi solver is driven file-based: `main select setting.json agents.json`
then per-day `main solve setting.json state.json [score.json]`."""

import json, sys, os

src = sys.argv[1]
outdir = sys.argv[2]
os.makedirs(outdir, exist_ok=True)

d = json.load(open(src))
p = d["problem"] if "problem" in d else d
H, W = p["height"], p["width"]
A = len(p["agentStarts"])
F = p["fuelLimits"]

setting = {
    "startsAt": 0,
    "daySeconds": p["daySeconds"],
    "daySteps": p["daySteps"],
    "map": {
        "width": W,
        "height": H,
        "cells": p["cells"],
    },
    "spots": [
        {"brand": s["brand"], "pos": s["pos"], "stocks": s["stocks"]}
        for s in p["spots"]
    ],
    "agents": p["agentStarts"],
    "players": 1,
    "busyThreshold": p.get("busyThreshold", 3),
    "jammedThreshold": p.get("jammedThreshold", p.get("busyThreshold", 3) + 1),
    "fuelLimits": F,
}
json.dump(setting, open(os.path.join(outdir, "match-setting.json"), "w"))

state = {
    "endsAt": 0,
    "day": 0,
    "agents": [{"kind": 0, "pos": c, "fuel": F} for c in p["agentStarts"]],
    "others": [],
    "traffics": [
        {"pos": i, "status": 0}
        for i, t in enumerate(c for row in p["cells"] for c in row)
        if t == 1
    ],
}
json.dump(state, open(os.path.join(outdir, "match-state.json"), "w"))
print("ok", outdir)
