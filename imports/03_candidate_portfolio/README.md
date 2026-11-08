# 03_candidate_portfolio — Diverse candidate plans + fixed submit priority

Source: procon37_kyogi_public (3rd place): `engine/candidates/`
(`balanced_*`, `coverage_*`, `bowls*`) + `PACKAGE_PRIOR` in client.py.
Also from procon37kyogi: always include a greedy plan as a guaranteed floor.

## Design for our client (`src/solver/` + rest_main.cpp)

Run N candidate builders within the day budget, each producing a full
DayPlan (ours: patrol assignment incl. refuel coordination):

| Priority | Candidate | Rationale |
|---|---|---|
| 1 | Greedy floor (current constructive greedy, no fancy search) | Never worse than baseline; protects against beam/SA bugs |
| 2 | Bowls-max: beam search tuned for totalPortions | Wins ties broken by criteria 3 |
| 3 | Coverage: beam search tuned for distinctChains/sumDailyDistinct | Criteria 1&2 dominate |
| 4 | Best-of-polish (see 04_plan_polish) applied to winner of 2/3 | Extra gains |

Compare candidates with the existing lexicographic `Score` (do NOT merge
into one weighted number — see procon37kyogi design notes).

Submit repeatedly during the answer window: resubmit whenever a strictly
better candidate appears (last valid answer wins per rules).

## Status

- [ ] Candidate builder interface extracted from solvers.hpp (currently monolithic)
- [ ] 3 candidate configs defined via SolverTuning
- [ ] Fixed priority order in rest client
- [ ] Resubmit-on-improvement loop in rest_main.cpp
