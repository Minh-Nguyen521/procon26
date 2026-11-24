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

# --- reset practice matches (live matches ignore this; server rejects harmlessly) ---
curl -s -X POST "https://hexudon.hairbui76.id.vn/api/game/practice/reset" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" -H "Content-Type: application/json" \
  -d "{\"game_id\":\"$GAME_ID\"}" | head -c 200; echo

# --- run the solver in the foreground ---
export HEXUDON_GAME_ID="$GAME_ID"
echo "=== playing $GAME_ID ==="
"$BIN"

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
  curl -s "$1" -H "Authorization: Bearer $HEXUDON_TOKEN" | TEAM_ID="$TEAM_ID" python3 -c "
import json,sys
try:
    d=json.load(sys.stdin)
    if 'ranking' in d:
        det=d.get('detail',{}); rk=d['ranking']
        me=[t for t in det if t==TEAM_ID]
        print('=== RESULT ===')
        if TEAM_ID in rk:
            print('RANK: #%d / %d' % (rk.index(TEAM_ID)+1, len(rk)))
        if me:
            x=det[TEAM_ID]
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

echo "--- practice score:"
score_of "https://hexudon.hairbui76.id.vn/api/game/practice/score?game_id=$GAME_ID"
echo "--- full-result (live/multi-team):"
score_of "https://hexudon.hairbui76.id.vn/api/game/result?game_id=$GAME_ID"
