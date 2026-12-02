#!/usr/bin/env bash
# Head-to-head one-shot: launch BOTH engines on one game — ours (hexudon_rest,
# team CTU2/82) AND proton37 (official client via proxy, fronted by CTU1/81).
# Waits for match end, prints BOTH scores side-by-side, archives everything.
#
# Usage: ./run_h2h.sh <game_id>
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"
GAME_ID="${1:?usage: $0 <game_id>}"
# Dedicated env: scripts/.env.h2h (ours + P37 front token side-by-side,
# explicit P37_TOKEN var — no comment-line scraping). Falls back to .env
# only if the dedicated file is missing.
ENV_FILE="$HERE/scripts/.env.h2h"
[ -f "$ENV_FILE" ] || ENV_FILE="$HERE/.env"
set -a; source "$ENV_FILE"; set +a

# team ids from both JWTs: HEXUDON_TOKEN = ours, P37_TOKEN = P37's front
eval "$(python3 - <<EOF
import base64,json,re,os
env = open('$ENV_FILE').read()
def tok(name):
    m = re.search(r'^%s=([\w.-]+)' % name, env, re.M)
    return m.group(1) if m else ''
def tid(t):
    p = t.split('.')[1]; p += '=' * (-len(p) % 4)
    return str(json.loads(base64.urlsafe_b64decode(p))['id'])
mine, theirs = tok('HEXUDON_TOKEN'), tok('P37_TOKEN')
assert mine and theirs, 'need HEXUDON_TOKEN and P37_TOKEN in $ENV_FILE'
print(f'MY_ID={tid(mine)}\nP37_ID={tid(theirs)}')
EOF
)"
[ -z "$P37_ID" ] && { echo "FATAL: P37_TOKEN missing in $ENV_FILE"; exit 1; }
P37_TOKEN="${P37_TOKEN:?P37_TOKEN missing in $ENV_FILE}"

# hexudon_rest loads config.json RELATIVE TO CWD — pin the working directory
# to the repo root so the script is runnable from anywhere.
cd "$HERE"

# Run dir versioned by git tag/commit + timestamp: each batch/test round is
# traceable to the exact engine source it exercised.
VERSION="$(cd "$HERE" && git describe --tags --always 2>/dev/null || git rev-parse --short HEAD)"
TS="$(date +%Y%m%d_%H%M%S)"
RUN_DIR="$HERE/.battle_runs/h2h_v${VERSION}_${TS}_${GAME_ID%%-*}"
mkdir -p "$RUN_DIR"
echo "$VERSION" > "$RUN_DIR/VERSION"
echo "=== H2H $GAME_ID | ours=team$MY_ID p37=team$P37_ID | archive: $RUN_DIR ==="

PORT=$((8300 + RANDOM % 400))

# --- launch ours (background, logs into RUN_DIR) ---
( HEXUDON_GAME_ID="$GAME_ID" "$HERE/build-cmake/hexudon_rest" \
    > "$RUN_DIR/ours_runner.log" 2>&1 ) &
OURS_PID=$!

# --- launch P37 via proxy on a private port (background) ---
PROXY_TOKEN="$P37_TOKEN" PROXY_PORT="$PORT" PROXY_START_IN_S=5 \
  bash "$HERE/scripts/run_proton37_docker.sh" "$GAME_ID" "$PORT" \
  > "$RUN_DIR/p37_runner.log" 2>&1 &
P37_PID=$!

cleanup() {
  kill "$OURS_PID" "$P37_PID" 2>/dev/null || true
  lsof -ti tcp:"$PORT" | xargs kill 2>/dev/null || true
  docker rm -f "proton37_$PORT" 2>/dev/null || true
}
trap cleanup EXIT

# --- watch until finished (max 25 min; 10 days x 30s + selection + slack) ---
echo "=== both engines running; waiting for match end ==="
for i in $(seq 1 150); do
  st=$(curl -s -m 10 "$HEXUDON_API_BASE/api/game/state?game_id=$GAME_ID" \
       -H "Authorization: Bearer $HEXUDON_TOKEN" | \
       python3 -c "import json,sys;print(json.load(sys.stdin).get('status',''))" 2>/dev/null || echo "")
  [ "$st" = "finished" ] && break
  # engine death is not fatal (day window can end first) but report it
  if ! kill -0 "$OURS_PID" 2>/dev/null; then
    tail -3 "$RUN_DIR/ours_runner.log"
  fi
  sleep 10
done

# --- settle: result endpoint may lag the finished flip ---
sleep 15

# --- side-by-side score ---
TEAM_A="$MY_ID" TEAM_B="$P37_ID" curl -s -m 20 \
  "$HEXUDON_API_BASE/api/game/result?game_id=$GAME_ID" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" | TEAM_A="$MY_ID" TEAM_B="$P37_ID" python3 -c "
import json,sys,os
A,B=os.environ['TEAM_A'],os.environ['TEAM_B']
try:
    d=json.load(sys.stdin)
    if 'ranking' not in d: print(d); raise SystemExit
    rk,det=d['ranking'],d.get('detail',{})
    def line(t,name):
        x=det.get(t,{})
        r='#%s'%(rk.index(t)+1) if t in rk else '?'
        print('%-4s team%-3s rank %s/%d  c1=%-3s c2=%-4s c3=%-4s submits=%-3s missedSel=%s' % (
            name,t,r,len(rk),x.get('distinct_types'),x.get('cumulative_daily_types'),
            x.get('total_servings'),x.get('days_submitted'),x.get('missed_selection')))
    line(A,'OURS'); line(B,'P37')
    a,b=det.get(A,{}),det.get(B,{})
    va=[(a.get('distinct_types',0),a.get('cumulative_daily_types',0),a.get('total_servings',0))]
    vb=[(b.get('distinct_types',0),b.get('cumulative_daily_types',0),b.get('total_servings',0))]
    print('VERDICT:', 'OURS WIN' if va>vb else ('P37 WIN' if va<vb else 'TIE'), '(lexicographic)')
except SystemExit: pass
except Exception as e:
    print('(parse failed)', e)"

# --- archive everything for postmortems ---
curl -s -m 20 "$HEXUDON_API_BASE/api/game/result?game_id=$GAME_ID" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" > "$RUN_DIR/result.json" || true
curl -s -m 20 "$HEXUDON_API_BASE/api/game/replay?game_id=$GAME_ID" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" > "$RUN_DIR/replay.json" || true
curl -s -m 20 "$HEXUDON_API_BASE/api/game/board?game_id=$GAME_ID" \
  -H "Authorization: Bearer $HEXUDON_TOKEN" > "$RUN_DIR/board.json" || true
cp "/tmp/proxy_$PORT.log" "$RUN_DIR/proxy.log" 2>/dev/null || true
cp /tmp/proxy_reject_*.json "$RUN_DIR/" 2>/dev/null || true

# LEARNING SUMMARY: reconcile our planned portions (SA result lines) with what
# the server actually credited (replay) — the primary diagnose-this-loss
# signal, written where the LLM postmortem looks first.
python3 - "$RUN_DIR" "$GAME_ID" <<'PYEOF'
import json, re, sys, os
rd, gid = sys.argv[1], sys.argv[2]
out = {}
try:
    log = open(os.path.join(rd, "ours_runner.log")).read()
    sa = {}
    for m in re.finditer(r"day (\d+) SA result: (\d+),(\d+),(\d+)\(v\d\)", log):
        sa[int(m.group(1))] = int(m.group(4))
    sk = {}
    for m in re.finditer(r"day (\d+) submit SKIPPED", log):
        sk[int(m.group(1))] = True
    rp = json.load(open(os.path.join(rd, "replay.json")))
    served = {}
    for day in rp.get("days") or []:
        for t in day.get("teams", []):
            if t.get("team_id") == "82":
                served[day.get("day")] = t.get("servings")
    rows = []
    for d in sorted(sa):
        rows.append({
            "day": d, "sa_planned_portions": sa[d],
            "server_credited": served.get(d),
            "submit_skipped": d in sk,
        })
    gap_total = sum((r["sa_planned_portions"] or 0) - (r["server_credited"] or 0)
                    for r in rows)
    # opponent kinds + per-day served for breadth comparison (P37 plan≈served,
    # so its served count IS its achievable plan ceiling per day)
    p37k, p37s = [], {}
    try:
        for day in rp.get("days") or []:
            for t in day.get("teams", []):
                if t.get("team_id") == "81":
                    p37k = t.get("kinds") or p37k
                    p37s[day.get("day")] = t.get("servings")
        for r in rows:
            r["p37_served_same_day"] = p37s.get(r["day"])
    except Exception:
        pass
    out = {"rows": rows, "planned_minus_served_total": gap_total,
           "p37_kinds": p37k,
           "note": "p37 plan==served (validated); if our sa_planned << p37_served "
                   "with gap≈0, the deficit is PLANNING QUALITY (breadth/route), "
                   "not sim accuracy — see plan-shape lines in ours_runner.log"}
except Exception as e:
    out = {"error": str(e)}
json.dump(out, open(os.path.join(rd, "plan_vs_served.json"), "w"), indent=1)
print("(learning summary written:", os.path.join(rd, "plan_vs_served.json"), ")")
PYEOF
echo "=== archived to $RUN_DIR ==="
