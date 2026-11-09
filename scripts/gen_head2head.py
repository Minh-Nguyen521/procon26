#!/usr/bin/env python3
"""Head-to-head: our solver (bench5) vs archive asahikawa on GENERATED maps.

Both sides play the same problems; scores come from each side's own
evaluation, converted to the shared lexicographic metrics:
  - asahikawa self-play JSON reports per-day 'balls' (portions), visited
    spots and kinds; we convert to distinct-types / dailyTypes / portions
    under the same server rules (brand unique per (team, day), collect at
    arrival, stocks consumed).
  - our bench5 prints portions= dailyTypes= uniqueTypes= directly.

Usage: gen_head2head.py [n_maps] [seed] [iters] [asa_term_ms]
"""

import json, os, subprocess, sys, tempfile, glob

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
N = int(sys.argv[1]) if len(sys.argv) > 1 else 10
SEED = int(sys.argv[2]) if len(sys.argv) > 2 else 42
ITERS = int(sys.argv[3]) if len(sys.argv) > 3 else 100000
TERM_MS = int(sys.argv[4]) if len(sys.argv) > 4 else 5000
MAPDIR = f"/tmp/h2h_s{SEED}"
ASA = f"{ROOT}/Archive/procon2026_asahikawa/build_asa/solver"
BENCH = f"{ROOT}/build-cmake/bench5"
CONV = f"{HERE}/gen_maps.py"

subprocess.run(
    ["python3", CONV, "--n", str(N), "--seed", str(SEED), "--out", MAPDIR],
    check=True,
    capture_output=True,
)

maps = sorted(
    glob.glob(f"{MAPDIR}/gen_*_normal.json")
    + glob.glob(f"{MAPDIR}/gen_*_tight.json")
    + glob.glob(f"{MAPDIR}/gen_*_rich.json")
)
m_wins = a_wins = ties = 0
m_dt_tot = a_dt_tot = 0
m_p_tot = a_p_tot = 0
rows = []

for mp in maps:
    base = os.path.basename(mp).replace(".json", "")
    # ---------- ours ----------
    inp = subprocess.run(
        ["python3", f"{HERE}/conv_testgame.py", mp],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    r = subprocess.run(
        [BENCH, "new", str(ITERS), "4", "200"],
        input=inp,
        capture_output=True,
        text=True,
        env={**os.environ, "AUTO_K": "1", "MATCH_MASK": "1"},
    )
    last = r.stdout.strip().splitlines()[-1]
    try:
        m_p = int(last.split("portions=")[1].split()[0])
        m_d = int(last.split("dailyTypes=")[1].split()[0])
        m_u = int(last.split("uniqueTypes=")[1].split()[0])
    except Exception:
        rows.append((base, "OURS-FAIL", last[:80]))
        continue

    # ---------- asahikawa ----------
    off = mp.replace(".json", "_official.json")
    try:
        ar = subprocess.run(
            [
                ASA,
                "--play-game-json",
                off,
                "--terminal-budget-ms",
                str(TERM_MS),
                "--lns-budget-ms",
                str(TERM_MS // 3),
            ],
            capture_output=True,
            text=True,
            timeout=600,
        )
        aj = None
        for line in reversed(ar.stdout.strip().splitlines()):
            if line.startswith("{") and "actions_by_day" in line:
                aj = json.loads(line)
                break
        # kinds chosen: kinds array 0=patrol 1=refuel
        kinds = aj["kinds"]
        visits = aj.get("submitted_visited_spot_ids_by_day") or []
        dropped = aj.get("submitted_dropped_spot_ids_by_day") or []
        # per-day visited spot ids; visit = collect portion
        a_p = 0
        day_types = 0
        uniq = set()
        # need spot->brand mapping from the problem
        prob = json.load(open(mp))["problem"]
        pos2brand = {s["pos"]: s["brand"] for s in prob["spots"]}
        stocks = {s["pos"]: s["stocks"] for s in prob["spots"]}
        a_starts = prob["agentStarts"]
        for day_visits in visits:
            todays = set()
            for ag, ids in day_visits.items():
                # agent index -> visited spot ids (positions)
                for sid in ids:
                    pass
            # ids are spot indices into prob['spots']
            for ag, ids in day_visits.items():
                for sid in ids:
                    pos = prob["spots"][int(sid)]["pos"]
                    todays.add(pos2brand[pos])
                    a_p += 1
            day_types += len(todays)
            uniq |= todays
        a_d = day_types
        a_u = len(uniq)
    except Exception as e:
        rows.append((base, "ASA-FAIL", str(e)[:90]))
        continue

    # lexicographic compare: (unique types, daily, portions)
    mine = (m_u, m_d, m_p)
    theirs = (a_u, a_d, a_p)
    verdict = "MINE" if mine > theirs else ("ASA" if theirs > mine else "TIE")
    if verdict == "MINE":
        m_wins += 1
    elif verdict == "ASA":
        a_wins += 1
    else:
        ties += 1
    m_dt_tot += m_d
    a_dt_tot += a_d
    m_p_tot += m_p
    a_p_tot += a_p
    rows.append(
        (
            base,
            verdict,
            f"mine(u{m_u} d{m_d} p{m_p}) vs asa(u{a_u} d{a_d} p{a_p}) kinds={kinds}",
        )
    )

print("=" * 78)
for row in rows:
    print(f"{row[0]:<44} {row[1]:<10} {row[2]}")
print("=" * 78)
print(f"WINS mine={m_wins} asa={a_wins} tie={ties} / {len(rows)}")
print(f"TOTALS mine: daily={m_dt_tot} portions={m_p_tot}")
print(f"TOTALS asa : daily={a_dt_tot} portions={a_p_tot}")
print(f"(seed={SEED} iters={ITERS} asa_term_ms={TERM_MS})")
