#!/usr/bin/env python3
"""analyze_fleet_health.py — dry-day frequency + precursor correlation.

Joins fleet-health telemetry lines (engine_structured.log, "fleet_health"
JSON events) with replay.json per-day types. Answers the two questions the
2026-12-01 swarm posed BEFORE any fuel-safety intervention:
  1. How often do dry-day precursors occur (h_min < threshold)?
  2. Precision of h_min<D → next-day type-crash?

Usage: analyze_fleet_health.py RUN_DIR [RUN_DIR ...] [--threshold 10]
Each RUN_DIR = .battle_runs/<name> containing engine_structured.log + replay.json.
"""

import json, sys, glob, os, re


def load_telemetry(run_dir):
    path = os.path.join(run_dir, "engine_structured.log")
    rows = []
    if not os.path.exists(path):
        return rows
    for line in open(path, errors="replace"):
        i = line.find('{"ev":"fleet_health"')
        if i < 0:
            continue
        try:
            d = json.loads(line[i:])
            if d.get("ev") == "fleet_health":
                rows.append(d)
        except Exception:
            pass
    return rows


def load_replay_types(run_dir):
    path = os.path.join(run_dir, "replay.json")
    out = {}
    if not os.path.exists(path):
        return out
    try:
        d = json.load(open(path))
        for day in d.get("days", []):
            for t in day.get("teams", []):
                if t.get("submitted"):
                    out[day["day"]] = {
                        "types": t.get("types", 0),
                        "servings": t.get("servings", 0),
                    }
    except Exception:
        pass
    return out


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    thr = 10
    for a in sys.argv[1:]:
        if a.startswith("--threshold"):
            thr = (
                int(a.split("=")[1])
                if "=" in a
                else int(sys.argv[sys.argv.index(a) + 1])
            )
    runs = []
    for a in args:
        runs.extend(glob.glob(a))
    if not runs:
        print(__doc__)
        sys.exit(1)

    total_prec = 0
    hit_crash = 0  # precursor day D, crash on D+1
    nohit_but_low = 0  # precursor, next day fine
    crash_no_prec = 0  # low types day, previous day showed NO precursor
    crash_types = []
    normal_types_after_prec = []
    per_run_summary = []
    dry_dawns = 0
    days_total = 0

    for run_dir in sorted(runs):
        tel = load_telemetry(run_dir)
        typ = load_replay_types(run_dir)
        if not tel or not typ:
            per_run_summary.append((run_dir, "SKIP (no telemetry or replay)"))
            continue
        row = []
        for t in sorted(tel, key=lambda x: x["day"]):
            d = t["day"]
            nxt = typ.get(d + 1, {}).get("types")
            cur = typ.get(d, {}).get("types")
            row.append((d, t["h_min"], t["h_lt25"], t["tanker_tail_idle"], cur, nxt))
            days_total += 1
            if t["h_min"] < thr:
                dry_dawns += 1
            if t["h_min"] < thr and nxt is not None:
                total_prec += 1
                if nxt <= 20:  # crash signature: types 18-ish vs normal 24-32
                    hit_crash += 1
                    crash_types.append((os.path.basename(run_dir), d, t["h_min"], nxt))
                else:
                    normal_types_after_prec.append(
                        (os.path.basename(run_dir), d, t["h_min"], nxt)
                    )
        # low-types days without a previous-day precursor (missed-detection class)
        for d, info in sorted(typ.items()):
            if info["types"] <= 20 and d > 0:
                prev = [r for r in row if r[0] == d - 1]
                if prev and prev[0][1] >= thr:
                    crash_no_prec += 1
        per_run_summary.append((os.path.basename(run_dir), row))

    print(f"runs analyzed: {len(per_run_summary)}   days: {days_total}")
    print(
        f"dry-dawn events (h_min<{thr}): {dry_dawns}/{days_total} "
        f"({100 * dry_dawns / max(1, days_total):.0f}% of day-ends)"
    )
    print()
    print("PER-DAY (day, h_min, lt25, tanker_tail_idle, today_types, next_types):")
    for name, row in per_run_summary:
        if isinstance(row, str):
            print(f"  {name}: {row}")
        else:
            print(f"  {name}:")
            for r in row:
                flag = " <-- PRECURSOR" if r[1] < thr else ""
                print(
                    f"    d{r[0]}: h_min={r[1]:3} lt25={r[2]} tkIdle={r[3]:3} "
                    f"types={r[4]} next={r[5]}{flag}"
                )
    print()
    if total_prec + crash_no_prec:
        precision = hit_crash / max(1, total_prec)
        print(
            f"PRECISION of h_min<{thr} -> next-day crash (types<=20): "
            f"{hit_crash}/{total_prec} = {precision:.0%}"
        )
        print(f"crashes with NO precursor (missed detections): {crash_no_prec}")


if __name__ == "__main__":
    main()
