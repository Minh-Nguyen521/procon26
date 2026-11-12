#!/usr/bin/env bash
# Play one practice game on the hexudon server with the c_staged engine
# (Archive/procon2026-competition-system) via proxy_adapter.
# Usage: run_cstaged_live.sh [game_id] [budget_seconds]
#   game_id defaults to HEXUDON_GAME_ID from .env
#   budget_seconds (CS_BUDGET_PER_DAY) defaults to 55
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
set -a; source "$HERE/.env"; set +a

GAME_ID="${1:-$HEXUDON_GAME_ID}"
BUDGET="${2:-55}"
ENGINE="/tmp/cstaged_build/c_staged_competition"
CLIENT="$HERE/Archive/procon2026-competition-system/competition/c_staged/official/match_client.py"
RUN_DIR="${CS_RUN_DIR:-/tmp/cstaged_live_run}"

if [ ! -x "$ENGINE" ]; then
  echo "engine missing: $ENGINE (build via /tmp/cstaged_build cmake)" >&2
  exit 1
fi

echo "== reset practice game $GAME_ID"
curl -s -X POST "$HEXUDON_API_BASE/api/game/practice/reset" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" -H "Content-Type: application/json" \
  -d "{\"game_id\":\"$GAME_ID\"}"
echo

echo "== (re)start proxy on :8099"
pkill -9 -f proxy_adapter 2>/dev/null || true
for _ in $(seq 1 10); do
  lsof -nP -iTCP:8099 -sTCP:LISTEN | grep -q LISTEN || break
  sleep 1
done
# PROXY_NO_STEPS: c_staged rejects extra fields in day payload.
# PROXY_SYNTH_ENDS_S: practice venue is submit-paced (no real wall clock);
# give each poll day a stable 70s epoch deadline.
PROXY_NO_STEPS=1 PROXY_SYNTH_ENDS_S=70 \
  python3 "$HERE/scripts/proxy_adapter.py" "$GAME_ID" > /tmp/proxy.log 2>&1 &
PROXY_PID=$!
trap 'kill $PROXY_PID 2>/dev/null' EXIT
sleep 1
head -1 /tmp/proxy.log

echo "== run c_staged match client (solver-first, submit-paced)"
rm -rf "$RUN_DIR"
export PROCON_TOKEN="$HEXUDON_TOKEN"
# CS_HTTP_TIMEOUT_S: upstream hexudon occasionally takes >1.5s; the stock
# 1.5s LAN timeout turns slow polls into ambiguous POST states.
export CS_HTTP_TIMEOUT_S="${CS_HTTP_TIMEOUT_S:-8}"
# CS_SUBMIT_PACED: skip the preemptive no-op fallback that would burn each
# practice day before the solver finishes.
CS_SUBMIT_PACED=1 python3 "$CLIENT" \
  --base-url http://localhost:8099 \
  --engine "$ENGINE" \
  --run-dir "$RUN_DIR" \
  --supply-count 1 &
CLIENT_PID=$!
wait "$CLIENT_PID"

echo "== server result"
curl -s "$HEXUDON_API_BASE/api/game/result?game_id=$GAME_ID" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" | python3 -m json.tool
