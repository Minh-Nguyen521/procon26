#!/usr/bin/env bash
# Fast benchmark suite for day-1/day-2 本選 maps.
# ~1s/map at 200k iters (validated: suite daily 552 vs 535 at the old 60s
# standard — MORE iters in one capped portfolio beat more wall-clock).
# Usage: ./bench_fast.sh [iters] [restarts] [FP]
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
BENCH="$HERE/build-cmake/bench5"
ITERS="${1:-200000}"
RESTARTS="${2:-4}"
FP="${3:-200}"
cd "$HERE/build-cmake"
total_p=0; total_d=0
for grp in "本選問題_1日目:1回戦_第1試合 1回戦_第2試合 1回戦_第3試合 1回戦_第4試合 1回戦_第5試合 1回戦_第6試合 予行演習" \
           "本選day2:敗者復活戦_第1試合 敗者復活戦_第2試合 敗者復活戦_第3試合 準決勝_第1試合 準決勝_第2試合 準決勝_第3試合 準決勝_第4試合 決勝_第1試合"; do
  dir="${grp%%:*}"; maps="${grp#*:}"
  for m in $maps; do
    f="$HERE/test_games/$dir/$m.json"
    [ -f "$f" ] || { echo "MISSING: $f"; continue; }
    python3 "$HERE/scripts/conv_testgame.py" "$f" > /tmp/_bf_in.txt
    r=$(AUTO_K=1 MATCH_MASK=1 "$BENCH" new "$ITERS" "$RESTARTS" "$FP" < /tmp/_bf_in.txt 2>/dev/null | tail -1)
    p=$(echo "$r" | sed 's/.*portions=\([0-9]*\).*/\1/')
    d=$(echo "$r" | sed 's/.*dailyTypes=\([0-9]*\).*/\1/')
    total_p=$((total_p+p)); total_d=$((total_d+d))
    printf "%-20s %s\n" "$m" "$r"
  done
done
echo "================================"
echo "TOTAL portions=$total_p daily=$total_d (iters=$ITERS rs=$RESTARTS)"
