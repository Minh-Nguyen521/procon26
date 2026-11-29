#!/usr/bin/env bash
# One-shot runner: solves one game end-to-end with the production binary,
# then prints the final score. Just set HEXUDON_GAME_ID (or edit .env).
# Usage:
#   ./run_match.sh <game_id>            # plays it, waits, prints score
#   ./run_match.sh                      # uses HEXUDON_GAME_ID from .env
# Works for practice games (auto-resets them first) and live games.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$HERE/build-cmake/hexudon_rest"
ENV_FILE="$HERE/.env"

# --- load .env ---
set -a; source "$ENV_FILE"; set +a

GAME_ID="${1:-${HEXUDON_GAME_ID:-}}"
# team id from JWT payload (works for any team/token; no hardcoding)
TEAM_ID=$(python3 -c "
import base64,json,re,sys
t=re.search(r'^HEXUDON_TOKEN=([\\w.-]+)', open('$ENV_FILE').read(), re.M).group(1)
p=t.split('.')[1]; p+='='*(-len(p)%4)
print(json.loads(base64.urlsafe_b64decode(p))['id'])")
export HEXUDON_TEAM_ID="$TEAM_ID"
echo "team: $TEAM_ID"
[ -z "$GAME_ID" ] && { echo "usage: $0 [game_id]  (or set HEXUDON_GAME_ID in .env)"; exit 1; }

# --- reset practice matches (live matches reject it; use that as the flag) ---
RESET_RESP=$(curl -s -X POST "$HEXUDON_API_BASE/api/game/practice/reset" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" -H "Content-Type: application/json" \
  -d "{\"game_id\":\"$GAME_ID\"}")
echo "$RESET_RESP" | head -c 200; echo
IS_PRACTICE=0
echo "$RESET_RESP" | grep -q '"not a practice game"' || IS_PRACTICE=1
export IS_PRACTICE

# --- per-day solve budget: the solver self-clamps to the real day window
# (anchor deadline + endBy(windowEnd) from the API clock), so no derivation
# here — HEX_DAILY_BUDGET_MS from .env stays a pure optional ceiling.

# --- FULL-MATCH ARCHIVE: tee everything (stdout [rest] lines, scores) into
# a VERSIONED run dir (git tag/commit + ts): every played match traces back
# to the engine source it ran.
VERSION="$(git -C "$HERE" describe --tags --always 2>/dev/null || git -C "$HERE" rev-parse --short HEAD)"
TS="$(date +%Y%m%d_%H%M%S)"
RUN_DIR="$HERE/.battle_runs/manual_v${VERSION}_${TS}_${GAME_ID%%-*}"
mkdir -p "$RUN_DIR"
echo "$VERSION" > "$RUN_DIR/VERSION"
exec > >(tee "$RUN_DIR/stdout.log") 2>&1
echo "=== run_match $GAME_ID | archive: $RUN_DIR ==="

# --- run the solver in the foreground ---
export HEXUDON_GAME_ID="$GAME_ID"
echo "=== playing $GAME_ID ==="
"$BIN" 2>&1

# --- wait until finished (max 15 min) ---
echo "=== waiting for match end ==="
for i in $(seq 1 90); do
  st=$(curl -s "https://hexudon.hairbui76.id.vn/api/game/state?game_id=$GAME_ID" \
       -H "Authorization: Bearer $HEXUDON_TOKEN" | \
       python3 -c "import json,sys;print(json.load(sys.stdin).get('status',''))" 2>/dev/null || echo "")
  [ "$st" = "finished" ] && break
  sleep 10
done

# --- print score (practice + live endpoints) ---
score_of() {  # $1 = url
  TEAM_ID="$TEAM_ID" curl -s "$1" -H "Authorization: Bearer $HEXUDON_TOKEN" | TEAM_ID="$TEAM_ID" python3 -c "
import json,sys
try:
    d=json.load(sys.stdin)
    if 'ranking' in d:
        det=d.get('detail',{}); rk=d['ranking']
        me=[t for t in det if t==str(TEAM_ID)]
        print('=== RESULT ===')
        if str(TEAM_ID) in rk:
            print('RANK: #%d / %d' % (rk.index(str(TEAM_ID))+1, len(rk)))
        if me:
            x=det[str(TEAM_ID)]
            print('types      =', x.get('distinct_types'))
            print('dailyTypes =', x.get('cumulative_daily_types'))
            print('servings   =', x.get('total_servings'))
            print('respTime   =', x.get('cumulative_response_time'))
            print('missedSel  =', x.get('missed_selection'))
            print('submits    =', x.get('days_submitted'))
        nz=[t for t in rk if det.get(t,{}).get('total_servings',0)>0 or det.get(t,{}).get('distinct_types',0)>0]
        print('active teams:', len(nz), '/', len(rk))
    else:
        print(d)
except Exception as e:
    print('(parse failed)', e)
" 2>/dev/null
}

# OUR score only (quiet): prints "rank c1 c2 c3 submits" — for humans who
# don't want 58 teams of zeros scrolled past.
score_of_me() {  # $1 = url
  TEAM_ID="$TEAM_ID" curl -s "$1" -H "Authorization: Bearer $HEXUDON_TOKEN" | TEAM_ID="$TEAM_ID" python3 -c "
import json,sys
try:
    d=json.load(sys.stdin)
    if 'ranking' in d:
        rk=d['ranking']; det=d.get('detail',{}); x=det.get(str(TEAM_ID),{})
        rank = rk.index(str(TEAM_ID))+1 if str(TEAM_ID) in rk else '?'
        print('rank=#%s/%d  c1=%s  c2=%s  c3=%s  submits=%s  missedSel=%s' % (
            rank, len(rk), x.get('distinct_types'), x.get('cumulative_daily_types'),
            x.get('total_servings'), x.get('days_submitted'), x.get('missed_selection')))
    else:
        print(d)
except Exception as e:
    print('(parse failed)', e)
" 2>/dev/null
}

# For LIVE (non-practice) games the practice endpoints just error; only
# print the section that applies.
if [ "${IS_PRACTICE:-}" != "0" ]; then
  echo "--- practice score:"
  score_of_me "$HEXUDON_API_BASE/api/game/practice/score?game_id=$GAME_ID"
fi
echo "--- our result:"
score_of_me "$HEXUDON_API_BASE/api/game/result?game_id=$GAME_ID"

# --- archive server-side ground truth for later study (LLM postmortems) ---
curl -s -m 20 "$HEXUDON_API_BASE/api/game/result?game_id=$GAME_ID" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" > "$RUN_DIR/result.json" || true
curl -s -m 20 "$HEXUDON_API_BASE/api/game/replay?game_id=$GAME_ID" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" > "$RUN_DIR/replay.json" || true
curl -s -m 20 "$HEXUDON_API_BASE/api/game/board?game_id=$GAME_ID" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" > "$RUN_DIR/board.json" || true
# engine's own structured log lives in logs/game_<gid>_<ts>.log — link latest
ls -t "$HERE"/logs/game_"${GAME_ID%%-*}"*.log 2>/dev/null | head -1 \
  | xargs -I{} cp {} "$RUN_DIR/engine_structured.log" 2>/dev/null || true
echo "=== archived to $RUN_DIR ==="
