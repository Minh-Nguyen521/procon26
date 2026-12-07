#!/usr/bin/env bash
# ============================================================
# run_proton37_win.sh — WINDOWS port of run_proton37_docker.sh
# (multi-instance, P/E-core aware). Run from Git Bash on Windows
# (or WSL — both work; see PLATFORM NOTES at bottom).
#
# Usage: bash run_proton37_win.sh <game_id> [proxy_port]
#   Same auto-instance semantics as the macOS/Linux version:
#   - no $2/PROXY_PORT => auto-alloc first free port 8100-8199
#   - pid registry avoids sibling collisions (/tmp mapped to TEMP)
#   - mkdir-atomic build lock (two cold instances never both build)
#   - PROCON_THREADS auto core-split across live instances
#   - PROCON_INSTANCE_TAG per-instance client log separation
#
# Requirements (Windows):
#   - Docker Desktop for Windows (running, WSL2 backend)
#   - Git Bash (for this script) OR run under WSL directly
#   - Python 3 on PATH (proxy_adapter.py)
#   - curl.exe (ships with Windows 10+)
#
# macOS/Linux note: this script ALSO runs natively there — it detects
# the platform and adapts (lsof vs netstat, stat variants). You can
# use this single file everywhere; run_proton37_docker.sh remains the
# battle-tested macOS original.
# ============================================================
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
GAME_ID="${1:?usage: $0 <game_id> [proxy_port]}"

# ---- platform detection --------------------------------------------
case "$(uname -s)" in
  MINGW*|MSYS*|CYGWIN*) PLATFORM="win" ;;
  Linux*)               PLATFORM="linux" ;;   # includes WSL
  Darwin*)              PLATFORM="mac" ;;
  *)                    PLATFORM="linux" ;;
esac

port_listening() {  # port_listening <port> -> 0 if something listens
  local p="$1"
  if command -v lsof >/dev/null 2>&1; then
    lsof -ti tcp:"$p" >/dev/null 2>&1
  else
    # Windows/WSL fallback: netstat (present everywhere)
    netstat -ano 2>/dev/null | grep -E "TCP.*[:.]$p[^0-9]" | grep -qi listen && return 0
    # retry npx-style: powershell Get-NetTCPConnection
    if command -v powershell.exe >/dev/null 2>&1; then
      powershell.exe -NoProfile -Command "Get-NetTCPConnection -LocalPort $p -ErrorAction SilentlyContinue" 2>/dev/null | grep -q LocalPort && return 0
    fi
    return 1
  fi
}

file_mtime() {  # portable stat - %m of a file
  local f="$1"
  if [ "$PLATFORM" = "mac" ]; then stat -f %m "$f" 2>/dev/null || echo 0
  else stat -c %Y "$f" 2>/dev/null || echo 0; fi
}

core_count() {
  if [ "$PLATFORM" = "mac" ]; then sysctl -n hw.ncpu 2>/dev/null || echo 8
  elif command -v nproc >/dev/null 2>&1; then nproc 2>/dev/null || echo 8
  else powershell.exe -NoProfile -Command "Write-Host \$env:NUMBER_OF_PROCESSORS" 2>/dev/null | tr -d '\r' || echo 8
  fi
}

docker_path_convert() {  # make a host path docker-volume friendly
  local p="$1"
  if [ "$PLATFORM" = "win" ]; then
    # Git Bash mounts drives as /e/... or /e/... — Docker Desktop needs
    # E:\... (or //e/...). Handle /<drive>/... of ANY single-letter drive.
    if [[ "$p" =~ ^/([a-zA-Z])/([^/].*)$ ]]; then
      local drive="${BASH_REMATCH[1]}"
      local rest="${BASH_REMATCH[2]}"
      # MSYS may also translate args that look like paths when passed to
      # docker.exe; use the Windows form which never trips MSYS arg mangling.
      echo "${drive^^}:\\${rest//\//\\}"
    else
      echo "$p"
    fi
  else
    echo "$p"
  fi
}

# ---- auto port allocation: first free TCP port in 8100..8199 ----------
REG_DIR="${TEMP:-/tmp}/proton37_registry"
mkdir -p "$REG_DIR"
cleanup_registry() {
  local f="$REG_DIR/$PORT.pid"
  [ -f "$f" ] && [ "$(cat "$f" 2>/dev/null)" = "$$" ] && rm -f "$f" "$REG_DIR/$PORT.info" 2>/dev/null || true
}
if [ -n "${PROXY_PORT:-}" ] || [ $# -ge 2 ]; then
  PORT="${2:-${PROXY_PORT}}"
else
  PORT=""
  for p in $(seq 8100 8199); do
    if ! port_listening "$p"; then
      if [ -f "$REG_DIR/$p.pid" ]; then
        CLAIM_PID="$(cat "$REG_DIR/$p.pid" 2>/dev/null || true)"
        if [ -n "$CLAIM_PID" ] && ! kill -0 "$CLAIM_PID" 2>/dev/null; then
          rm -f "$REG_DIR/$p.pid" "$REG_DIR/$p.info"   # stale claim
        else
          continue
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
echo "[proton37] instance port=$PORT game=$GAME_ID pid=$$ platform=$PLATFORM"

# ---- per-instance thread budget ------------------------------------
N_INSTANCES=0
for f in "$REG_DIR"/*.pid; do
  [ -e "$f" ] || continue
  P2="$(cat "$f" 2>/dev/null || true)"
  if [ -n "$P2" ] && kill -0 "$P2" 2>/dev/null; then N_INSTANCES=$((N_INSTANCES+1)); fi
done
CORES="$(core_count)"
if [ -z "${PROCON_THREADS:-}" ]; then
  [ "$N_INSTANCES" -lt 1 ] && N_INSTANCES=1
  if [ "$CORES" -gt "$N_INSTANCES" ]; then
    PROCON_THREADS=$(( CORES / N_INSTANCES ))
  else
    PROCON_THREADS=1
  fi
fi
export PROCON_THREADS

# Clear preflight errors instead of dying silently under set -e —
# Windows users hit this when .env (gitignored, holds tokens) or python
# is missing on a fresh clone.
if [ ! -f "$HERE/.env" ]; then
  echo "============================================================" >&2
  echo "FATAL: $HERE/.env not found." >&2
  echo ".env holds HEXUDON_API_BASE / HEXUDON_TOKEN and is GITIGNORED" >&2
  echo "(never committed). Copy it from the Mac worktree or create:" >&2
  echo "  HEXUDON_API_BASE=https://hexudon.hairbui76.id.vn" >&2
  echo "  HEXUDON_TOKEN=<your-team-jwt>" >&2
  echo "  # HEXUDON_TOKEN=<second-account-jwt>  (proxy opponent role)" >&2
  echo "============================================================" >&2
  exit 1
fi
grep -q '^HEXUDON_TOKEN=..*' "$HERE/.env" || {
  echo "FATAL: .env has no HEXUDON_TOKEN value" >&2; exit 1; }
if ! command -v python3 >/dev/null 2>&1 && ! command -v python >/dev/null 2>&1; then
  echo "============================================================" >&2
  echo "FATAL: python not found on PATH." >&2
  echo "Install (PowerShell):  winget install -e --id Python.Python.3.12" >&2
  echo "then REOPEN the terminal and retry." >&2
  echo "============================================================" >&2
  exit 1
fi
set -a; source "$HERE/.env"; set +a
CIDIR="$HERE/Archive/procon-httpclient-2026/client-cpp"
BIN="$CIDIR/client_linux"

# ---- opponent identity + board reset (identical logic) --------------
# kill stale proxies on THIS port (portable: lsof or netstat+powershell)
if command -v lsof >/dev/null 2>&1; then
  lsof -ti tcp:"$PORT" 2>/dev/null | xargs kill 2>/dev/null || true
else
  # Git Bash/Windows: find the LISTENING pid via netstat, kill it.
  # LAST-STAGE WHILE-READ TRAP: a trailing `while read` at the END of a
  # pipeline returns read's nonzero status when input is EMPTY (no stale
  # listener found) — under set -euo pipefail that killed the script
  # SILENTLY right after the instance banner (diagnosed via bash -x on
  # Windows: netstat|grep LISTENING matched nothing, read exit 1, death,
  # zero output). Collect PIDs into a var first; loop separately.
  STALE_PIDS="$(netstat -ano 2>/dev/null | grep -E "TCP.*[:.]$PORT[^0-9]" | grep -i "LISTENING" \
    | awk '{print $NF}' | sort -u || true)"
  if [ -n "$STALE_PIDS" ]; then
    for stale_pid in $STALE_PIDS; do
      taskkill //PID "$stale_pid" //F >/dev/null 2>&1 || true
    done
  fi
fi
if [ -z "${PROXY_TOKEN:-}" ]; then
  # NOTE: grep exits 1 on no-match -> under set -e this pipeline killed the
  # script SILENTLY on Windows boxes whose .env lacks the commented second
  # token line (diagnosed: .env+python+server all OK, died right after the
  # instance banner). Neutralize the exit status; the empty-string check
  # below reports it properly.
  PROXY_TOKEN=$(grep -m1 '^# HEXUDON_TOKEN=' "$HERE/.env" | cut -d= -f2- || true)
fi
if [ -z "$PROXY_TOKEN" ]; then
  echo "FATAL: no opponent token (set PROXY_TOKEN or uncomment a second HEXUDON_TOKEN in .env)" >&2
  exit 1
fi
curl -s -X POST "$HEXUDON_API_BASE/api/game/practice/reset" \
  -H "Authorization: Bearer $PROXY_TOKEN" -H "Content-Type: application/json" \
  -d "{\"game_id\":\"$GAME_ID\"}" >/dev/null
PROXY_START_IN_S="${PROXY_START_IN_S:-5}" \
PROXY_TOKEN="$PROXY_TOKEN" \
PY=python3
command -v python3 >/dev/null 2>&1 || PY=python   # Windows Git Bash often has only 'python'
$PY "$HERE/scripts/proxy_adapter.py" "$GAME_ID" "$PORT" > "${TEMP:-/tmp}/proxy_$PORT.log" 2>&1 &
sleep 1
if ! curl -s -m 3 "http://localhost:$PORT/" >/dev/null 2>&1; then
  echo "FATAL: proxy did not start (see proxy_$PORT.log):" >&2
  cat "${TEMP:-/tmp}/proxy_$PORT.log" >&2
  exit 1
fi

# ---- build lock (portable mkdir-atomic) ------------------------------
BUILD_LOCK="${TEMP:-/tmp}/proton37_build.lock"
acquire_build_lock() { mkdir "$BUILD_LOCK" 2>/dev/null; }
stale_lock_check() {
  if [ -d "$BUILD_LOCK" ]; then
    AGE=$(( $(date +%s) - $(file_mtime "$BUILD_LOCK") ))
    [ "$AGE" -gt 1800 ] && rm -rf "$BUILD_LOCK"
  fi
  return 0
}
ARCHIVE_VOL="$(docker_path_convert "$HERE/Archive")"
if [ ! -x "$BIN" ]; then
  if acquire_build_lock; then
# Disable MSYS path auto-conversion of docker arguments (Git Bash turns
# "E:\foo:/ar" into nonsense); the converted Windows path form is already
# correct as-is.
export MSYS_NO_PATHCONV=1
export MSYS2_ARG_CONV_EXCL="*"

if [ ! -x "$BIN" ]; then
      docker run --rm -v "$ARCHIVE_VOL:/ar" ubuntu:24.04 bash -c "
        apt-get update -qq >/dev/null && apt-get install -y -qq g++ cmake libcpprest-dev libssl-dev >/dev/null &&
        cd /ar/procon-httpclient-2026/client-cpp &&
        cmake -B build-lnx -S . >/dev/null && cmake --build build-lnx -j4 >/dev/null &&
        g++ -std=c++17 client.cpp -Iinclude -I../proton37-main -Lbuild-lnx \
          -lCppRestOpenAPIClient -lcpprest -lboost_system -lssl -lcrypto -lpthread -o client_linux"
    fi
    rm -rf "$BUILD_LOCK"
  else
    echo "[proton37] another instance is building; waiting..."
    while [ ! -x "$BIN" ]; do stale_lock_check; sleep 5; done
  fi
fi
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

# ---- run container ----------------------------------------------------
CTN="proton37_$PORT"
export PROCON_INSTANCE_TAG="p37_${PORT}"
# host.docker.internal works on Docker Desktop (Win + Mac); on WSL2 native
# docker engine use --network host and localhost instead.
# host.docker.internal works on Docker Desktop (Win + Mac); native WSL2
# docker engine needs the explicit host-gateway alias for the proxy.
HOSTGATEWAY=""
if [ "$PLATFORM" = "linux" ] && grep -qi microsoft /proc/version 2>/dev/null; then
  HOSTGATEWAY="--add-host=host.docker.internal:host-gateway"
fi
docker run --rm --name "$CTN" $HOSTGATEWAY -v "$ARCHIVE_VOL:/ar" "$RT_IMAGE" bash -c "
  cd /ar/procon-httpclient-2026/client-cpp &&
  ldconfig -p | grep -q cpprest ||
    (apt-get update -qq >/dev/null && apt-get install -y -qq libcpprest-dev >/dev/null) ;
  PROCON_INSTANCE_TAG='$PROCON_INSTANCE_TAG' PROCON_THREADS='$PROCON_THREADS' \
  /ar/procon-httpclient-2026/client-cpp/client_linux http://host.docker.internal:$PORT ${HEXUDON_TOKEN:-$PROXY_TOKEN}"

# ============================================================
# PLATFORM NOTES
# Windows Git Bash: lsof absent -> netstat fallback; volume paths
#   converted /c/... -> C:\...; TEMP used instead of /tmp for logs/
#   registry (persists per-user, shared across Git Bash sessions).
# WSL: behaves as Linux; add-host host-gateway added so
#   host.docker.internal resolves for the proxy.
# macOS/Linux: identical to run_proton37_docker.sh semantics.
# ============================================================
