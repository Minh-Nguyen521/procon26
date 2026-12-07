#!/usr/bin/env bash
# Play one practice game with the procon-httpclient-2026 (proton37) official
# client via proxy_adapter. Builds (if missing) and runs in Ubuntu docker.
#
# Usage: run_proton37_docker.sh <game_id> [proxy_port]
#
# MULTIPLE SIMULTANEOUS INSTANCES (2026-12-07):
#   Just call the script again with a different game_id — the system
#   AUTO-ALLOCATES a free proxy port (8100-8199), a unique docker
#   container name, and a per-instance log; collisions with already
#   RUNNING instances are impossible. Each instance also inherits the
#   native client's PROCON_INSTANCE_TAG/PROCON_THREADS multi-instance
#   knobs (see client-cpp/client.cpp) so several clients on ONE machine
#   split cores sanely: PROCON_THREADS defaults to max(1, 8/#instances).
#   Explicit port still honored as $2 / PROXY_PORT (legacy behavior).
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
GAME_ID="${1:?usage: $0 <game_id> [proxy_port]}"

# ---- auto port allocation: first free TCP port in 8100..8199 ----------
# A port is "used" if something LISTENS on it (lsof) OR a live registry
# entry from another instance of this script claims it.
REG_DIR="/tmp/proton37_registry"
mkdir -p "$REG_DIR"
cleanup_registry() {
  local f="$REG_DIR/$PORT.pid"
  [ -f "$f" ] && [ "$(cat "$f" 2>/dev/null)" = "$$" ] && rm -f "$f" "$REG_DIR/$PORT.info" 2>/dev/null || true
}
if [ -n "${PROXY_PORT:-}" ] || [ $# -ge 2 ]; then
  PORT="${2:-${PROXY_PORT}}"          # explicit (legacy)
else
  PORT=""
  for p in $(seq 8100 8199); do
    # not listening AND no live registry claim (registry pid alive?)
    if ! lsof -ti tcp:"$p" >/dev/null 2>&1; then
      if [ -f "$REG_DIR/$p.pid" ]; then
        CLAIM_PID="$(cat "$REG_DIR/$p.pid" 2>/dev/null || true)"
        if [ -n "$CLAIM_PID" ] && ! kill -0 "$CLAIM_PID" 2>/dev/null; then
          rm -f "$REG_DIR/$p.pid" "$REG_DIR/$p.info"   # stale claim
        else
          continue                      # actively used by sibling instance
        fi
      fi
      PORT="$p"; break
    fi
  done
  if [ -z "$PORT" ]; then
    echo "FATAL: no free proxy port in 8100-8199 (too many instances?)" >&2
    exit 1
  fi
fi
trap cleanup_registry EXIT
echo "$$" > "$REG_DIR/$PORT.pid"
{ echo "game_id=$GAME_ID"; echo "started=$(date +%s)"; } > "$REG_DIR/$PORT.info"
echo "[proton37] instance port=$PORT game=$GAME_ID pid=$$ (registry: $REG_DIR)"

# ---- per-instance thread budget: split cores across live instances ----
N_INSTANCES=$(ls "$REG_DIR"/*.pid 2>/dev/null | while read -r f; do
  P2="$(cat "$f" 2>/dev/null || true)"
  [ -n "$P2" ] && kill -0 "$P2" 2>/dev/null && echo x
done | wc -l | tr -d ' ')
CORES=$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 8)
if [ -z "${PROCON_THREADS:-}" ]; then
  PROCON_THREADS=$(( CORES > N_INSTANCES ? CORES / (N_INSTANCES > 0 ? N_INSTANCES : 1) : 1 ))
fi
export PROCON_THREADS

set -a; source "$HERE/.env"; set +a
CIDIR="$HERE/Archive/procon-httpclient-2026/client-cpp"
BIN="$CIDIR/client_linux"

# kill only proxies on THIS port (parallel-safe)
lsof -ti tcp:"$PORT" | xargs kill 2>/dev/null || true
# OPPONENT identity: P37 must play as ITS OWN team, not ours. PROXY_TOKEN
# (explicit) -> first commented "# HEXUDON_TOKEN=" in .env (the other CTU
# account). Without this the proxy defaulted to OUR token and both clients
# merged into one team on the result board (Nov-22 batch was void).
if [ -z "${PROXY_TOKEN:-}" ]; then
  # grep exit-1 on no-match would kill the script silently under set -e
  # (same class as the Windows no-second-token death).
  PROXY_TOKEN=$(grep -m1 '^# HEXUDON_TOKEN=' "$HERE/.env" | cut -d= -f2- || true)
fi
if [ -z "$PROXY_TOKEN" ]; then
  echo "FATAL: no opponent token (set PROXY_TOKEN or uncomment a second HEXUDON_TOKEN in .env)" >&2
  exit 1
fi
# Reset THE OPPONENT'S instance: practice games are PER-TEAM instances —
# resetting with our own token (old bug) left the opponent's copy on its
# stale finished match (client saw "Day 10" -> instant MATCH FINISHED).
# (When several instances target DIFFERENT game_ids this is inherently
# safe; if two instances ever share a game_id the reset is idempotent.)
curl -s -X POST "$HEXUDON_API_BASE/api/game/practice/reset" \
  -H "Authorization: Bearer $PROXY_TOKEN" -H "Content-Type: application/json" \
  -d "{\"game_id\":\"$GAME_ID\"}" >/dev/null
# START_IN_S small: practice is submit-paced, no reason to wait 60s for the
# kind-selection window; 5s is enough for the client to boot.
PROXY_START_IN_S="${PROXY_START_IN_S:-5}" \
PROXY_TOKEN="$PROXY_TOKEN" \
  python3 "$HERE/scripts/proxy_adapter.py" "$GAME_ID" "$PORT" > "/tmp/proxy_$PORT.log" 2>&1 &
sleep 1
# Hard-verify the proxy came up for THIS game: a stale proxy from a previously
# killed run holds the port, and the client spins forever against the WRONG
# game (40-min hang, Nov-20).
if ! curl -s -m 3 "http://localhost:$PORT/" >/dev/null 2>&1; then
  echo "FATAL: proxy did not start (see /tmp/proxy_$PORT.log):" >&2
  cat "/tmp/proxy_$PORT.log" >&2
  exit 1
fi

# Build lock (mkdir-atomic: portable, no flock on macOS): two instances
# booting simultaneously must not both build.
BUILD_LOCK="/tmp/proton37_build.lock"
acquire_build_lock() {  # -> 0 if acquired
  mkdir "$BUILD_LOCK" 2>/dev/null
}
stale_lock_check() {    # a lock older than 30min with no docker build = stale
  if [ -d "$BUILD_LOCK" ]; then
    AGE=$(( $(date +%s) - $(stat -f %m "$BUILD_LOCK" 2>/dev/null || stat -c %Y "$BUILD_LOCK" 2>/dev/null || echo 0) ))
    [ "$AGE" -gt 1800 ] && rm -rf "$BUILD_LOCK" && return 1
  fi
  return 0
}
if [ ! -x "$BIN" ]; then
  if acquire_build_lock; then
    if [ ! -x "$BIN" ]; then   # re-check inside the lock
      docker run --rm -v "$HERE/Archive:/ar" ubuntu:24.04 bash -c "
        apt-get update -qq >/dev/null && apt-get install -y -qq g++ cmake libcpprest-dev libssl-dev >/dev/null &&
        cd /ar/procon-httpclient-2026/client-cpp &&
        cmake -B build-lnx -S . >/dev/null && cmake --build build-lnx -j4 >/dev/null &&
        g++ -std=c++17 client.cpp -Iinclude -I../proton37-main -Lbuild-lnx \
          -lCppRestOpenAPIClient -lcpprest -lboost_system -lssl -lcrypto -lpthread -o client_linux"
    fi
    rm -rf "$BUILD_LOCK"
  else
    echo "[proton37] another instance is building; waiting..."
    while [ ! -x "$BIN" ]; do stale_lock_check >/dev/null; sleep 5; done
  fi
fi
# Runtime image with cpprest preinstalled (one-time build); same locking.
RT_IMAGE="proton37-runtime:cached"
if ! docker image inspect "$RT_IMAGE" >/dev/null 2>&1; then
  if acquire_build_lock; then
    if ! docker image inspect "$RT_IMAGE" >/dev/null 2>&1; then
      echo "== building runtime image $RT_IMAGE (one-time, few minutes)"
      CID=$(docker run -d ubuntu:24.04 bash -c "apt-get update -qq && apt-get install -y -qq libcpprest-dev")
      docker wait "$CID" >/dev/null
      docker commit "$CID" "$RT_IMAGE" >/dev/null
      docker rm "$CID" >/dev/null
    fi
    rm -rf "$BUILD_LOCK"
  else
    while ! docker image inspect "$RT_IMAGE" >/dev/null 2>&1; do sleep 5; done
  fi
fi

# Docker container name must be unique per game for parallel runs.
CTN="proton37_$PORT"
# Per-instance client log tag (native multi-instance support) so K side-
# by-side clients never interleave stdout; docker still captures the file
# contents into its own stream per container, belt-and-braces.
export PROCON_INSTANCE_TAG="p37_${PORT}"
# Prefer the pre-baked image; only apt-install if cpprest is missing in it.
docker run --rm --name "$CTN" -v "$HERE/Archive:/ar" "$RT_IMAGE" bash -c "
  cd /ar/procon-httpclient-2026/client-cpp &&
  ldconfig -p | grep -q cpprest ||
    (apt-get update -qq >/dev/null && apt-get install -y -qq libcpprest-dev >/dev/null) ;
  PROCON_INSTANCE_TAG='$PROCON_INSTANCE_TAG' PROCON_THREADS='$PROCON_THREADS' \
  /ar/procon-httpclient-2026/client-cpp/client_linux http://host.docker.internal:$PORT ${HEXUDON_TOKEN:-$PROXY_TOKEN}"
# NOTE: per usage policy, EITHER CTU token in .env may front this client —
# identity (ours vs proton37) is immaterial; both come from .env.
