# PROCON26 Hexagon Udon — Agent Operating Manual

## Mission
Beat proton37 (P37) and every other team on the live server (hexudon.hairbui76.id.vn).
Our engine = team CTU 2 (JWT id 82). Opponent-of-interest: P37 (team 81).
Scoring lexicographic: c1 unique chains > c2 daily chains > c3 portions.

## What runs where
- Live client: `build-cmake/hexudon_rest` (watchdog: `scripts/watch_run.sh`).
- Local H2H truth: `scripts/local50_driver.py` + official server binary (Archive/Procon37_Kyogi). SOLO REMOTE IS NOT A REAL H2H.
- Autobattle loop: `scripts/auto_battle.py` (watches games, launches ours+P37, feeds losses to an opencode agent — possibly YOU).

## Server semantics (proven by probes; DO NOT re-derive)
- Plan reject FREEZES team state for the day; resubmitting the same day is legal (revision bumps).
- Refill is credited at the patrol's move-DEPARTURE step (patrol occupies origin cell at t0; tanker covering pre-charges the move). PATROL_IDLE standing refill also exists.
- Terrain reaches the solver numeric (0 plain, 1 road, 2 mountain, 3 lake); `fuelLimits` is the per-match F_max.
- Kind window closes seconds after match activation on the shared server (58 teams) — POST agent-types during `selecting_agents` or never.
- `missed_selection=true` forces default kinds (all patrol) — usually fatal on fuel-tight boards.

## Fixes that must NEVER regress (see git log + ledger for evidence)
- Numeric terrain parse + F_max parse (bugs #12/#13, commit 6540cd2)
- Departure-step refill semantics (f476473) + decoded-step sort
- TAU_KINDS peak-day gate: all-patrol only if `max(daySteps)*cbar < F`
- Urgency-sorted duties, LATECAP=12, arrival-skew (Phase-3), trailing-WAIT trim-shrink
- Salvage: accept-patch-only-if-sim-ok; per-agent retry

## Verified-harmful (do NOT retry without new evidence)
- Retire-on-failed-booking, TANKER_SHADOW, 2-tanker kinds heuristic, MCTS playouts,
  HEX_OR_MOVE, HEX_SEG_REV, HEX_LAHC, HEX_SHUF_RESTART, ONE_REFUELER.

## Process rules
- NEVER trust a single H2H run: P37 nondeterminism is ±40-260 chains/run. Use `scripts/paired_ab.py`.
- Every verdict goes into `scripts/test_game_ids.txt` (the ledger) BEFORE committing.
- After any solver change: `cmake --build build-cmake -j && ctest`, then a 2-3 config local H2H sanity check.
- Cache-hole trap in local50_driver: only checks 3 configs past last-done index — count missing configs manually on resume.
- Logs under /tmp get overwritten between batches; a stale log lies.

## Battle-run artifacts (when diagnosing a lost match)
- `.battle_runs/g_<gid>_<ts>/`: loss_report.json (verdict, scores, ranking),
  ours_runner.log ([rest] lines: submits, resets, endgame), p37_runner.log,
  replay.json (may be empty if server timed out), state_snapshots/.
- Zero-scores usually mean mid-match admin reset or result-endpoint lag, not a bad engine — read ours_runner.log for "RESET DETECTED".
