#!/usr/bin/env bash
# Run the ARCHIVE asahikawa solver DIRECTLY against a hexudon live/practice
# game, with a custom per-day time limit (their 120s/30s-budget pipeline
# shrunk to the game's real day window).
#
# Bridge: asahikawa speaks the OFFICIAL protocol (GET /setting, GET /,
# POST /, POST /agent, header Procon-Token) -> scripts/proxy_adapter.py
# translates to hexudon REST (/api/game/*, Bearer). The adapter synthesizes
# a rolling per-day endsAt so the opponent budgets itself correctly.
#
# Usage:
#   ./run_asahikawa.sh <game_id> [port] [day_seconds]
#     port         adapter port (default 8098)
#     day_seconds  per-day window advertised to asahikawa (default: read
#                  from the board's daySeconds; live games ~45s)
#
# Env: HEXUDON_TOKEN (opponent-team token, default .env) — practice game
# ids must be team-suffixed ("<uuid>:<team>") for the practice endpoints.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
GAME_ID="${1:?usage: run_asahikawa.sh <game_id> [port] [day_seconds]}"
PORT="${2:-8098}"
ASA="$HERE/Archive/procon2026_asahikawa/build_asa/solver"

[ -x "$ASA" ] || { echo "missing asahikawa binary at $ASA"; exit 1; }

# day window from the real board (falls back to 45)
HERE_ABS="$(cd "$HERE" && pwd)"
DAY_SEC="${3:-$(python3 - "$GAME_ID" "$HERE_ABS/.env" <<'PY'
import json, sys, urllib.request
gid, envf = sys.argv[1], sys.argv[2]
tok = ""
for line in open(envf):
    if line.startswith("HEXUDON_TOKEN="):
        tok = line.strip().split("=", 1)[1]
req = urllib.request.Request(
    "https://hexudon.hairbui76.id.vn/api/game/board?game_id=" + gid,
    headers={"Authorization": "Bearer " + tok, "User-Agent": "curl/8.4.0"})
try:
    d = json.load(urllib.request.urlopen(req, timeout=10))
    ds = d.get("daySeconds") or [45]
    print(int(ds[0]))
except Exception:
    print(45)
PY
)}"
# TRUE agent count: the board API never discloses it, and the proxy's
# map-size heuristic lies (32x32 games run 4 or 7 agents). Probe the
# server's own validation ("expected N agent types") with a sacrificial
# empty POST and feed the answer to the proxy via N_AGENTS.
if [ -z "${N_AGENTS:-}" ]; then
  N_AGENTS=$(python3 - "$GAME_ID" "$HERE_ABS/.env" <<'PY'
import json, sys, urllib.request, urllib.error
gid, envf = sys.argv[1], sys.argv[2]
tok = ""
for line in open(envf):
    if line.startswith("HEXUDON_TOKEN="):
        tok = line.strip().split("=", 1)[1]
hdrs = {"Authorization": "Bearer " + tok,
        "Content-Type": "application/json", "User-Agent": "curl/8.4.0"}
# primary probe: sacrificial empty POST -> "expected N agent types"
try:
    req = urllib.request.Request(
        "https://hexudon.hairbui76.id.vn/api/game/agent-types",
        data=json.dumps({"game_id": gid, "types": []}).encode(),
        method="POST", headers=hdrs)
    with urllib.request.urlopen(req, timeout=10) as r:
        pass
    raise RuntimeError("unexpected-ok")
except urllib.error.HTTPError as e:
    msg = e.read().decode()[:200]
    try:
        print(int(json.loads(msg)["detail"].split("expected")[1].split()[0])); sys.exit(0)
    except Exception:
        pass
except Exception:
    pass
# fallback: mid-game / selection CLOSED -> /state carries every team's agents
try:
    req2 = urllib.request.Request(
        "https://hexudon.hairbui76.id.vn/api/game/state?game_id=" + gid,
        headers=hdrs)
    d = json.load(urllib.request.urlopen(req2, timeout=10))
    teams = d.get("teams") or {}
    import os as _os
    _me = _os.environ.get("HEXUDON_TEAM_ID")
    _pref = [t for t in (_me, "81", "82") if t]
    for tid in _pref:
        ags = (teams.get(tid) or {}).get("agents") or []
        if ags:
            print(len(ags)); sys.exit(0)
    any_team = next(iter(teams.values()), {})
    ags = any_team.get("agents") or []
    print(len(ags) if ags else "")
except Exception:
    print("")
PY
)
  export N_AGENTS
fi
echo "=== asahikawa bridge: game=$GAME_ID port=$PORT day=${DAY_SEC}s agents=${N_AGENTS:-(unknown)} ==="

# asahikawa budget knobs scaled to the day window: terminal select ~40%,
# LNS ~17% — their fixed costs (kinds eval + DBS playout, ~8-20s observed)
# don't obey these knobs, so leave room for them too.
LNS_MS=$(( DAY_SEC * 1000 / 6 ))
TERM_MS=$(( DAY_SEC * 1000 * 2 / 5 ))
mkdir -p /tmp/asa_runs /tmp/asa_runs

# 1) adapter (background, killed on exit)
python3 "$HERE/scripts/proxy_adapter.py" "$GAME_ID" "$PORT" &
PROXY_PID=$!
# wait until the adapter actually LISTENS (measured ~200ms, but cold python
# starts can exceed 1s). Solvers launched before the socket existed crashed
# instantly (visible as '[1] segmentation fault' on the script) because we
# ran them with --setting-wait-s 0 — no retry budget.
for _ in $(seq 1 50); do
  nc -z 127.0.0.1 "$PORT" 2>/dev/null && break
  sleep 0.1
done
# Kill BOTH on exit, and DIE with the solver: plain `kill $PROXY_PID` in the
# trap fired when the OUTER script got a signal (Ctrl-C/SIGTERM/HUP) while
# the solver was still computing — the proxy died mid-request, the solver's
# next poll hung, and matches stalled at day 2 with CPU still allocated.
# `set -m` puts the solver in its own process group; the negative PIDs kill
# the whole tree, and we never orphan either side.
set -m
trap 'kill $PROXY_PID 2>/dev/null; kill -- -$ASA_PGID 2>/dev/null' EXIT INT TERM HUP
ASA_OUT="/tmp/asa_runs/${GAME_ID//:/_}-$(date +%s)"
printf '%s' "$ASA_OUT" > "/tmp/asa_last_dir_${GAME_ID//:/_}"
"$ASA" \
  --host 127.0.0.1 --port "$PORT" \
  --setting-wait-s 5 \
  --token dummy \
  --lns-budget-ms "$LNS_MS" \
  --terminal-budget-ms "$TERM_MS" \
  --out-dir "$ASA_OUT" \
  > "/tmp/asa_${GAME_ID//:/_}.log" 2>&1 &
ASA_PGID=$!
wait "$ASA_PGID"

# ---- post-run report straight to the terminal (nothing to copy) ----
echo ""
echo "=================== RUN FINISHED ==================="
echo "run dir   : $ASA_OUT"
echo "full log  : /tmp/asa_${GAME_ID//:/_}.log"
echo "--- server result (submitted teams) ---"
python3 - "$GAME_ID" "$HERE_ABS/.env" <<'PY'
import json, sys, urllib.request
gid, envf = sys.argv[1], sys.argv[2]
tok = ""
for line in open(envf):
    if line.startswith("HEXUDON_TOKEN="):
        tok = line.strip().split("=", 1)[1]
req = urllib.request.Request(
    "https://hexudon.hairbui76.id.vn/api/game/result?game_id=" + gid,
    headers={"Authorization": "Bearer " + tok, "User-Agent": "curl/8.4.0"})
try:
    d = json.load(urllib.request.urlopen(req, timeout=10))
    det = d.get("detail", {})
    rk = d.get("ranking", [])
    active = [t for t in rk
              if (det.get(t, {}).get("days_submitted") or 0) > 0
              or (det.get(t, {}).get("total_servings") or 0) > 0]
    if not active:
        print("(no submitted teams recorded — game may still be running or was reset)")
    print("=== RESULT ===")
    for i, t in enumerate(active):
        x = det.get(t, {})
        print(f"RANK: #{i+1} / {len(rk)}  (team {t})")
        print(f"types      = {x.get('distinct_types')}")
        print(f"dailyTypes = {x.get('cumulative_daily_types')}")
        print(f"servings   = {x.get('total_servings')}")
        print(f"respTime   = {x.get('cumulative_response_time')}")
        print(f"missedSel  = {x.get('missed_selection')}")
        print(f"submits    = {x.get('days_submitted')}")
    print(f"active teams: {len(active)} / {len(rk)}")
except Exception as e:
    print(f"(result unavailable: {e})")
PY
echo "--- solver summary ---"
grep '\[SUMMARY\]' "/tmp/asa_${GAME_ID//:/_}.log" | tail -1 || echo "(no summary line — solver may have died early)"
echo "===================================================="
