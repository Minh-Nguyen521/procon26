#!/usr/bin/env bash
# watch_and_h2h.sh — poll the live server every 20s; when a KNOWN game id
# (scripts/game_ids.txt) is found in a pre-start state (waiting/selecting_agents,
# or in_progress day 0 with kinds still open), hand it to run_h2h.sh which
# plays BOTH engines (ours + P37) from the beginning.
#
# Usage: ./scripts/watch_and_h2h.sh [game_id ...]   (extra ids optional)
set -uo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
ENV_FILE="$HERE/scripts/.env.h2h"; [ -f "$ENV_FILE" ] || ENV_FILE="$HERE/.env"
set -a; source "$ENV_FILE"; set +a

EXTRA_IDS=("$@")
IDS_FILE="$HERE/scripts/game_ids.txt"

declare -A RUNNING  # gid -> 1 while run_h2h.sh is playing it

collect_ids() {
  local ids=()
  if [ -f "$IDS_FILE" ]; then
    while IFS= read -r line; do
      line="$(echo "$line" | tr -d ' ",')"
      [ -n "$line" ] && ids+=("$line")
    done < "$IDS_FILE"
  fi
  for x in ${EXTRA_IDS[@]+"${EXTRA_IDS[@]}"}; do ids+=("$x"); done
  printf '%s\n' "${ids[@]}"
}

game_state() {  # $1 = gid  -> echoes "status<TAB>day"
  curl -s -m 10 "$HEXUDON_API_BASE/api/game/state?game_id=$1" \
    -H "Authorization: Bearer $HEXUDON_TOKEN" | python3 -c "
import json,sys
try:
    d=json.load(sys.stdin)
    print('%s\t%s' % (d.get('status',''), d.get('day','')))
except Exception:
    print('ERR\t')" 2>/dev/null || echo "ERR	"
}

echo "watching for fresh games every 20s (ids from $IDS_FILE)"
while true; do
  while IFS= read -r gid; do
    [ -z "$gid" ] && continue
    [ -n "${RUNNING[$gid]:-}" ] && continue
    IFS=$'\t' read -r status day <<< "$(game_state "$gid")"
    fresh=0
    case "$status" in
      waiting|selecting_agents) fresh=1 ;;
      in_progress) [ "$day" = "0" ] && fresh=1 ;;
    esac
    if [ "$fresh" = "1" ]; then
      echo "=== $gid is FRESH ($status day=$day) — starting H2H ==="
      RUNNING[$gid]=1
      # per-session versioned folder (one per watcher launch), log of the
      # h2h run lands inside alongside the run_h2h archives
      WATCH_VERSION="$(git -C "$HERE" describe --tags --always 2>/dev/null || git -C "$HERE" rev-parse --short HEAD)"
      if [ -z "${WATCH_DIR:-}" ]; then
        WATCH_DIR="$HERE/.battle_runs/watch_v${WATCH_VERSION}_$(date +%Y%m%d_%H%M%S)"
        mkdir -p "$WATCH_DIR"
        echo "$WATCH_VERSION" > "$WATCH_DIR/VERSION"
        echo "session folder: $WATCH_DIR"
      fi
      ( bash "$HERE/scripts/run_h2h.sh" "$gid" \
        > "$WATCH_DIR/h2h_${gid%%-*}.log" 2>&1
        unset "RUNNING[$gid]" ) &
    fi
  done < <(collect_ids | awk '!seen[$0]++')
  sleep 20
done
