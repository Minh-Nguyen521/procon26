#!/usr/bin/env python3
"""refill_probe.py — Pin the local server's REFILL quantum mechanics.

Crafts minimal 2-team, 2-agent matches (1 patrol + 1 tanker per team) on an
8x8 plain map; day-1 behavior is scripted per case; reads back dawn-of-day-2
patrol fuel to decide which co-location semantics the server grants refills
under. kind-deadline is 1s and the match auto-starts after the deadline.

Cases (patrol P starts at 18, tanker T starts at 21, all-plain: move=2 steps,
1 fuel; daySteps=10; F=20):
  A control : P idles on 19 all day; T moves to 19 and idles with it.
              -> expect REFILLED under any sane semantics.
  B crossing: P idles on 19 all day; T transits THROUGH 19 (arrives then
              immediately leaves). Server refills or not?
  C reverse : T idles on 19 all day; P transits THROUGH 19.
  D boundary: P arrives at 19 at the exact step T departs from it (zero
              interior overlap; both "at" 19 only at the shared step edge).
Usage: python3 refill_probe.py [port]
"""

import json, os, subprocess, sys, time, urllib.request, socket

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 18301
TAG = "/tmp/refill_probe"
os.makedirs(TAG, exist_ok=True)
SRVP = subprocess.run(
    [
        "find",
        "Archive/Procon37_Kyogi",
        "-name",
        "procon-server-darwin-arm64",
        "-print0",
    ],
    capture_output=True,
    text=True,
).stdout.rstrip("\x00")
SRVP = os.path.abspath(SRVP)


def api(path, token, body=None):
    url = f"http://127.0.0.1:{PORT}{path}?token={token}"
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(
        url,
        data=data,
        method="POST" if data else "GET",
        headers={"Content-Type": "application/json", "User-Agent": "curl/8"},
    )
    try:
        with urllib.request.urlopen(req, timeout=15) as r:
            raw = r.read().decode()
            return json.loads(raw) if raw.strip() else {}
    except urllib.error.HTTPError as e:
        return {"__err": e.code, "raw": e.read().decode(errors="replace")[:150]}


def wait_port(timeout=10):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            socket.create_connection(("127.0.0.1", PORT), 0.3).close()
            return True
        except Exception:
            time.sleep(0.2)
    return False


CFG = {
    "problem": {
        "width": 8,
        "height": 8,
        "cells": [[0] * 8 for _ in range(8)],
        "spots": [{"brand": 0, "pos": 18, "stocks": 1}],
        "agentStarts": [18, 21],
        "fuelLimits": 20,
        "daySteps": [10, 10, 10],
        "daySeconds": [10, 10, 10],
        "busyThreshold": 2,
        "jammedThreshold": 6,
    },
    "teams": [
        {"name": "probe", "token": "token-probe"},
        {"name": "dummy", "token": "token-dummy"},
    ],
}
CFG["problem"]["cells"][0][1] = 1
CFG["problem"]["cells"][1][0] = 2
CFG["problem"]["cells"][1][1] = 3


def run_case(name, pp, tp):
    cfg_path = f"{TAG}/cfg_{name}.json"
    json.dump(CFG, open(cfg_path, "w"))
    srv = subprocess.Popen(
        [
            SRVP,
            "-config",
            cfg_path,
            f"-addr=127.0.0.1:{PORT}",
            "-kind-deadline",
            "1s",
            "-match-start-delay",
            "1s",
        ],
        stdout=open(f"{TAG}/srv_{name}.log", "w"),
        stderr=subprocess.STDOUT,
    )
    try:
        if not wait_port():
            print(f"[{name}] server failed")
            return
        api("/agent", "token-probe", [0, 1])
        api("/agent", "token-dummy", [0, 1])
        # wait for match start (poll until day0 opens)
        d = {}
        for _ in range(120):
            d = api("/", "token-probe")
            if (
                d.get("day") == 0
                and isinstance(d.get("agents"), list)
                and d["agents"]
                and "kind" in d["agents"][0]
            ):
                break
            time.sleep(0.5)
        else:
            print(f"[{name}] never opened: {str(d)[:120]}")
            return
        api("/", "token-probe", [pp, tp])
        api("/", "token-dummy", [[-10], [-10]])
        # poll for day1 (post-crafted-day dawn)
        for _ in range(120):
            d = api("/", "token-probe")
            if d.get("day") == 1:
                break
            time.sleep(0.5)
        agents = d.get("agents", [])
        fuel = agents[0]["fuel"] if agents else None
        pos = agents[0]["pos"] if agents else None
        verdict = (
            "REFILLED" if fuel == 20 else ("PARTIAL??" if fuel is not None else "FAIL")
        )
        print(f"[{name}] patrol dawn fuel={fuel} pos={pos} -> {verdict}")
    finally:
        srv.terminate()
        try:
            srv.wait(3)
        except Exception:
            srv.kill()


def pad(acts, total=10):
    s = 0
    out = list(acts)
    for a in out:
        s += -a if a < 0 else 2
    if s < total:
        out.append(-(total - s))
    return out


def main():
    # Server dirs (odd-r probe): 0=NW,1=NE,2=E,3=SE,4=SW,5=W.
    # A: both idle at 19.
    run_case("A_idle_idle", pad([2]), pad([5, 5]))  # P: E->19 idle; T: WW->19 idle
    # B: P idles at 19; T crosses through 19: enters 19 then immediately leaves.
    run_case("B_cross_idle", pad([2]), pad([5, 5, 2]))
    # C: T idles at 19; P crosses: P enters 19 and leaves immediately.
    run_case("C_idle_cross", pad([2, 2]), pad([5, 5]))
    # D: boundary: T idles 2 at 19 then departs E; P arrives at 19 exactly then.
    run_case("D_boundary", pad([-2, 2]), pad([5, 5, -2, 2]))


if __name__ == "__main__":
    main()
