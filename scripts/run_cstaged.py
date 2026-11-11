#!/usr/bin/env python3
"""Drive the c_staged engine (Archive/procon2026-competition-system) over a
gen_maps problem, day by day, accumulating objective [chains, daily, balls].
Per day: solve -> report.next_history_draft saved; day.json advanced by
replaying the answer locally through OUR rules-agnostic estimate? No —
simplest: keep feeding next_history_draft (it contains state derived
by THEIR engine), while day.json just moves day index & fuels. Their adapter
reconstructs actual positions from history? Test empirically.
Usage: run_cstaged.py problem.json [binary]"""
import json, os, subprocess, sys, tempfile

src = sys.argv[1]
BIN = sys.argv[2] if len(sys.argv) > 2 else "/tmp/cstaged_build/c_staged_competition"
wd = tempfile.mkdtemp(prefix="csdrv")
subprocess.run(["python3", "scripts/conv_cstaged.py", src, wd], check=True)
mc = json.load(open(f"{wd}/map.json"))["map_config"]
json.dump(mc, open(f"{wd}/map.json", "w"))
ndays = len(mc["daySteps"])
hist_path = None
tot = [0, 0, 0]
for d in range(ndays):
    # regenerate ONLY day.json (map.json stays flattened after first conv)
    day = json.load(open(f"{wd}/day.json"))
    day["day"] = d
    json.dump(day, open(f"{wd}/day.json", "w"))
    cmd = [BIN, f"{wd}/map.json", f"{wd}/day.json", "--offline",
           "--budget-seconds", os.environ.get("CS_BUDGET", "55"),
           "--report", f"{wd}/rep.json"]
    if hist_path: cmd += ["--history", hist_path]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    if r.returncode != 0 or "error" in r.stdout[:50]:
        print("day", d, "FAIL", r.stdout[:120]); break
    rep = json.load(open(f"{wd}/rep.json"))
    obj = rep["objective"]
    tot = [tot[0] + obj[0], tot[1] + obj[1], tot[2] + obj[2]]
    hd = rep["next_history_draft"]; hd["confirmed"] = True
    json.dump(hd, open(f"{wd}/hist.json", "w"))
    hist_path = f"{wd}/hist.json"
    print("day %d obj=%s cum=%s" % (d, obj, tot))
print("FINAL chains/daily/balls:", tot)
