#!/usr/bin/env bash
# Play one practice game with the procon-httpclient-2026 (proton37) official
# client via proxy_adapter. Builds (if missing) and runs in Ubuntu docker.
# Usage: run_proton37_docker.sh <game_id>
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
GAME_ID="${1:?usage: $0 <game_id>}"
set -a; source "$HERE/.env"; set +a
CIDIR="$HERE/Archive/procon-httpclient-2026/client-cpp"
BIN="$CIDIR/client_linux"

pkill -f proxy_adapter 2>/dev/null || true
curl -s -X POST "$HEXUDON_API_BASE/api/game/practice/reset" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" -H "Content-Type: application/json" \
  -d "{\"game_id\":\"$GAME_ID\"}" >/dev/null
# START_IN_S small: practice is submit-paced, no reason to wait 60s for the
# kind-selection window; 5s is enough for the client to boot.
PROXY_START_IN_S="${PROXY_START_IN_S:-5}" \
  python3 "$HERE/scripts/proxy_adapter.py" "$GAME_ID" > /tmp/proxy.log 2>&1 &
sleep 1
# Hard-verify the proxy came up for THIS game: a stale proxy from a previously
# killed run holds port 8099, the new one dies 'Address already in use', and
# the client spins forever against the WRONG game (40-min hang, Nov-20).
if ! curl -s -m 3 "http://localhost:8099/" >/dev/null 2>&1; then
  echo "FATAL: proxy did not start (see /tmp/proxy.log):" >&2
  cat /tmp/proxy.log >&2
  exit 1
fi

if [ ! -x "$BIN" ]; then
  docker run --rm -v "$HERE/Archive:/ar" ubuntu:24.04 bash -c "
    apt-get update -qq >/dev/null && apt-get install -y -qq g++ cmake libcpprest-dev libssl-dev >/dev/null &&
    cd /ar/procon-httpclient-2026/client-cpp &&
    cmake -B build-lnx -S . >/dev/null && cmake --build build-lnx -j4 >/dev/null &&
    g++ -std=c++17 client.cpp -Iinclude -I../proton37-main -Lbuild-lnx \
      -lCppRestOpenAPIClient -lcpprest -lboost_system -lssl -lcrypto -lpthread -o client_linux"
fi
# Runtime image with cpprest preinstalled (one-time build).
RT_IMAGE="proton37-runtime:cached"
if ! docker image inspect "$RT_IMAGE" >/dev/null 2>&1; then
  echo "== building runtime image $RT_IMAGE (one-time, few minutes)"
  CID=$(docker run -d ubuntu:24.04 bash -c "apt-get update -qq && apt-get install -y -qq libcpprest-dev")
  docker wait "$CID" >/dev/null
  docker commit "$CID" "$RT_IMAGE" >/dev/null
  docker rm "$CID" >/dev/null
fi

# Prefer the pre-baked image; only apt-install if cpprest is missing in it.
docker run --rm --name proton37 -v "$HERE/Archive:/ar" "$RT_IMAGE" bash -c "
  ldconfig -p | grep -q cpprest ||
    (apt-get update -qq >/dev/null && apt-get install -y -qq libcpprest-dev >/dev/null) ;
  /ar/procon-httpclient-2026/client-cpp/client_linux http://host.docker.internal:8099 $HEXUDON_TOKEN"
