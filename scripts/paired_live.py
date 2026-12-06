#!/usr/bin/env python3
"""paired_live.py — live-server paired A/B with ABBA alternation, sequential
stopping, resume-safe state. Mirrors paired_ab.py decision semantics.

Usage:
  paired_live.py VAR=v ... --vs VAR=v ... --boards g1,g2,... --quartets 4
      [--alpha .05] [--max-pairs-per-board 30]

Arms are env dicts layered on the production binary (scripts/run_match.sh
env inheritance). State: scripts/paired_live_state.jsonl (resume-safe).
"""

import argparse, json, os, random, subprocess, sys, time, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
STATE = os.path.join(ROOT, "scripts", "paired_live_state.jsonl")
LEDGER = os.path.join(ROOT, "scripts", "test_game_ids.txt")


def env_from(path):
    d = {}
    for line in open(path):
        line = line.strip()
        if line and not line.startswith("#") and "=" in line:
            k, v = line.split("=", 1)
            d[k.strip()] = v.strip()
    return d


def api(env, path, method="GET", body=None, timeout=15):
    req = urllib.request.Request(
        env["HEXUDON_API_BASE"].rstrip("/") + path,
        headers={
            "Authorization": "Bearer " + env["HEXUDON_TOKEN"],
            "User-Agent": "curl/8.4.0",
        },
        method=method,
        data=json.dumps(body).encode() if body else None,
    )
    req.add_header("Content-Type", "application/json")
    with urllib.request.urlopen(req, timeout=timeout) as r:
        return json.loads(r.read().decode())


def fetch_result(env, gid):
    for _ in range(10):
        try:
            d = api(env, f"/api/game/result?game_id={gid}")["detail"]
            me = [v for k, v in d.items()][0]
            if me.get("days_submitted", 0) >= 50:
                return me
        except Exception:
            pass
        time.sleep(10)
    return None


def run_one(env, gid, arm, tag):
    """Reset + run the engine once; returns (c1,c2,c3) or None on fault."""
    full = {**os.environ, **env, **arm, "HEXUDON_GAME_ID": gid}
    api(env, "/api/game/practice/reset", "POST", {"game_id": gid})
    t0 = time.time()
    proc = subprocess.run(
        ["bash", os.path.join(HERE, "run_match.sh"), gid],
        env=full,
        cwd=ROOT,
        capture_output=True,
        timeout=900,
    )
    took = time.time() - t0
    res = fetch_result(env, gid)
    if res is None or res.get("distinct_types", 0) == 0 or res.get("missed_selection"):
        return None, took
    return (
        res["distinct_types"],
        res["cumulative_daily_types"],
        res["total_servings"],
    ), took


def load_state():
    rows = []
    if os.path.exists(STATE):
        for line in open(STATE):
            line = line.strip()
            if line:
                rows.append(json.loads(line))
    return rows


def append_state(row):
    with open(STATE, "a") as f:
        f.write(json.dumps(row) + "\n")


def wilcoxon_p(diffs):
    import math

    d = sorted(x for x in diffs if x != 0)
    n = len(d)
    if n < 5:
        return 1.0
    ranks = {}
    sd = sum(abs(x) for x in d)
    # normal approximation
    w_plus = sum((i + 1) for i, x in enumerate(sorted(d)) if x > 0)
    mu = n * (n + 1) / 4
    sigma = math.sqrt(n * (n + 1) * (2 * n + 1) / 24)
    z = (w_plus - mu) / sigma if sigma else 0
    return 2 * (1 - 0.5 * (1 + math.erf(abs(z) / math.sqrt(2))))


def sprt_llr(w, l, p1):
    import math

    if w == l == 0:
        return 0.0
    p0 = 0.5
    a = math.log(p1 / p0) if p1 > p0 else 0
    b = math.log((1 - p1) / (1 - p0)) if p1 < 1 else 0
    return w * a + l * b


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--vs", action="append", default=[], help="B arm VAR=v (repeat)")
    ap.add_argument("arm_a", nargs="*", help="A arm VAR=v")
    ap.add_argument("--boards", required=True)
    ap.add_argument("--quartets", type=int, default=4)
    ap.add_argument("--alpha", type=float, default=0.05)
    ap.add_argument("--p1", type=float, default=0.65)
    ap.add_argument("--label", default="")
    ap.add_argument(
        "--env-file", default=None, help="alternate env file (e.g. second team token)"
    )
    ap.add_argument(
        "--parallel-boards",
        type=int,
        default=1,
        help="run N boards concurrently (each board's queue is "
        "sequential; boards never contend on the server "
        "since each board hosts exactly one active match)",
    )
    args = ap.parse_args()

    global STATE, LEDGER
    if args.env_file:
        STATE = STATE + "." + os.path.basename(args.env_file)
        LEDGER = LEDGER + "." + os.path.basename(args.env_file)
    base_env = env_from(
        os.path.join(ROOT, "scripts", args.env_file if args.env_file else ".env.h2h")
    )

    def parse_arm(items):
        d = {}
        for it in items:
            k, v = it.split("=", 1)
            d[k] = v
        return d

    arm_a = parse_arm(args.arm_a)
    arm_b = parse_arm(args.vs)
    boards = args.boards.split(",")
    label = args.label or "A:" + ",".join(f"{k}={v}" for k, v in arm_a.items())

    rng = random.Random(20261129)
    state = load_state()
    done_keys = {(r["board"], r["quartet"], r["arm"], r["label"]) for r in state}

    schedule = []
    for q in range(args.quartets):
        pat = ["A", "B", "B", "A"] if rng.random() < 0.5 else ["B", "A", "A", "B"]
        for arm in pat:
            schedule.append((rng.choice(boards), q, arm))

    def process(board, quartet, arm, label, arm_a, arm_b):
        """One run; returns state row dict or None."""
        for attempt in range(3):
            res, took = run_one(base_env, board, arm_a if arm == "A" else arm_b, label)
            if res is not None:
                break
            print(f"  fault, retry {attempt + 1}", flush=True)
        if res is None:
            print("  RUN FAULTED after retries — skipped", flush=True)
            return None
        return {
            "board": board,
            "quartet": quartet,
            "arm": arm,
            "c1": res[0],
            "c2": res[1],
            "c3": res[2],
            "ts": time.time(),
            "label": label,
        }

    def tally(state, board, label):
        """Pair up + sequential stop for one board. Returns (stop, n_pairs)."""
        byq = {}
        for r in state:
            if r["board"] == board and r["label"] == label:
                byq.setdefault(r["quartet"], {})[r["arm"]] = r
        diffs = []
        wl = [0, 0]
        for q, arms in sorted(byq.items()):
            if "A" in arms and "B" in arms:
                d = arms["A"]["c3"] - arms["B"]["c3"]
                diffs.append(d)
                if arms["A"]["c3"] > arms["B"]["c3"]:
                    wl[0] += 1
                elif arms["A"]["c3"] < arms["B"]["c3"]:
                    wl[1] += 1
        if len(diffs) >= 3:
            md = sum(diffs) / len(diffs)
            print(
                f"[{board[:8]}] n={len(diffs)} W{wl[0]}-L{wl[1]} mean={md:+.1f}",
                flush=True,
            )
            if (wl[0] == len(diffs)) or (wl[1] == len(diffs)):
                print(f"[{board[:8]}] sequential stop reached", flush=True)
                return True, len(diffs)
        return False, len(diffs)

    if args.parallel_boards > 1 and len(boards) > 1:
        # group schedule by board; each board's runs execute in its own
        # thread, boards run concurrently. State file appends are serialized
        # by a lock; done-keys checked under the same lock.
        import threading

        lock = threading.Lock()
        stopped_boards = set()

        def board_worker(board):
            for b, quartet, arm in schedule:
                if b != board:
                    continue
                with lock:
                    key = (board, quartet, arm, label)
                    if key in done_keys or board in stopped_boards:
                        continue
                print(
                    f"[pair-live] board={board[:8]} q={quartet} arm={arm}", flush=True
                )
                row = process(board, quartet, arm, label, arm_a, arm_b)
                with lock:
                    if row is not None:
                        append_state(row)
                        state.append(row)
                        done_keys.add((row["board"], row["quartet"], row["arm"], label))
                        print(
                            f"  c1={row['c1']} c2={row['c2']} c3={row['c3']}"
                            f" ({board[:8]})",
                            flush=True,
                        )
                    stop, _ = tally(state, board, label)
                    if stop:
                        stopped_boards.add(board)

        threads = [threading.Thread(target=board_worker, args=(b,)) for b in boards]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        print("[pair-live] all boards done", flush=True)
        return

    for board, quartet, arm in schedule:
        key = (board, quartet, arm, label)
        if key in done_keys:
            continue
        print(f"[pair-live] board={board[:8]} q={quartet} arm={arm}", flush=True)
        for attempt in range(3):
            res, took = run_one(base_env, board, arm_a if arm == "A" else arm_b, label)
            if res is not None:
                break
            print(f"  fault, retry {attempt + 1}", flush=True)
        if res is None:
            print("  RUN FAULTED after retries — skipped", flush=True)
            continue
        row = {
            "board": board,
            "quartet": quartet,
            "arm": arm,
            "c1": res[0],
            "c2": res[1],
            "c3": res[2],
            "ts": time.time(),
            "label": label,
        }
        append_state(row)
        state.append(row)
        done_keys.add(key)
        print(f"  c1={res[0]} c2={res[1]} c3={res[2]} ({took:.0f}s)", flush=True)

        # pair up + sequential stop
        byq = {}
        for r in state:
            if r["board"] == board and r["label"] == label:
                byq.setdefault(r["quartet"], {})[r["arm"]] = r
        diffs = []
        wl = [0, 0]
        for q, arms in sorted(byq.items()):
            if "A" in arms and "B" in arms:
                d = arms["A"]["c3"] - arms["B"]["c3"]
                diffs.append(d)
                if arms["A"]["c3"] > arms["B"]["c3"]:
                    wl[0] += 1
                elif arms["A"]["c3"] < arms["B"]["c3"]:
                    wl[1] += 1
        if len(diffs) >= 8:
            p = wilcoxon_p(diffs)
            llr = sprt_llr(wl[0], wl[1], args.p1)
            md = sum(diffs) / len(diffs)
            print(
                f"  [stop-check] n={len(diffs)} W{wl[0]}-L{wl[1]} "
                f"mean-dC3={md:+.1f} p={p:.3f} LLR={llr:+.2f}",
                flush=True,
            )
            if p < args.alpha and wl[0] > wl[1] and md > 0:
                verdict = "LAND-ON(A)"
            elif p < args.alpha and wl[1] > wl[0] and md < 0:
                verdict = "LAND-ON(B)"
            elif llr < -2.08:
                verdict = "WASH"
            else:
                continue
            print(f"\nVERDICT: {verdict} (n={len(diffs)}, p={p:.4f})", flush=True)
            with open(LEDGER, "a") as f:
                f.write(f"\n# LIVE-AB {time.strftime('%Y-%m-%d %H:%M')} {label}\n")
                f.write(
                    f"# board {board[:8]}: n={len(diffs)} W{wl[0]}-L{wl[1]} "
                    f"mean-dC3={md:+.1f} p={p:.4f}\n"
                )
                f.write(f"# VERDICT: {verdict}\n")
            return


if __name__ == "__main__":
    main()
