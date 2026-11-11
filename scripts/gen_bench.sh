#!/usr/bin/env bash
# Benchmark the solver over GENERATED random maps (see gen_maps.py).
# Usage: ./gen_bench.sh [n_maps] [seed] [iters]
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
N="${1:-30}"
SEED="${2:-42}"
ITERS="${3:-200000}"
OUT="/tmp/genmaps_s${SEED}"

python3 "$HERE/scripts/gen_maps.py" --n "$N" --seed "$SEED" --out "$OUT"

total_p=0; total_d=0; count=0
declare -a fails
for f in "$OUT"/gen_*.json; do
  # the *_official.json variant uses a flat REST schema conv_testgame can't
  # read (it throws KeyError 'problem'); only bench the stdin-format twin.
  case "$f" in *_official.json) continue ;; esac
  python3 "$HERE/scripts/conv_testgame.py" "$f" > /tmp/_gb_in.txt
  r=$(AUTO_K=1 MATCH_MASK=1 "$HERE/build-cmake/bench5" new "$ITERS" "${RS:-4}" 200 < /tmp/_gb_in.txt 2>/dev/null | tail -1)
  p=$(echo "$r" | sed 's/.*portions=\([0-9]*\).*/\1/')
  d=$(echo "$r" | sed 's/.*dailyTypes=\([0-9]*\).*/\1/')
  u=$(echo "$r" | sed 's/.*uniqueTypes=\([0-9]*\).*/\1/')
  if [ -z "$d" ] || [ "$d" = "$r" ]; then
    fails+=("$(basename "$f"): PARSE/CRASH $r")
    continue
  fi
  total_p=$((total_p+p)); total_d=$((total_d+d)); count=$((count+1))
  printf "%-42s p=%-4s d=%-4s u=%s\n" "$(basename "$f" .json)" "$p" "$d" "$u"
done
echo "================================"
echo "TOTAL maps=$count/($N) portions=$total_p daily=$total_d avg_daily=$((count>0 ? total_d/count : 0)) (iters=$ITERS seed=$SEED)"
for x in "${fails[@]:-}"; do [ -n "$x" ] && echo "FAIL $x"; done
