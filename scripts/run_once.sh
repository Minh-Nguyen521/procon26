#!/usr/bin/env bash
# Single-submit-per-day practice runner: resets the practice game, plays it
# with a short per-day budget (one greedy pass + one submit per day),
# then prints the final score.
# Usage:
#   ./run_once.sh [game_id] [budget_ms]   # defaults: .env game id, 5000ms
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$HERE/build-cmake/hexudon_rest"
ENV_FILE="$HERE/.env"

# --- load .env ---
set -a; source "$ENV_FILE"; set +a

GAME_ID="${1:-${HEXUDON_GAME_ID:-}}"
BUDGET_MS="${2:-5000}"
[ -z "$GAME_ID" ] && { echo "usage: $0 [game_id] [budget_ms]  (or set HEXUDON_GAME_ID in .env)"; exit 1; }

export HEXUDON_GAME_ID="$GAME_ID"
export HEX_DAILY_BUDGET_MS="$BUDGET_MS"
echo "=== playing $GAME_ID (single-submit mode, ${BUDGET_MS}ms/day) ==="

exec "$HERE/scripts/run_match.sh" "$GAME_ID"
