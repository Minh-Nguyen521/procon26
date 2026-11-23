#!/usr/bin/env python3
"""local50_driver.py — run generated configs on the OFFICIAL local
procon-server (darwin-arm64) with 3 engines head-to-head:
  ours     (hexudon_solver via ours_client.py bridge)
  proton37 (Archive/procon37 hexudon_main, native official client)
  c_staged (match_client.py + c_staged_competition engine)

Scoring: collect_proxy records every POST per token; after the match a
python export feeds score_replay (our verified CoreSimulator) for all
teams' C1/C2/C3.

Usage: local50_driver.py [--cfg-dir /tmp/local50] [--first 0] [--count 50]
"""

import argparse, json, os, shutil, signal, socket, subprocess, sys, time, urllib.request, urllib.error

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SERVER_BIN = (
    ROOT + "/Archive/Procon37_Kyogi/回答システムに関する情報・簡易版の回答用サーバー"
    "/簡易サーバー/procon-server-darwin-arm64"
)
P37_BIN = ROOT + "/Archive/procon37/output/local/hexudon_main"
CSTAGED_CLIENT = (
    ROOT
    + "/Archive/procon2026-competition-system/competition/c_staged/official/match_client.py"
)
CSTAGED_ENGINE = "/tmp/cstaged_build/c_staged_competition"
OUR_SOLVER = ROOT + "/build-cmake/hexudon_solver"
SCORE_REPLAY = ROOT + "/build-cmake/score_replay"
OUR_CONFIG = "/tmp/config_local8s.json"  # short budget: local days flip fast


def http_get(url, timeout=5):
    req = urllib.request.Request(url, headers={"User-Agent": "curl/8.4.0"})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode())


def wait_port(port, proc, timeout=15):
    t0 = time.time()
    while time.time() - t0 < timeout:
        if proc.poll() is not None:
            return False
        try:
            with socket.create_connection(("127.0.0.1", port), 0.5):
                return True
        except OSError:
            time.sleep(0.2)
    return False


def export_replay_input(cfg, rec_file, out_path):
    """Convert a collect_proxy records file + config into score_replay stdin."""
    p = cfg["problem"]
    rec = json.load(open(rec_file))
    # per-token ordered plans + kinds
    kinds, plans = {}, {}
    for post in rec["posts"]:
        path = post["path"]
        # token preference: explicit field (Procon-Token header) > query param
        tok = post.get("token") or path.split("token=")[-1]
        if path.startswith("/agent"):
            kinds[tok] = post["body"]
        else:  # "/" actions
            plans.setdefault(tok, []).append(post["body"])
    teams = cfg["teams"]
    W, H = p["width"], p["height"]
    n_days = len(p["daySteps"])
    A = len(p["agentStarts"])
    lines = [f"MAP {H} {W}"]
    lines.append(" ".join(str(c) for row in p["cells"] for c in row))
    lines.append(str(len(p["spots"])))
    for s in p["spots"]:
        lines.append(f"{s['pos']} {s['brand']} {s['stocks']}")
    lines.append(str(A))
    lines.append(" ".join(map(str, p["agentStarts"])))
    lines.append(f"{p['fuelLimits']} {p['busyThreshold']} {p['jammedThreshold']}")
    lines.append(f"DAYS {n_days}")
    lines.append(" ".join(map(str, p["daySteps"])))
    lines.append(f"TEAMS {len(teams)}")
    for t in teams:
        k = kinds.get(t["token"], [0] * A)
        lines.append(t["token"] + " " + " ".join(map(str, k)))
    # per-day traffic snapshots captured by the proxy (first GET / of the day)
    gets = rec.get("gets", {})
    for d in range(n_days):
        lines.append(f"DAY {p['daySteps'][d]}")
        # prefer ours' first view of the day (all teams see the same roads);
        # fall back to any token's snapshot; else assume all-clear.
        snaps = gets.get(str(d), {})
        snap = snaps.get("token-ours") or (
            next(iter(snaps.values()), None) if snaps else None
        )
        tr = (snap or {}).get("traffics") or []
        tr_nz = [(t["pos"], t["status"]) for t in tr if t.get("status")]
        if tr_nz:
            lines.append(
                f"TRAFFIC {len(tr_nz)} " + " ".join(f"{a} {b}" for a, b in tr_nz)
            )
        else:
            lines.append("TRAFFIC 0")
        for t in teams:
            tp = plans.get(t["token"], [])
            if d < len(tp):
                lines.append(f"TEAM 0 PLAN")
                for a_acts in tp[d]:
                    lines.append(str(len(a_acts)) + " " + " ".join(map(str, a_acts)))
                # pad missing agents
                for _ in range(A - len(tp[d])):
                    lines.append("0")
            else:
                lines.append("TEAM 0 SKIP")
    open(out_path, "w").write("\n".join(lines) + "\n")


def run_match(cfg_path, srv_port, px_port, log_dir, time_cap):
    base = f"http://127.0.0.1:{px_port}"
    cfg = json.load(open(cfg_path))
    A = len(cfg["problem"]["agentStarts"])
    n_days = len(cfg["problem"]["daySteps"])
    rec_file = f"{log_dir}/records.json"

    srv_log = open(f"{log_dir}/server.log", "w")
    srv = subprocess.Popen(
        [
            SERVER_BIN,
            "-config",
            cfg_path,
            f"-addr=127.0.0.1:{srv_port}",
            "-kind-deadline",
            "120s",
            "-match-start-delay",
            "3s",
        ],
        stdout=srv_log,
        stderr=srv_log,
    )
    if not wait_port(srv_port, srv, 10):
        srv.terminate()
        return None, "server failed to start"
    px = subprocess.Popen(
        [
            sys.executable,
            HERE + "/collect_proxy.py",
            str(px_port),
            str(srv_port),
            rec_file,
        ],
        stdout=open(f"{log_dir}/proxy.log", "w"),
        stderr=subprocess.STDOUT,
    )
    if not wait_port(px_port, px, 10):
        srv.terminate()
        px.terminate()
        return None, "proxy failed to start"

    procs = []
    try:
        # engines all talk to the PROXY port
        cs_kinds = ["0"] * max(1, A - 1) + (["1"] if A > 1 else [])
        for _ in range(30):
            try:
                http_get(base + "/setting?token=token-ours")
                break
            except Exception:
                time.sleep(0.5)
        procs.append(
            subprocess.Popen(
                [P37_BIN],
                env={
                    **os.environ,
                    "HEXUDON_BASE_URL": base,
                    "HEXUDON_TOKEN": "token-p37",
                },
                stdout=open(f"{log_dir}/p37.log", "w"),
                stderr=subprocess.STDOUT,
            )
        )
        # LAUNCH ORDER: P37 spends ~30s searching agent kinds and the server
        # CLOSES the kind window once every team has submitted (a late P37
        # misses it and scores 0). Start P37 first, hold the others back.
        time.sleep(30)
        run_dir = f"{log_dir}/cs_run"
        shutil.rmtree(run_dir, ignore_errors=True)
        os.makedirs(run_dir, exist_ok=True)
        procs.append(
            subprocess.Popen(
                [
                    sys.executable,
                    CSTAGED_CLIENT,
                    "--base-url",
                    base,
                    "--run-dir",
                    run_dir,
                    "--engine",
                    CSTAGED_ENGINE,
                    "--token-env",
                    "CS_TOKEN",
                    "--kinds",
                    ",".join(cs_kinds),
                ],
                env={**os.environ, "CS_TOKEN": "token-cstaged"},
                stdout=open(f"{log_dir}/cstaged.log", "w"),
                stderr=subprocess.STDOUT,
            )
        )
        procs.append(
            subprocess.Popen(
                [
                    sys.executable,
                    HERE + "/ours_client.py",
                    "--base-url",
                    base,
                    "--token",
                    "token-ours",
                    "--solver",
                    OUR_SOLVER,
                    "--config",
                    OUR_CONFIG,
                ],
                stdout=open(f"{log_dir}/ours.log", "w"),
                stderr=subprocess.STDOUT,
            )
        )

        # wait until server exits (match finished) or time cap
        t0 = time.time()
        while srv.poll() is None and time.time() - t0 < time_cap:
            time.sleep(2)
        if srv.poll() is None:
            # match stalled — kill everything, score what we have
            for p_ in procs:
                p_.kill()
            srv.terminate()
            time.sleep(1)
        else:
            for p_ in procs:
                try:
                    p_.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    p_.kill()
        # score
        export_replay_input(cfg, rec_file, f"{log_dir}/replay.txt")
        r = subprocess.run(
            [SCORE_REPLAY],
            stdin=open(f"{log_dir}/replay.txt"),
            capture_output=True,
            text=True,
            timeout=120,
        )
        if r.returncode != 0:
            return None, f"score_replay fail: {r.stderr[-200:]}"
        scores = {}
        for line in r.stdout.strip().splitlines():
            parts = line.split()
            if len(parts) == 4:
                scores[parts[0]] = {
                    "c1": int(parts[1]),
                    "c2": int(parts[2]),
                    "c3": int(parts[3]),
                }
        return scores, None
    finally:
        for p_ in procs:
            if p_.poll() is None:
                p_.kill()
        if srv.poll() is None:
            srv.terminate()
        if px.poll() is None:
            px.terminate()
        try:
            srv_log.close()
        except Exception:
            pass


def cfg_teams(cfg_path):
    return [t["token"] for t in json.load(open(cfg_path))["teams"]]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cfg-dir", default="/tmp/local50")
    ap.add_argument("--out", default="results50.json")
    ap.add_argument("--first", type=int, default=0)
    ap.add_argument("--count", type=int, default=50)
    ap.add_argument("--srv-port", type=int, default=18081)
    ap.add_argument("--px-port", type=int, default=18082)
    ap.add_argument("--time-cap", type=int, default=900)
    args = ap.parse_args()

    all_out = {}
    if os.path.exists(args.out):
        try:
            all_out = json.load(open(args.out))
        except Exception:
            all_out = {}
    for i in range(args.first, args.first + args.count):
        cfg = f"{args.cfg_dir}/cfg_{i:02d}.json"
        if not os.path.exists(cfg):
            continue
        if f"cfg_{i:02d}" in all_out:
            print(f"cfg_{i:02d}: cached, skip")
            continue
        log_dir = f"{args.cfg_dir}/logs_{i:02d}"
        os.makedirs(log_dir, exist_ok=True)
        est = sum(json.load(open(cfg))["problem"]["daySeconds"]) + 90
        scores, err = run_match(
            cfg, args.srv_port, args.px_port, log_dir, max(est, 240)
        )
        # completeness check: every team must have n_days action posts,
        # else the game is INVALID — drop it so a rerun can pick it up.
        n_days = len(json.load(open(cfg))["problem"]["daySteps"])
        rec_file = f"{log_dir}/records.json"
        if os.path.exists(rec_file):
            from collections import Counter

            rec_posts = json.load(open(rec_file))["posts"]
            cnt = Counter(
                (p_.get("token") or p_["path"].split("token=")[-1])
                for p_ in rec_posts
                if not p_["path"].startswith("/agent")
            )
            if not all(cnt.get(t, 0) >= n_days for t in cfg_teams(cfg)):
                print(f"cfg_{i:02d}: INVALID (plans: {dict(cnt)}, need {n_days})")
                continue  # do NOT cache: will rerun next pass
        all_out[f"cfg_{i:02d}"] = {"scores": scores, "err": err}
        json.dump(all_out, open(args.out, "w"), indent=1)
        print(f"cfg_{i:02d}: {scores if scores else err}")
    json.dump(all_out, open(args.out, "w"), indent=1)


if __name__ == "__main__":
    main()
