#!/usr/bin/env bash
# watch_run.sh — supervised match runner: relaunches hexudon_rest on abnormal
# exit (crash, OOM kill) so one segfault can't forfeit the rest of the match.
# The runner's poll loop resyncs state from the server on every boot, so a
# mid-match restart is safe (day-gate + reset detection handle dedupe).
#
# Usage:   ./scripts/watch_run.sh [game_id]     (default: HEXUDON_GAME_ID from .env)
# Stop:    Ctrl-C (or kill the watcher — child dies with the process group)
set -uo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$HERE/build-cmake/hexudon_rest"
ENV_FILE="$HERE/.env"

set -a; source "$ENV_FILE"; set +a
GAME_ID="${1:-${HEXUDON_GAME_ID:-}}"
[ -z "$GAME_ID" ] && { echo "usage: $0 [game_id]"; exit 1; }
export HEXUDON_GAME_ID="$GAME_ID"

MAX_RESTART=20      # give up after this many consecutive crashes
COOLDOWN=5          # seconds between relaunches (lets the server breathe)

is_finished() {
    curl -s -m 10 "$HEXUDON_API_BASE/api/game/state?game_id=$GAME_ID" \
        -H "Authorization: Bearer $HEXUDON_TOKEN" 2>/dev/null | \
        grep -q '"status"[[:space:]]*:[[:space:]]*"finished"'
}

rc_attempt=0
while true; do
    echo "=== [watchdog] launching hexudon_rest (game $GAME_ID) ==="
    "$BIN"
    rc=$?
    if is_finished; then
        echo "=== [watchdog] match finished (runner exit $rc) ==="
        exit 0
    fi
    if [ "$rc" -eq 0 ]; then
        echo "=== [watchdog] runner exited 0 but match not finished — relaunching ==="
    else
        rc_attempt=$((rc_attempt + 1))
        echo "=== [watchdog] CRASH exit=$rc ($rc_attempt/$MAX_RESTART) ==="
    fi
    if [ "$rc_attempt" -ge "$MAX_RESTART" ]; then
        echo "=== [watchdog] too many crashes — giving up ==="
        exit 1
    fi
    sleep "$COOLDOWN"
done
