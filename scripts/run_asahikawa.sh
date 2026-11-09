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
import json, sys, urllib.request
gid, envf = sys.argv[1], sys.argv[2]
tok = ""
for line in open(envf):
    if line.startswith("HEXUDON_TOKEN="):
        tok = line.strip().split("=", 1)[1]
req = urllib.request.Request(
    "https://hexudon.hairbui76.id.vn/api/game/agent-types",
    data=json.dumps({"game_id": gid, "types": []}).encode(),
    method="POST",
    headers={"Authorization": "Bearer " + tok,
             "Content-Type": "application/json", "User-Agent": "curl/8.4.0"})
try:
    with urllib.request.urlopen(req, timeout=10) as r:
        pass
    print("")  # accepted?! means window closed and types ignored; count unknown
except urllib.error.HTTPError as e:
    msg = e.read().decode()[:200]
    try:
        print(int(json.loads(msg)["detail"].split("expected")[1].split()[0]))
    except Exception:
        print("")
PY
)
  export N_AGENTS
fi
echo "=== asahikawa bridge: game=$GAME_ID port=$PORT day=${DAY_SEC}s agents=${N_AGENTS:-(unknown)} ==="

# 1) adapter (background, killed on exit)
python3 "$HERE/scripts/proxy_adapter.py" "$GAME_ID" "$PORT" &
PROXY_PID=$!
trap 'kill $PROXY_PID 2>/dev/null || true' EXIT
sleep 1

# 2) asahikawa client, aimed at the adapter with its budget knobs tuned
#    for the shrunk window: terminal select 30s default -> ~40% of the day,
#    LNS budget likewise scaled.
LNS_MS=$(( DAY_SEC * 1000 / 6 ))
TERM_MS=$(( DAY_SEC * 1000 * 2 / 5 ))
mkdir -p /tmp/asa_runs
"$ASA" \
  --host 127.0.0.1 --port "$PORT" \
  --token dummy \
  --lns-budget-ms "$LNS_MS" \
  --terminal-budget-ms "$TERM_MS" \
  --out-dir "/tmp/asa_runs/${GAME_ID//:/_}-$(date +%s)" \
  2>&1 | tee "/tmp/asa_${GAME_ID//:/_}.log"
