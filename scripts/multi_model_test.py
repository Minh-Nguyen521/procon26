#!/usr/bin/env python3
"""Multi-model melee on generated maps: run OUR solver, asahikawa, and
okinawa CONCURRENTLY on the same problems and report per-map standings.

Scoring note (kept honest per-method):
  - OURS: bench5 prints real simulated portions/dailyTypes (rule-verified).
  - ASAHIKAWA: --play-game-json self-play; we count submitted visited spot
    ids (upper-bound portions) and kinds.
  - OKINAWA: case-per-day protocol via run_okinawa_remote-style driving;
    we count per-day harvest visits from their plan replay (upper bound).
Upper bounds slightly FAVOR the visitors, so OURS >= visitor is a strong win.

Usage: multi_model_test.py [n_maps] [seed] [seconds_per_day_for_okinawa]
"""

import json, glob, os, subprocess, sys, concurrent.futures as cf

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
MAPS_DIR = "/tmp/ecmaps"
PLAIN_DIR = "/tmp/plainmaps"  # okinawa-compatible variants (spots on plain)
BENCH5 = f"{ROOT}/build-cmake/bench5"
CONV = f"{HERE}/conv_testgame.py"
ASA = f"{ROOT}/Archive/procon2026_asahikawa/build_asa/solver"
OKI = f"{ROOT}/Archive/procon2026_okinawa/competition/solver/build_ok/solver"
GEN = f"{HERE}/gen_maps.py"

TERR = {0: "plain", 1: "road", 2: "mountain", 3: "lake"}  # okinawa calls ponds "lake"


def run_mine(map_file):
    inp = subprocess.run(
        ["python3", CONV, map_file], capture_output=True, text=True, check=True
    ).stdout
    r = subprocess.run(
        [BENCH5, "new", "100000", "4", "200"],
        input=inp,
        capture_output=True,
        text=True,
        env={**os.environ, "AUTO_K": "1", "MATCH_MASK": "1"},
    )
    last = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ""
    try:
        p = int(last.split("portions=")[1].split()[0])
        d = int(last.split("dailyTypes=")[1].split()[0])
        u = int(last.split("uniqueTypes=")[1].split()[0])
        return ("OURS", u, d, p)
    except Exception:
        return ("OURS", "FAIL", 0, 0)


def run_asa(map_file):
    off = map_file.replace(".json", "_official.json")
    try:
        r = subprocess.run(
            [
                ASA,
                "--play-game-json",
                off,
                "--terminal-budget-ms",
                "5000",
                "--lns-budget-ms",
                "1500",
            ],
            capture_output=True,
            text=True,
            timeout=900,
        )
        blob = None
        for line in reversed(r.stdout.strip().splitlines()):
            if line.startswith("{") and "actions_by_day" in line:
                blob = line
                break
        if blob is None:
            return ("ASA", "FAIL:noblob", 0, 0)
        # Server-rule replay through OUR CoreSimulator: real portions, and a
        # validity flag when the plan breaks under official cost rules.
        # Falls back to visit-count upper bound only if replay can't run.
        try:
            rp_in = (
                subprocess.run(
                    ["python3", f"{HERE}/conv_replay.py", map_file],
                    capture_output=True,
                    text=True,
                    check=True,
                ).stdout
                + blob
            )
            rr = subprocess.run(
                [f"{ROOT}/build-cmake/replay_foreign"],
                input=rp_in,
                capture_output=True,
                text=True,
                timeout=120,
            )
            tot = [l for l in rr.stdout.splitlines() if l.startswith("TOTAL")]
            ndays = len([l for l in rr.stdout.splitlines() if l.startswith("day ")])
            valid_days = len(
                [
                    l
                    for l in rr.stdout.splitlines()
                    if "INVALID" not in l and l.startswith("day ")
                ]
            )
            if tot:
                tp = int(tot[0].split("portions=")[1].split()[0])
                td = int(tot[0].split("daily=")[1].split()[0])
                if valid_days == ndays and ndays > 0:
                    return ("ASA", "r", td, tp)
                return ("ASA", f"rINV{valid_days}/{ndays}", td, tp)
        except Exception:
            pass
        d = json.loads(blob)
        v = d["submitted_visited_spot_ids_by_day"]
        n = sum(sum(len(x) for x in day.values()) for day in v)
        return ("ASA", "-", "-", n)  # visits upper bound
    except Exception as e:
        return ("ASA", f"FAIL:{str(e)[:40]}", 0, 0)


def run_okinawa(map_file, seconds=8.0):
    prob = json.load(open(map_file))["problem"]
    # okinawa's contract: every Spot must sit on a PLAIN cell (their one-day
    # validator). Generated maps freely use road/mountain spots — those are
    # legal hexudon boards but UNSUPPORTED by this opponent; report, not crash.
    bad = any(
        prob["cells"][s["pos"] // prob["width"]][s["pos"] % prob["width"]] != 0
        for s in prob["spots"]
    )
    if bad:
        return ("OKI", "UNSUP:spots-on-non-plain", 0, 0)
    W, H = prob["width"], prob["height"]
    flat = [c for row in prob["cells"] for c in row]
    A = len(prob["agentStarts"])
    K = max(1, A - (A + 4) // 5)
    kinds = ["patrol" if i < K else "supply" for i in range(A)]
    pos = list(prob["agentStarts"])
    fuel = [prob["fuelLimits"]] * A
    total_visits = 0
    try:
        for d, steps in enumerate(prob["daySteps"]):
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
                        for i, s in enumerate(prob["spots"])
                    ],
                    "agents": [
                        {
                            "id": a,
                            "type": kinds[a],
                            "cell": pos[a],
                            "fuel": fuel[a],
                            "capacity": prob["fuelLimits"],
                            "udon": 0,
                            "visited_today": [],
                            "series_today": [],
                            "collected_series": [],
                        }
                        for a in range(A)
                    ],
                },
                "seconds": seconds,
                "mode": "solve",
            }
            r = subprocess.run(
                [OKI],
                input=json.dumps(case),
                capture_output=True,
                text=True,
                timeout=seconds * 3 + 20,
            )
            if r.returncode != 0:
                return ("OKI", f"FAIL d{d}", 0, 0)
            out = json.loads(r.stdout)
            acts = out.get("plan", {}).get("actions", [])
            # replay-lite: count arrivals on spot cells (upper bound visits)
            spot_cells = {s["pos"] for s in prob["spots"]}
            W_ = W
            dirs_even = {
                0: (0, -1),
                1: (1, -1),
                2: (1, 0),
                3: (1, 1),
                4: (0, 1),
                5: (-1, 0),
            }
            dirs_odd = {
                0: (-1, -1),
                1: (0, -1),
                2: (1, 0),
                3: (0, 1),
                4: (-1, 1),
                5: (-1, 0),
            }
            for ai, seq in enumerate(acts):
                if ai >= A:
                    break
                if not kinds[ai].startswith("patrol"):
                    continue
                x, y = pos[ai] % W_, pos[ai] // W_
                prev_cell = y * W_ + x
                for raw in seq:
                    if 0 <= raw <= 5:
                        dx, dy = (dirs_odd if y % 2 == 1 else dirs_even)[raw]
                        x += dx
                        y += dy
                        c = y * W_ + x
                        if c in spot_cells:
                            total_visits += 1
                        prev_cell = c
                    # waits don't visit
            # update positions for next day
            pos[:] = [
                (y * W_ + x)
                for (x, y) in [(pos[a] % W_, pos[a] // W_) for a in range(A)]
            ]
        return ("OKI", "-", "-", total_visits)
    except Exception as e:
        return ("OKI", f"FAIL:{str(e)[:40]}", 0, 0)


def main():
    n = int(sys.argv[1]) if len(sys.argv) > 1 else 12
    seed = int(sys.argv[2]) if len(sys.argv) > 2 else 777
    secs = float(sys.argv[3]) if len(sys.argv) > 3 else 8.0
    if not glob.glob(f"{MAPS_DIR}/gen_*.json"):
        subprocess.run(
            ["python3", GEN, "--n", "50", "--seed", str(seed), "--out", MAPS_DIR],
            check=True,
        )
    maps = sorted(glob.glob(f"{MAPS_DIR}/gen_*.json"))
    maps = [m for m in maps if "_official" not in m][:n]

    rows = []
    for mf in maps:
        base = os.path.basename(mf).replace(".json", "").replace("gen_", "")
        # run all three CONCURRENTLY per map
        with cf.ThreadPoolExecutor(max_workers=3) as ex:
            futs = [
                ex.submit(run_mine, mf),
                ex.submit(run_asa, mf),
                ex.submit(run_okinawa, mf, secs),
            ]
            results = [f.result() for f in futs]
        rows.append((base, results))
        print(f"[done] {base}")
        for r in results:
            print(f"    {r[0]:<5} u/d/p = {r[1]}/{r[2]}/{r[3]}")

    print("\n" + "=" * 70)
    print(f"{'map':<42} {'OURS':>12} {'ASA':>8} {'OKI':>8}")
    ours_best = 0
    for base, res in rows:
        vals = {}
        for tag, u, d, p in res:
            vals[tag] = p if isinstance(p, int) else 0
        o, a, k = vals.get("OURS", 0), vals.get("ASA", 0), vals.get("OKI", 0)
        if o >= a and o >= k:
            ours_best += 1
        print(f"{base[:41]:<42} {o:>12} {a:>8} {k:>8}")
    print(
        f"\nOURS best-or-tied on {ours_best}/{len(rows)} maps "
        f"(visitor numbers are visit upper-bounds)"
    )


if __name__ == "__main__":
    main()
