#!/usr/bin/env python3
"""Export a practice-server board (+replay-derived agent starts) to:
  1. our problem-JSON format (for bench5 via conv_testgame.py)
  2. the okinawa solver's case format
Then optionally run the okinawa driver over the full match.
Usage: run_okinawa_remote.py GAME_ID [--run]
"""

import json, os, subprocess, sys, copy, urllib.request, urllib.parse

UP = "https://hexudon.hairbui76.id.vn"
TOKEN = ""
for line in open(os.path.join(os.path.dirname(__file__), "..", ".env")):
    if line.startswith("HEXUDON_TOKEN="):
        TOKEN = line.strip().split("=", 1)[1]
SOLVER = "/Users/minh/Code/Project/PROCON26/Archive/procon2026_okinawa/competition/solver/build_ok/solver"
TERR = {0: "plain", 1: "road", 2: "mountain", 3: "lake"}


def get(path):
    req = urllib.request.Request(
        UP + path,
        headers={"Authorization": "Bearer " + TOKEN, "User-Agent": "curl/8.4.0"},
    )
    with urllib.request.urlopen(req, timeout=15) as r:
        return json.loads(r.read())


def export_problem(gid):
    b = get(f"/api/game/board?game_id={urllib.parse.quote(gid)}")
    rp = get(f"/api/game/replay?game_id={urllib.parse.quote(gid)}")
    starts = [a["cell"] for a in rp["days"][0]["teams"][0]["frames"][0]["agents"]]
    prob = {
        "problem": {
            "height": b["map"]["height"],
            "width": b["map"]["width"],
            "cells": b["map"]["cells"],
            "spots": b["spots"],
            "agentStarts": starts,
            "fuelLimits": b["fuelLimits"],
            "daySteps": b["daySteps"],
            "daySeconds": [int(x) for x in b["daySeconds"]],
            "busyThreshold": b["busyThreshold"],
            "jammedThreshold": b["jammedThreshold"],
        }
    }
    return prob


def run_match(prob, seconds=10.0):
    p = prob["problem"]
    W, H = p["width"], p["height"]
    flat = [c for row in p["cells"] for c in row]
    A = len(p["agentStarts"])
    K = A - (A + 4) // 5
    if A >= 6:
        K = min(K, 4)
    kinds = ["patrol" if i < K else "supply" for i in range(A)]
    pos = list(p["agentStarts"])
    fuel = [p["fuelLimits"]] * A
    global_collected = set()
    daily_cum = 0
    for d, steps in enumerate(p["daySteps"]):
        case = {
            "case": {
                "id": f"d{d}",
                "seed": 1000 + d,
                "map": {
                    "width": W,
                    "height": H,
                    "cells": [{"terrain": TERR[c], "road": "clear"} for c in flat],
                },
                "day_steps": steps,
                "spots": [
                    {
                        "id": i,
                        "cell": s["pos"],
                        "series": s["brand"],
                        "stock": s["stocks"],
                        "stock_max": s["stocks"],
                    }
                    for i, s in enumerate(p["spots"])
                ],
                "agents": [
                    {
                        "id": a,
                        "type": kinds[a],
                        "cell": pos[a],
                        "fuel": fuel[a],
                        "capacity": p["fuelLimits"],
                        "udon": 0,
                        "visited_today": [],
                        "series_today": [],
                        "collected_series": sorted(global_collected)
                        if kinds[a] == "patrol"
                        else [],
                    }
                    for a in range(A)
                ],
                "initial_balls_today": 0,
            },
            "seconds": seconds,
            "mode": "solve",
        }
        r = subprocess.run(
            [SOLVER], input=json.dumps(case), capture_output=True, text=True
        )
        if r.returncode != 0:
            print(f"day {d} SOLVER ERROR: {r.stderr[-500:]}", file=sys.stderr)
            return 1
        plan = json.loads(r.stdout)["plan"]["actions"]
        rc = copy.deepcopy(case)
        rc["mode"] = "replay"
        rc["plan"] = {"actions": plan}
        r2 = subprocess.run(
            [SOLVER], input=json.dumps(rc), capture_output=True, text=True
        )
        rep = json.loads(r2.stdout)
        cs = rep["committed_state"]
        day_series = set()
        for a, ag in enumerate(cs["agents"]):
            pos[a] = ag["cell"]
            fuel[a] = ag.get("fuel", fuel[a])
            if kinds[a] == "patrol":
                global_collected.update(ag.get("collected_series", []))
                day_series.update(ag.get("series_today", []))
        daily_cum += len(day_series)
        print(f"day {d}: daily={len(day_series)} cum={daily_cum}", file=sys.stderr)
    print(f"RESULT brands={len(global_collected)} daily_cum={daily_cum}")
    return 0


if __name__ == "__main__":
    gid = sys.argv[1]
    prob = export_problem(gid)
    out = f"/tmp/prob_{gid[:8]}.json"
    json.dump(prob, open(out, "w"))
    print(f"exported {out}")
    if "--run" in sys.argv:
        sys.exit(run_match(prob))
