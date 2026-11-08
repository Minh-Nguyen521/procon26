# 04_plan_polish — Iterative improvement of the best plan

Source: procon37kyogi `hexa/improve.py` + `allocate.py`.

## Algorithm (adapted to our DayPlan)

Repeat until day budget expires (use existing `TimeManager`):

1. From current best plan, extract per-agent visit sequence (spots hit, in order).
2. Try ONE local move at a time:
   - transfer: remove one shop visit from car A, give to car B
   - swap: exchange a shop between two cars
   - insert: add an unvisited shop into a car's route
   - remove: drop a shop visit (skip)
   - reorder: change position of one visit within a route (incl. WAIT placement)
3. Rebuild plan via `planbuilder.hpp`, re-score with FULL `simulateDay`
   (not an estimate — traffic interactions and spot contention must show up in score).
4. Accept iff lexicographic `Score` strictly improves; adaptive restart:
   after K consecutive failures increase shake (reuse SA machinery in solvers.hpp),
   reset after any acceptance.

Key property from source repo: works on ANY starting plan — greedy, beam,
or SA output — because it re-scores from scratch.

## Notes

- Our SA/LNS in solvers.hpp already does neighborhood moves; the win here is
  (a) operating on the macro "shop sequence" level, not micro-actions,
  (b) guaranteed accept-only-improvement with best-so-far retention,
  (c) runs alongside the portfolio candidate from 03.
- Keep best plan copy; on timeout always return best-so-far.

## Status

- [ ] Extract visit-sequence representation <-> DayPlan conversion
- [ ] Neighborhood operators (transfer/swap/insert/remove/reorder)
- [ ] Polish loop wired to TimeManager
- [ ] Bench on test_games problems vs beam+SA alone
