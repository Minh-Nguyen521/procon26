#!/usr/bin/env python3
"""auto_battle.py — end-to-end autonomous battle-improve loop.

Watches the live server for a match. When one starts, launches BOTH engines
with two tokens:
  - ours:  build-cmake/hexudon_rest  (HEXUDON_TOKEN = active token in .env)
  - P37:   Archive/procon-httpclient-2026 client via proxy_adapter
           (fronted by the OTHER CTU token)

After the match: compares final scores (lexicographic c1 > c2 > c3).
On a LOSS it gathers forensics (replay, proxy logs, state snapshots) into a
report file, then invokes `opencode run` (non-interactive CLI) with a prompt
that instructs the agent to diagnose, fix, rebuild, test, and commit.
Then re-arms and waits for the next match. Stops only on --wins N target or
Ctrl-C.

Usage:
  python3 scripts/auto_battle.py [game_id] [--wins 3] [--no-llm]
Env: .env (tokens, HEXUDON_API_BASE), HEXUDON_GAME_ID fallback.
"""

import argparse, json, os, subprocess, sys, time, zlib
import threading
import urllib.error, urllib.parse, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def load_env():
    env = {}
    for line in open(os.path.join(ROOT, ".env")):
        line = line.strip()
        if line and not line.startswith("#") and "=" in line:
            k, v = line.split("=", 1)
            env[k] = v
    # the OTHER (commented) token fronts P37
    for line in open(os.path.join(ROOT, ".env")):
        if line.startswith("# HEXUDON_TOKEN="):
            env["P37_TOKEN"] = line.strip().split("=", 1)[1]
    return env


def api(base, token, path, method="GET", body=None, timeout=15):
    req = urllib.request.Request(
        base + path,
        data=body.encode() if body else None,
        method=method,
        headers={
            "Authorization": "Bearer " + token,
            "Content-Type": "application/json",
            "User-Agent": "curl/8.4.0",
        },
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, json.loads(r.read() or b"{}")
    except urllib.error.HTTPError as e:
        try:
            return e.code, json.loads(e.read() or b"{}")
        except Exception:
            return e.code, {}
    except Exception as e:
        return 0, {"detail": str(e)}


def team_id_from_jwt(token):
    import base64

    p = token.split(".")[1]
    p += "=" * (-len(p) % 4)
    return json.loads(base64.urlsafe_b64decode(p))["id"]


def cmp_scores(a, b):
    """Lexicographic c1,c2,c3. Returns +1 (a wins), -1 (b wins), 0."""
    for k in ("c1", "c2", "c3"):
        if a[k] != b[k]:
            return 1 if a[k] > b[k] else -1
    return 0


def extract_score(detail, tid):
    d = detail.get(tid, {})
    return {
        "c1": d.get("distinct_types", 0),
        "c2": d.get("cumulative_daily_types", 0),
        "c3": d.get("total_servings", 0),
    }


def watch_and_play(env, gid, tokens, run_dir, poll=10):
    """Park on gid until it ACTIVATES, play both engines, wait for finish.
    Games may sit inactive for hours — this blocks through all of it.
    Returns (result JSON, tid_ours, tid_p37, played_flag)."""
    base = env["HEXUDON_API_BASE"]
    ours_tok, p37_tok = tokens
    tid_ours = team_id_from_jwt(ours_tok)
    tid_p37 = team_id_from_jwt(p37_tok)
    state_path = os.path.join(run_dir, "state_snapshots")
    os.makedirs(state_path, exist_ok=True)

    launched = False
    waited_for_start = False
    while True:
        st, s = api(
            base, ours_tok, f"/api/game/state?game_id={urllib.parse.quote(gid)}"
        )
        if st != 200:
            print(f"[watch] state error {st}: {s}", flush=True)
            time.sleep(poll)
            continue
        status = s.get("status")
        if status == "finished":
            print("[watch] match finished", flush=True)
            break
        # LAUNCH AT SELECTING_AGENTS — the kind window closes SECONDS after
        # match activation on the shared server (58 teams; missed_selection
        # on every join so far). selectAgents -> engine boots & POSTs kinds
        # while the window is still open; in_progress is already too late.
        if not launched and status in ("selecting_agents", "in_progress"):
            print(
                f"[watch] {status.upper()} day={s.get('day')} — launching engines NOW",
                flush=True,
            )
            launched = True
            waited_for_start = True
            _launch_engines(env, gid, tokens, run_dir)
        elif not waited_for_start and not launched:
            if int(time.time()) % 300 < poll:  # heartbeat every ~5 min
                print(f"[watch] waiting for activation (status={status})", flush=True)
        # fast poll around activation: kind window is gone in seconds
        time.sleep(2 if status in ("selecting_agents", "waiting") else poll)

    # result may lag the "finished" flip by a few seconds (observed: empty
    # detail right after finish -> phantom 0-0). Retry until our team appears.
    res = {}
    for _ in range(12):
        _, res = api(
            base, ours_tok, f"/api/game/result?game_id={urllib.parse.quote(gid)}"
        )
        det = res.get("detail") or {}
        if str(tid_ours) in det or tid_ours in det:
            break
        time.sleep(10)
    if not res.get("detail"):
        _, res = api(
            base,
            ours_tok,
            f"/api/game/practice/score?game_id={urllib.parse.quote(gid)}",
        )
    return res, tid_ours, tid_p37, launched


def _launch_engines(env, gid, tokens, run_dir):
    ours_tok, p37_tok = tokens
    # TAU_KINDS=1: proven verdict (all-patrol when fuel non-binding AND every
    # single day's peak steps fit in F; else bridge falls back A-1 patrol+tanker)
    our_env = {
        **os.environ,
        **env,
        "HEXUDON_TOKEN": ours_tok,
        "HEXUDON_GAME_ID": gid,
        "TAU_KINDS": "1",
    }
    # ours: supervised REST client
    our_log = open(os.path.join(run_dir, "ours_runner.log"), "w")
    subprocess.Popen(
        ["bash", os.path.join(HERE, "watch_run.sh"), gid],
        env=our_env,
        stdout=our_log,
        stderr=subprocess.STDOUT,
    )
    # P37: official client behind the proxy, fronted by the other token.
    # Unique proxy port per run dir: parallel matches must not share a port.
    port = 8099 + (zlib.crc32(run_dir.encode()) % 400)
    p37_env = {
        **os.environ,
        **env,
        "PROXY_TOKEN": p37_tok,
        "PROXY_PORT": str(port),
        "PROXY_START_IN_S": "5",
    }
    p37_log = open(os.path.join(run_dir, "p37_runner.log"), "w")
    subprocess.Popen(
        ["bash", os.path.join(HERE, "run_proton37_docker.sh"), gid, str(port)],
        env=p37_env,
        stdout=p37_log,
        stderr=subprocess.STDOUT,
    )


def gather_forensics(env, gid, tokens, run_dir, verdict_txt):
    """Download replay + write a self-contained loss report for the agent."""
    base = env["HEXUDON_API_BASE"]
    ours_tok, _ = tokens
    _, replay = api(
        base, ours_tok, f"/api/game/replay?game_id={urllib.parse.quote(gid)}"
    )
    json.dump(replay, open(os.path.join(run_dir, "replay.json"), "w"), indent=1)

    # PLAN-vs-SERVED reconciliation: parse '[SA] result: E,C,P' lines from the
    # runner log and pair them with per-day servings credited by the server.
    # This is THE learning signal: a large gap means our submit timing or
    # sim semantics diverge from the server (see h2h ca4f5676 days 8/9).
    plan_vs_served = []
    try:
        log = open(os.path.join(run_dir, "ours_runner.log")).read()
        import re

        sa = {}
        for m in re.finditer(r"day (\d+) SA result: (\d+),(\d+),(\d+)\(v\d\)", log):
            sa[int(m.group(1))] = int(m.group(4))
        days = replay.get("days") or []
        served = {}
        for day in days:
            for t in day.get("teams", []):
                if t.get("team_id") == "82":
                    served[day.get("day")] = t.get("servings")
        for d in sorted(sa):
            plan_vs_served.append(
                {
                    "day": d,
                    "sa_planned_portions": sa[d],
                    "server_credited": served.get(d),
                }
            )
    except Exception as e:
        plan_vs_served = [{"error": str(e)}]

    # copy proxy logs INTO the run dir: anything left in /tmp is unreadable
    # by the spawned agent (opencode auto-rejects external_directory) and
    # ABORTS its session the moment it tries.
    import glob, shutil

    proxy_copy = []
    for p in glob.glob("/tmp/proxy_*.log") + glob.glob("/tmp/proxy_reject_*.json"):
        dst = os.path.join(run_dir, os.path.basename(p))
        try:
            shutil.copy(p, dst)
            proxy_copy.append(dst)
        except Exception:
            pass
    report = {
        "verdict": verdict_txt,
        "game_id": gid,
        "artifacts": {
            "replay": os.path.join(run_dir, "replay.json"),
            "ours_runner_log": os.path.join(run_dir, "ours_runner.log"),
            "p37_runner_log": os.path.join(run_dir, "p37_runner.log"),
            "proxy_logs": proxy_copy,
            "state_snapshots": os.path.join(run_dir, "state_snapshots"),
            "solver_source": [
                "src/main.cpp",
                "src/solver/solvers.hpp",
                "scripts/ours_client.py",
            ],
            "ledger": "scripts/test_game_ids.txt",
        },
        "plan_vs_served": plan_vs_served,
        "known_semantics": [
            "server freezes team state on plan reject; resubmit same day is legal (revision bumps)",
            "refill credited at patrol move-DEPARTURE step; PATROL_IDLE standing refill exists",
            "terrain arrives numeric from bridge; F_max is per-match fuelLimits",
            "kind window closes when all teams submitted; all-patrol needs peak-day tau gate",
        ],
        "replay_reading_guide": {
            "structure": "replay.json: days[] -> teams[] (ALL 58 teams, keyed team_id) -> kinds[], frames[] (per-day end snapshot: agent cells, fuel, servings, types)",
            "how_to_use": (
                "1) Compare our team_id entry vs the rank-#1 team and P37: kinds chosen, "
                "per-day servings/types growth, agent cells (which spots they harvested). "
                "2) If a rival beats us on c2/c3 with the SAME board, study their kinds mix and "
                "day-end positions per day to infer their route strategy. "
                "3) More detail available live via GET /api/game/actions?game_id=<gid> "
                "(submitted plans per day) and GET /api/game/day?game_id=<gid> — "
                "use scripts/probe.py patterns, Authorization: Bearer <HEXUDON_TOKEN from .env>."
            ),
        },
    }
    path = os.path.join(run_dir, "loss_report.json")
    json.dump(report, open(path, "w"), indent=1)
    return path


def call_llm(report_path, run_dir, llm_lock=None, session_store=None):
    prompt = f"""We just played a Hexagon Udon match against proton37 (P37) and did NOT finish rank #1. Full forensics are in {report_path} — read it first. Also read AGENTS.md at the repo root — it is the operating manual with proven server semantics, fixes that must never regress, and process rules. NOTE: replay.json may be a mid-match-reset artifact (0 scores) — if so, diagnose why the server reset us (plan rejects are the usual cause; check ours_runner.log and state_snapshots) instead of chasing chains.

You may have diagnosed previous lost matches in this same session — recall what you found and fixed before starting.

Do a full diagnose-improve cycle:
1. Read the loss report and every artifact it points to (replay, ours_runner.log, p37_runner.log, state snapshots, ledger scripts/test_game_ids.txt).
2. Find the ROOT CAUSE of not being #1 (plan rejects, kinds mis-selection, fuel starvation, fewer chains — compare our actions against P37's and the top-ranked team's in the replay).
3. Improve the solver (src/, scripts/ours_client.py). Prefer surgical fixes; do not regress committed fixes (numeric terrain parse, F_max parse, departure-step refill, TAU_KINDS peak-day gate, urgency sort, LATECAP=12, trim-shrink). NEVER revert a fix without paired local-H2H evidence (scripts/paired_ab.py).
4. Verify: rebuild (cmake --build build-cmake -j), run ctest; then a quick local H2H sanity check with scripts/local50_driver.py on 2-3 configs (e.g. cfg_00, cfg_12) — never trust a single run (P37 variance ±40-260 chains).
5. Append the verdict to scripts/test_game_ids.txt (the ledger).

DO NOT commit, DO NOT push — leave all changes in the worktree; the human reviews and commits. Work log dir: {run_dir} (inside the repo).
CONSTRAINT: NEVER access paths outside the repo root — /tmp is permission-blocked and will ABORT your session. All evidence you need is inside {run_dir} and the repo."""
    print("[llm] invoking opencode run ...", flush=True)
    log = open(os.path.join(run_dir, "llm_session.log"), "w")
    # SERIALIZED: two parallel matches losing near-simultaneously would spawn
    # two opencode agents editing the SAME worktree — builds and commits
    # collide. One LLM diagnose-fix cycle at a time.
    if llm_lock is not None:
        llm_lock.acquire()
        print("[llm] lock acquired — starting session", flush=True)
    try:
        cmd = ["opencode", "run"]
        # PERSISTENT SESSION: continue the same diagnose thread across lost
        # matches so the agent recalls previous diagnoses and fixes.
        sid = (session_store or {}).get("session_id")
        if sid:
            cmd += ["--session", sid]
        r = subprocess.run(
            cmd + [prompt],
            cwd=ROOT,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
        if session_store is not None and r.returncode == 0 and sid is None:
            # first successful run created the session — adopt it
            ids = subprocess.run(
                ["opencode", "session", "list"],
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            # newest session is ours (we hold the lock, nothing else spawns)
            for ln in reversed(ids.stdout.splitlines()):
                if ln.strip():
                    session_store["session_id"] = ln.strip().split()[0]
                    break
    finally:
        if llm_lock is not None:
            llm_lock.release()
    print(f"[llm] opencode exited {r.returncode}", flush=True)
    return r.returncode


def current_game_ids(env, extra_ids):
    """Server has NO list-games endpoint (checked OpenAPI: /api/game/init is
    admin-only creation; teams access games strictly by known id). Discovery =
    scripts/game_ids.txt + .env HEXUDON_GAME_ID (re-read each round) +
    any ids passed on the command line."""
    ids = []
    gids_file = os.path.join(HERE, "game_ids.txt")
    if os.path.exists(gids_file):
        for line in open(gids_file):
            x = line.strip().strip('",')
            if x and x not in ids:
                ids.append(x)
    g = env.get("HEXUDON_GAME_ID")
    if g and g not in ids:
        ids.append(g)
    for x in extra_ids:
        if x not in ids:
            ids.append(x)
    return ids


def game_is_fresh(s):
    """Joinable from scratch: not finished, and we can still pick agent kinds
    (selection window not closed = match hasn't scored any day yet)."""
    if s.get("status") == "finished":
        return False
    # day > 0 (or no selection_deadline but days already played) => too late
    if s.get("status") == "in_progress":
        return int(s.get("day", 0)) == 0
    return True  # waiting / pre-start


def game_was_reset(s):
    """A played game becomes eligible AGAIN only if an admin reset it to the
    start: back at the kind-selection window before day 0."""
    return (
        s.get("status") in ("selecting_agents", "waiting")
        and int(s.get("day", -1) or -1) < 0
    )


def pick_active_game(env, ours_tok, ids):
    """First id we can play FROM THE START (kind selection still open).
    Late matches (already in-progress past day 0) are skipped entirely —
    joining mid-match locks us into kinds we didn't choose."""
    base = env["HEXUDON_API_BASE"]
    for gid in ids:
        st, s = api(
            base, ours_tok, f"/api/game/state?game_id={urllib.parse.quote(gid)}"
        )
        if st == 200 and game_is_fresh(s):
            return gid
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "game_id",
        nargs="*",
        default=[],
        help="extra game ids to watch (in addition to HEXUDON_GAME_ID in .env)",
    )
    ap.add_argument(
        "--wins",
        type=int,
        default=3,
        help="consecutive wins required to declare victory",
    )
    ap.add_argument("--max-rounds", type=int, default=50)
    ap.add_argument(
        "--parallel",
        type=int,
        default=2,
        help="max games watched concurrently (user cap: 2)",
    )
    ap.add_argument(
        "--no-llm", action="store_true", help="don't invoke opencode on loss"
    )
    args = ap.parse_args()

    env = load_env()
    extra_ids = list(args.game_id)
    ours_tok = env["HEXUDON_TOKEN"]
    p37_tok = env.get("P37_TOKEN")
    if not p37_tok:
        sys.exit("no second token in .env (need '# HEXUDON_TOKEN=' line for P37)")
    tokens = (ours_tok, p37_tok)
    print(
        f"scanning for fresh games | ours_team={team_id_from_jwt(ours_tok)} p37_team={team_id_from_jwt(p37_tok)}"
    )

    run_root = os.path.join(
        ROOT, ".battle_runs"
    )  # INSIDE repo: opencode (spawned agent) can read it
    os.makedirs(run_root, exist_ok=True)

    state = {"wins_streak": 0, "victorious": False}
    llm_lock = threading.Lock()  # one opencode session at a time
    lock = threading.Lock()
    busy = set()  # gids currently watched by a thread

    # PERSISTENT played-games ledger: gid -> last verdict (WIN/LOSS/TIE).
    # A gid with a real verdict is DONE until an admin resets it, which we
    # detect as status flipping back to selecting_agents/waiting with day -1.
    played_path = os.path.join(run_root, "played_games.json")
    played = {}
    if os.path.exists(played_path):
        try:
            played = json.load(open(played_path))
        except Exception:
            played = {}

    def save_played():
        json.dump(played, open(played_path, "w"), indent=1)

    def judge_one(env, gid, rnd):
        run_dir = os.path.join(
            run_root, f"g_{gid[:8]}_{int(time.time())}_{rnd}"
        )  # per-game dir: never mixes artifacts across matches
        os.makedirs(run_dir, exist_ok=True)
        print(f"=== ROUND {rnd}: watching {gid} ===", flush=True)
        try:
            res, tid_ours, tid_p37, played = watch_and_play(env, gid, tokens, run_dir)
        finally:
            with lock:
                busy.discard(gid)
        if not played:
            print(f"[watch] {gid} finished without playing; skipping", flush=True)
            return
        ranking = res.get("ranking") or []
        detail = res.get("detail") or {}
        if not detail or not ranking:
            print(f"[result] unparsable result: {json.dumps(res)[:400]}", flush=True)
            return
        so, sp = extract_score(detail, tid_ours), extract_score(detail, tid_p37)
        # mid-match reset by admin makes the result a phantom: scores frozen
        # at 0 or partial. Don't judge it, but STILL investigate — a reset
        # mid-match often means OUR engine crashed or mass-rejected plans.
        if so == {"c1": 0, "c2": 0, "c3": 0} or sp == {"c1": 0, "c2": 0, "c3": 0}:
            print(
                f"[result] VOID (zero score — likely mid-match reset): {gid}",
                flush=True,
            )
            with lock:
                state["wins_streak"] = 0
                report_txt = {
                    "verdict": "VOID",
                    "ours": so,
                    "p37": sp,
                    "ranking": ranking,
                    "game_id": gid,
                    "note": "match was reset/ended early — zero scores. Find out WHY: read ours_runner.log for RESET DETECTED / plan rejects; the server freezes a team that submits invalid plans.",
                }
                report = gather_forensics(env, gid, tokens, run_dir, report_txt)
                if not args.no_llm:
                    call_llm(report, run_dir, llm_lock)
            return
        v = cmp_scores(so, sp)
        verdict = "WIN" if v > 0 else "LOSS" if v < 0 else "TIE"
        # VICTORY BAR: rank #1 on the server (any team), not merely beating P37.
        rank_pos = (
            ranking.index(str(tid_ours)) + 1 if str(tid_ours) in ranking else None
        )
        print(
            f"[result] {verdict}  ours {so} vs p37 {sp}  our_rank=#{rank_pos} of {len(ranking)}",
            flush=True,
        )
        report_txt = {
            "verdict": verdict,
            "ours": so,
            "p37": sp,
            "our_rank": rank_pos,
            "n_teams": len(ranking),
            "top_team_scores": {
                t: extract_score(detail, t) for t in ranking[:5] if t in detail
            },
            "ranking": ranking,
            "game_id": gid,
        }
        with lock:
            played[gid] = verdict  # real verdict: gid is DONE until reset
            save_played()
            if rank_pos == 1:
                state["wins_streak"] += 1
                if state["wins_streak"] >= args.wins:
                    state["victorious"] = True
            else:
                # not #1 (lost to P37, tied, or beaten by a third team):
                # feed EVERY such match to the LLM for diagnosis
                state["wins_streak"] = 0
                report = gather_forensics(env, gid, tokens, run_dir, report_txt)
                if not args.no_llm:
                    call_llm(report, run_dir, llm_lock)

    rnd = 0
    while rnd < args.max_rounds:
        if state["victorious"]:
            print(f"=== VICTORY: {args.wins} consecutive wins ===")
            return 0
        env = load_env()  # re-read .env: admins publish new ids here
        cands = [g for g in current_game_ids(env, extra_ids) if g not in busy]
        # PRIORITY: never-played gids first, then played-but-admin-reset ones
        never = [g for g in cands if g not in played]
        replayable = [g for g in cands if g in played]
        ordered = never + replayable
        free_slots = args.parallel - len(busy)
        started = []
        for gid in ordered[: max(0, free_slots)]:
            st, s = api(
                env["HEXUDON_API_BASE"],
                ours_tok,
                f"/api/game/state?game_id={urllib.parse.quote(gid)}",
            )
            if st != 200 or not game_is_fresh(s):
                continue
            if gid in played and not game_was_reset(s):
                # we already have a verdict for this game and the server has
                # NOT reset it back to the selection window — wait, don't join
                continue
            busy.add(gid)
            started.append(gid)
            threading.Thread(
                target=judge_one, args=(env, gid, rnd), daemon=True
            ).start()
            rnd += 1
        if not started:
            print(
                f"[loop] watching {len(busy)} game(s); rescanning in 20s ...",
                flush=True,
            )
            time.sleep(20)
        else:
            time.sleep(5)  # give freshly started threads a beat before rescanning
    # wait for remaining watchers
    while len(busy) and not state["victorious"]:
        time.sleep(10)
    return 1


if __name__ == "__main__":
    main()
