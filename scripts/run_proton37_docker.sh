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
python3 "$HERE/scripts/proxy_adapter.py" "$GAME_ID" > /tmp/proxy.log 2>&1 &
sleep 1

if [ ! -x "$BIN" ]; then
  docker run --rm -v "$HERE/Archive:/ar" ubuntu:24.04 bash -c "
    apt-get update -qq >/dev/null && apt-get install -y -qq g++ cmake libcpprest-dev libssl-dev >/dev/null &&
    cd /ar/procon-httpclient-2026/client-cpp &&
    cmake -B build-lnx -S . >/dev/null && cmake --build build-lnx -j4 >/dev/null &&
    g++ -std=c++17 client.cpp -Iinclude -I../proton37-main -Lbuild-lnx \
      -lCppRestOpenAPIClient -lcpprest -lboost_system -lssl -lcrypto -lpthread -o client_linux"
fi
docker run --rm --name proton37 -v "$HERE/Archive:/ar" ubuntu:24.04 bash -c "
  apt-get update -qq >/dev/null && apt-get install -y -qq libcpprest-dev >/dev/null 2>&1 &&
  /ar/procon-httpclient-2026/client-cpp/client_linux http://host.docker.internal:8099 $HEXUDON_TOKEN"
