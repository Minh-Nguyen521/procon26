#!/usr/bin/env python3
"""Drive Procon37_Kyogi solver (file-based) over gen maps; report ITS OWN
score (totalUdon/daily brands from score-next.json accumulated) per map.
Usage: run_kyogi.py <mapdir> [n]"""

import glob, json, os, subprocess, sys, shutil

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
KY = f"{ROOT}/Archive/Procon37_Kyogi/main"

mapdir = sys.argv[1]
n = int(sys.argv[2]) if len(sys.argv) > 2 else 20
maps = sorted(x for x in glob.glob(f"{mapdir}/gen_*.json") if "official" not in x)[:n]

for mf in maps:
    wd = "/tmp/_kyogi_run"
    shutil.rmtree(wd, ignore_errors=True)
    os.makedirs(wd)
    r = subprocess.run(
        ["python3", f"{HERE}/conv_kyogi.py", mf, wd], capture_output=True, text=True
    )
    if r.returncode != 0:
        print(os.path.basename(mf), "CONV-FAIL")
        continue
    s = json.load(open(f"{wd}/match-setting.json"))
    nDays = len(s["daySteps"])
    # select kinds (capped search so the melee finishes in reasonable time)
    TL = "8000"
    subprocess.run(
        [
            KY,
            "--time-limit-ms",
            TL,
            "select",
            f"{wd}/match-setting.json",
            f"{wd}/agents.json",
        ],
        capture_output=True,
        cwd=wd,
        timeout=300,
    )
    totalU = 0
    totalDB = 0
    ok = True
    scorePath = None
    for day in range(nDays):
        cmd = [
            KY,
            "--time-limit-ms",
            TL,
            "solve",
            f"{wd}/match-setting.json",
            f"{wd}/match-state.json",
        ]
        if day > 0:
            cmd.append(f"{wd}/score-next.json")
        r = subprocess.run(cmd, capture_output=True, text=True, cwd=wd, timeout=600)
        if r.returncode != 0:
            print(os.path.basename(mf), f"SOLVE-FAIL day{day}", r.stderr[:60])
            ok = False
            break
        # advance state: result-state.json -> match-state.json (needs day+1 schema)
        rs = json.load(open(f"{wd}/result-state.json"))
        sc = json.load(open(f"{wd}/score-next.json"))
        totalU = sc.get("totalUdon", totalU)
        totalDB = sc.get("sumOfDailyBrandCounts", totalDB)
        if rs.get("day", day) >= nDays - 1:
            break
        st = json.load(open(f"{wd}/match-state.json"))
        st["day"] = rs["day"] + 1
        st["agents"] = rs["agents"]
        json.dump(st, open(f"{wd}/match-state.json", "w"))
    if ok:
        print(f"{os.path.basename(mf)[:40]:<42} udon={totalU} dailyBrands={totalDB}")
