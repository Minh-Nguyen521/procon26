# 01_server_verify — Simulator ↔ server cross-verification

Source: procon37kyogi (`tests/test_official_server.py`, `hexa/verify.py`)
Adapted for our C++ stack. Goal: after each match day, compare
server-returned truth vs our `simulateDay()` prediction.

## What to diff every day

1. Our agents' positions after the day (from `GET /` team data)
2. Our agents' remaining fuel
3. Road states for the next day (server-provided) vs `computeRoadStates(stops_prev1, stops_prev2, ...)`

Any mismatch ⇒ a bug in OUR simulator (or an unresolved flag in
`RULES_ASSUMPTIONS.md` — record which flag explains the mismatch).

## Files

- `record_match.py` — standalone recorder client: connects to match server
  (or local test server), saves raw JSON per day to `records/<match>/<day>.json`.
  We need these raw records first; existing `test_games/*.json` contain only
  the problem statement, not moves/responses.
- `verify_day.cpp` — reads a record, replays it through `src/core/simulator`,
  prints PASS/FAIL per item above.

## Status

- [ ] record_match.py implemented
- [ ] verify_day.cpp implemented
- [ ] First recorded match verified (goal: 0 discrepancies)
- [ ] Each ❌ flag in RULES_ASSUMPTIONS.md resolved/updated
