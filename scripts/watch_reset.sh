#!/usr/bin/env bash
# Poll live games; alert when one resets to a fresh start (ready for the
# duo-token test run). Usage: watch_reset.sh <game_id> [game_id...]
set -u
BASE="https://hexudon.hairbui76.id.vn"
set -a; source "$(cd "$(dirname "$0")/.." && pwd)/.env"; set +a
GAMES=("$@")
[ ${#GAMES[@]} -eq 0 ] && { echo "usage: $0 <game_id>..."; exit 1; }

declare -A SEEN_DAY
while true; do
  for g in "${GAMES[@]}"; do
    st=$(curl -s --max-time 10 "$BASE/api/game/state?game_id=$g" \
         -H "Authorization: Bearer $HEXUDON_TOKEN" | python3 -c "
import json,sys
try:
    d=json.load(sys.stdin)
    print(d.get('status','?'), d.get('day','-999'), d.get('teams',{}).get('82',{}).get('days_submitted','?'))
except Exception: print('? ? ?')" 2>/dev/null)
    read -r status day subs <<< "$st"
    prev="${SEEN_DAY[$g]:-none}"
    ts=$(date '+%H:%M:%S')
    if [ "$prev" != "$status:$day:$subs" ]; then
      echo "[$ts] $g status=$status day=$day ctu2_submits=$subs"
      SEEN_DAY[$g]="$status:$day:$subs"
    fi
    # fresh start = status in_progress AND day <= 1 AND team-82 submits == 0
    if [ "$status" = "in_progress" ] && [ "$day" -le 1 ] 2>/dev/null && [ "$subs" = "0" ]; then
      echo "[$ts] >>> $g RESET DETECTED — ready to run! <<<"
      exit 0
    fi
    if [ "$status" = "waiting" ] || [ "$day" = "-1" ]; then
      echo "[$ts] >>> $g PRE-START (waiting) — ready to run! <<<"
      exit 0
    fi
  done
  sleep 30
done
