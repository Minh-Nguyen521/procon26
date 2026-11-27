#!/usr/bin/env python3
"""ours_client.py — drive OUR stdio solver (hexudon_solver) over the OFFICIAL
local server protocol (GET /setting, GET /, POST /agent, POST /?token=).

Role: thin bridge — translates official JSON state into the MAP/DAYS stdin
format the solver expects, converts the solver's MOVE/WAIT plan back into
official integer action lists (0-5 hex dirs, negative = grouped WAITs).

Usage: ours_client.py --base-url http://127.0.0.1:8080 --token token-ours
                       --solver build-cmake/hexudon_solver --config config.json
"""

import argparse, json, os, subprocess, sys, time, urllib.request, urllib.error

# Official-server direction tables (probed Nov-22 on the simplified
# procon-server): 0=top-left, 1=top-right, 2=right, 3=bottom-right,
# 4=bottom-left, 5=left — ODD-R offset layout (odd rows shifted LEFT).
# Verified: dir0 from (1,4)->(0,3), dir1 (1,4)->(0,4).
DT_ODDR = [
    [(-1, 0), (-1, 1), (0, 1), (1, 1), (1, 0), (0, -1)],  # even rows
    [(-1, -1), (-1, 0), (0, 1), (1, 0), (1, -1), (0, -1)],  # odd rows
]
DT = DT_ODDR  # alias for the plan converter (works on ABSOLUTE targets)


def api(base, path, token, body=None, timeout=20):
    url = base + path + ("&" if "?" in path else "?") + "token=" + token
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(
        url,
        data=data,
        method="POST" if data else "GET",
        headers={"Content-Type": "application/json", "User-Agent": "curl/8.4.0"},
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            raw = r.read().decode(errors="replace")
            if not raw.strip():
                return {"ok": True, "empty": True}
            return json.loads(raw)
    except urllib.error.HTTPError as e:
        raw = e.read().decode(errors="replace")
        try:
            d = json.loads(raw)
        except Exception:
            d = {"__http_err__": e.code, "raw": raw[:200]}
        # re-raise semantic signals; day-not-open returns as pseudo dict
        return (
            {"__http_err__": e.code, **d}
            if isinstance(d, dict)
            else {"__http_err__": e.code, "raw": raw[:200]}
        )


def wait_day_open(base, token, n_days):
    """Poll GET / until the current day carries agent kinds (match started
    and selection locked). Server returns AccessTimeError dicts before then."""
    while True:
        d = api(base, "/", token)
        if (
            d.get("day") is not None
            and d["day"] >= 0
            and isinstance(d.get("agents"), list)
            and d["agents"]
            and "kind" in d["agents"][0]
        ):
            return d
        time.sleep(1.0)


def select_kinds(base, token, kinds):
    try:
        api(base, "/agent", token, kinds)
    except urllib.error.HTTPError as e:
        print(f"[ours-bridge] kinds POST: {e.code} {e.read()[:120]}", file=sys.stderr)


def state_to_stdin(setting, dayinfo, prev_positions, prev_fuel):
    """Build the solver stdin: MAP block + current DAY block.
    Agents' current positions/fuel come from official dayinfo."""
    p = setting
    W, H = p["map"]["width"], p["map"]["height"]
    lines = [f"MAP {H} {W}"]
    # NOTE: main.cpp reads H then W then H*W tokens row-major
    flat = [c for row in p["map"]["cells"] for c in row]
    lines.append(" ".join(map(str, flat)))
    lines.append(str(len(p["spots"])))
    for s in p["spots"]:
        lines.append(f"{s['pos']} {s['brand']} {s['stocks']}")
    ags = dayinfo["agents"]
    lines.append(str(len(ags)))
    lines.append(" ".join(str(a["pos"]) for a in ags))
    # CARRIED FUEL (bug #6): official format does NOT reset fuel overnight;
    # the solver must know each agent's true fuel or it plans routes on fuel
    # that isn't there (whole-day NOT_ENOUGH_FUEL rejections). KEYWORD line
    # so the C++ parser can distinguish it from the numeric F_max line.
    lines.append("FUELS " + " ".join(str(a.get("fuel", 0)) for a in ags))
    lines.append(str(p["fuelLimits"]))
    lines.append(f"DAYS {len(p['daySteps'])}")
    lines.append(" ".join(map(str, p["daySteps"])))
    # current day block (official / has no per-day steps: derive it)
    day_idx = dayinfo.get("day", 0)
    steps = dayinfo.get("steps") or p["daySteps"][day_idx]
    lines.append(f"DAY {steps}")
    tf = {t["pos"]: t["status"] for t in dayinfo.get("traffics", [])}
    if any(v != 0 for v in tf.values()):
        # FORMAT FIX: the solver's parseDay expects "ROADSTATES pos st pos st
        # ... END" (space-separated pairs, leading keyword) — the old
        # "pos:st pos:st END" emission desynced the parser (it read pairs
        # off-by-one and silently classified everything CLEAR), so the
        # solver planned against CLEAR roads while the server applied jams:
        # step-budget overruns -> whole-day rejections and mid-day fuel
        # exhaustion (cfg_03b: patrol@2 fuel day7, days 8-9 vanished).
        toks = [f"{pos} {st}" for pos, st in tf.items() if st != 0]
        lines.append("ROADSTATES " + " ".join(toks) + " END")
    else:
        lines.append("NONE")
    return "\n".join(lines) + "\n"


def plan_to_official(setting, plan, dayinfo):
    """Convert solver JSON plan ({agents:[{actions:[{t:MOVE,target}|{t:WAIT,k}]}]})
    into official [[dir...|negwait...]...] using CURRENT agent positions.

    STEP ACCOUNTING: the server counts each MOVE by the terrain step cost of
    the DESTINATION cell (plain=2, mountain=3, road=1/2/4) and each wait by
    1, and requires the TOTAL to equal the day's step count exactly. The
    solver's own plan already sums correctly under the same costs, but the
    int encoding drops that info — so we re-derive the wait padding by
    tracking step costs and top up any deficit at the end."""
    W = setting["map"]["width"]
    H = setting["map"]["height"]
    cells = setting["map"]["cells"]
    day_steps = setting["daySteps"][dayinfo.get("day", 0)]
    ags = dayinfo["agents"]

    def enter_cost(tgt):
        # OFFICIAL SEMANTICS (行動詳細 walkthrough, patrol E: moving FROM a
        # plain cell consumes the PLAIN cost; server attributes every cost to
        # the DEPARTURE cell): this helper is only used as a fallback estimate.
        terr = cells[tgt // W][tgt % W]
        if terr == 0:
            return 2
        if terr == 2:
            return 3
        if terr == 3:
            return None
        st = 0
        for t in dayinfo.get("traffics", []):
            if t["pos"] == tgt:
                st = t.get("status", 0)
        return (1, 2, 4)[st] if st in (0, 1, 2) else 1

    def depart_cost(src):
        # authoritative per the 行動詳細 example: the cost of LEAVING a cell
        # is the cell's own cost (terrain + its CURRENT traffic state).
        return enter_cost(src)

    def neighbors(p):
        r, c = divmod(p, W)
        for dr, dc in DT[r & 1]:
            nr, nc = r + dr, c + dc
            if 0 <= nr < H and 0 <= nc < W:
                np_ = nr * W + nc
                if cells[nr][nc] != 3:
                    yield np_

    import heapq

    def route(src, dst):
        """Dijkstra over steps; returns list of intermediate cells."""
        if src == dst:
            return []
        dist = {src: 0}
        prev = {}
        pq = [(0, src)]
        while pq:
            dcur, u = heapq.heappop(pq)
            if u == dst:
                break
            if dcur > dist.get(u, 1 << 30):
                continue
            for v in neighbors(u):
                nd = dcur + (depart_cost(u) or 2)
                if nd < dist.get(v, 1 << 30):
                    dist[v] = nd
                    prev[v] = u
                    heapq.heappush(pq, (nd, v))
        if dst not in dist:
            return None
        path = []
        u = dst
        while u != src:
            path.append(u)
            u = prev[u]
        return path[::-1]

    out = []
    for a_i, agent_block in enumerate(plan["agents"]):
        pos = ags[a_i]["pos"]
        acts = []
        acts_cost = []  # per-emitted-action step cost (waits: their k)
        steps_used = 0
        wait_acc = 0
        for act in agent_block["actions"]:
            if act.get("t") == "MOVE":
                tgt = act["target"]
                if tgt != pos:
                    hops = route(pos, tgt)
                    if hops is None:
                        wait_acc += 1  # unreachable: degrade to wait
                    else:
                        # flush waits, then emit every hop direction
                        if wait_acc:
                            acts.append(-wait_acc)
                            acts_cost.append(wait_acc)
                            steps_used += wait_acc
                            wait_acc = 0
                        for nxt in hops:
                            r, c = divmod(pos, W)
                            found = -1
                            for d, (dr, dc) in enumerate(DT[r & 1]):
                                nr, nc = r + dr, c + dc
                                if nr * W + nc == nxt:
                                    found = d
                                    break
                            cst = depart_cost(pos) or 2
                            acts.append(found)
                            acts_cost.append(cst)
                            steps_used += cst
                            pos = nxt
            else:  # WAIT
                wait_acc += act.get("k", 1)
        if wait_acc:
            acts.append(-wait_acc)
            acts_cost.append(wait_acc)
            steps_used += wait_acc
        rem = day_steps - steps_used
        if rem > 0:
            acts.append(-rem)
        elif rem < 0:
            # OVERSHOOT TRIM (cfg_00 day1 REJECT forensics 2026-11-26): the
            # old trim popped (action, cost) pairs wholesale — popping the
            # trailing WAIT removed a REFILL RENDEZVOUS overlap (patrol parked
            # for the tanker), so the patrol kept walking unbeknownst to the
            # fuel model and died on the server (err=5) while our rFinal had
            # validated the UNTRIMMED plan. Waits are step-flexible: SHRINK
            # the last wait's size first; only if no wait remains, pop moves
            # from the tail (each popped move restores its cost).
            while rem < 0 and acts:
                last = acts[-1]
                if last < 0:  # trailing wait: shrink by min(deficit, size)
                    take = min(-last, -rem)
                    last += take  # less negative = shorter wait
                    rem += take
                    if last == 0:
                        acts.pop()
                        acts_cost.pop()
                    else:
                        acts[-1] = last
                        acts_cost[-1] = -last
                    if rem >= 0:
                        break
                    continue
                rem += acts_cost.pop()
                acts.pop()
            if rem > 0:
                acts.append(-rem)
            elif rem < 0:
                acts = [-day_steps]  # pathological fallback: idle day
        out.append(acts)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base-url", required=True)
    ap.add_argument("--token", required=True)
    ap.add_argument("--solver", required=True)
    ap.add_argument("--config", required=True)
    ap.add_argument(
        "--kinds",
        default=None,
        help="comma list of 0/1; default: heuristic K = max(1, A - A//4)",
    )
    args = ap.parse_args()

    setting = api(args.base_url, "/setting", args.token)
    n_agents = len(setting["agents"])
    n_days = len(setting["daySteps"])

    # choose kinds: mirrors our live heuristic (K = A - 1 on A>=4).
    # FIXED (cfg_07 forensics): A=3 used to go [0,0,0] — no tanker — and
    # ran DRY by day 3-4 on long matches (F 290 vs ~1200 total fuel demand;
    # whole days 4-9 vanished vs P37's [0,0,1]). Without a tanker a patrol
    # that exhausts fuel produces illegal plans and loses whole days.
    if args.kinds:
        kinds = [int(x) for x in args.kinds.split(",")]
    else:
        # TAU-AWARE KINDS (pm50 stratified batch, cfg_08 forensics): a board
        # with loose whole-match fuel (τ = ΣdaySteps·c̄ / (K_patrol·F_max)
        # < 1.2) gains nothing from dedicating an agent to refueling — ours
        # ran K=A-1 there and LOST -9 c2 to P37 with fuel never binding
        # (τ=0.73). Conversely every fuel-tight board needs the tanker
        # (τ>=1.2: keep K=A-1; cfg_07-style dry-death otherwise).
        tau = 0.0
        tau2 = 0.0
        try:
            mp = setting.get("map", {})
            cells = mp.get("cells", [])
            flat = []
            for row in cells:
                if isinstance(row, str):
                    flat.extend(int(c) if c.isdigit() else 0 for c in row)
                elif isinstance(row, list):
                    flat.extend(row)
            # departure-cell fuel pricing: plain 1, road/mountain/pond-ish 2
            cbar = sum(1 if int(t) == 0 else 2 for t in flat) / max(1, len(flat))
            ds = setting.get("daySteps", [])
            F = setting.get("fuelLimits") or 0
            # K under the default A-1 rule (needed for the ratio denominator)
            Kn = max(1, n_agents - 1) if n_agents >= 3 else n_agents
            if F and Kn:
                tau = sum(ds) * cbar / (Kn * F)
                # with ONE MORE tanker (A-2 patrols): how binding is fuel then?
                if n_agents >= 4:
                    tau2 = sum(ds) * cbar / (max(1, n_agents - 2) * F)
        except Exception:
            tau = 0.0
        tk = os.environ.get("TAU_KINDS", "0")
        # PER-DAY PEAK GATE (cfg_08 A/B 2026-11-27): tau aggregates the whole
        # match, but fuel binds WITHIN a day — cfg_08 (F=208, daySteps
        # [190,89,213,104,107]) has tau=0.82 "loose" yet day0 alone needs
        # ~190*1.46=277 fuel > F; TAU_KINDS=1 all-patrol ran agents dry
        # (fuel<=5 by day3, day4 only 5/11 chains, portions 353->184) and
        # FLIPPED a winning board to a loss vs P37. All-patrol additionally
        # requires every single day to be survivable per-patrol:
        # max(daySteps)*cbar < F.
        peak_ok = bool(ds) and F and max(ds) * cbar < F
        if n_agents >= 3 and 0 < tau < 1.2 and peak_ok and tk == "1":
            kinds = [0] * n_agents  # all patrol: fuel is non-binding
        elif n_agents >= 3:
            K = n_agents - 1
            kinds = [0] * K + [1] * (n_agents - K)
        else:
            kinds = [0] * n_agents
        if os.environ.get("TAU_KINDS_DEBUG"):
            print(
                f"[ours-bridge] tau={tau:.2f} tau2={tau2:.2f} kinds={kinds}",
                file=sys.stderr,
            )
    select_kinds(args.base_url, args.token, kinds)
    print(f"[ours-bridge] kinds={kinds}", file=sys.stderr)

    last_submitted = None
    while True:
        d = wait_day_open(args.base_url, args.token, n_days)
        cur = d["day"]
        if last_submitted is not None and cur <= last_submitted:
            time.sleep(1.0)
            continue
        if cur >= n_days:
            break
        stdin_data = state_to_stdin(setting, d, None, None)
        # SOLVER_INPUT_TRACE: dump per-day stdin for offline divergence
        # replay (SupplierTail applies in standalone repros but not on the
        # game path; compounding REJECT-day state desync suspected).
        if os.environ.get("SOLVER_INPUT_TRACE"):
            with open(f"{os.environ['SOLVER_INPUT_TRACE']}/day{cur}.stdin", "w") as f:
                f.write(stdin_data)
        r = subprocess.run(
            [args.solver, args.config],
            input=stdin_data,
            capture_output=True,
            text=True,
            timeout=180,
            env={
                **__import__("os").environ,
                "HEXUDON_KINDS": ",".join(map(str, kinds)),
            },
        )
        if r.returncode != 0:
            print(
                f"[ours-bridge] solver FAIL day {cur}: {r.stderr[-200:]}",
                file=sys.stderr,
            )
            plans = [[] for _ in range(n_agents)]
        else:
            # FINAL_PLAN_DUMP passthrough (cfg_24 reject forensics): the solver
            # dumps [fpd] lines on stderr; capture_output swallowed them, so
            # isolated reruns couldn't bisect solver-JSON vs posted plan.
            for _ln in r.stderr.splitlines():
                if _ln.startswith("[fpd]"):
                    print(_ln, file=sys.stderr)
            plan = json.loads(r.stdout.strip().splitlines()[-1])
            plans = plan_to_official(setting, plan, d)
        try:
            resp = api(args.base_url, "/", args.token, plans)
            if resp.get("revision", 1) < 0:
                print(f"[ours-bridge] REJECTED day {cur}: {resp}", file=sys.stderr)
            else:
                print(f"[ours-bridge] day {cur} submitted ok", file=sys.stderr)
            last_submitted = cur
        except urllib.error.HTTPError as e:
            print(
                f"[ours-bridge] submit ERR day {cur}: {e.code} {e.read()[:200]}",
                file=sys.stderr,
            )
            last_submitted = cur  # don't retry a dead day forever
    print("[ours-bridge] done", file=sys.stderr)


if __name__ == "__main__":
    main()
