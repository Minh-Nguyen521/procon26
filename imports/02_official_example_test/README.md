# 02_official_example_test — Exact-match fixtures + real-problem self-consistency

## Reality check (2026-11-07)

- Our PDF (`2026_Procon_Problem VI.pdf`) contains NO per-step worked-example
  table (unlike the Japanese organizer's 行動詳細 supplement). Figures are
  illustrations only, embedded images not extractable.
- `test_games/` contains REAL official problems (予行演習, 1回戦, 準決勝,
  敗者復活戦, 決勝) with concrete parameters — but no recorded moves/responses.
  They give us ground truth for INPUT parsing, not output verification.

## Per-match parameters now confirmed from test_games

| Field | Example value | Resolves RULES_ASSUMPTIONS.md |
|---|---|---|
| `fuelLimits` | 40 | Question 6: F_max |
| `busyThreshold` / `jammedThreshold` | 1 / 2 | Question 7 |
| `daySteps` | [32,36,40,40,48] | Question 10 (steps per day) |
| `daySeconds` | [60,60,60,60,60] | Question 9 (response time) |
| `numTeams` | implied by teams len (2 in recordings — final rules said 9-10) | Question 8 |

Still unknown (need Q&A or server recording): layout parity, refill semantics,
collect-at-day-start, traffic move-counting, invalid-answer handling.

## Fixtures

1. `fixture_hand_verified.json` — 3×4 even-r hand-built scenario exercising:
   harvest dedup per (agent,spot,day), refuel-on-shared-road-cell with forced
   wait, traffic stops counting (WAIT + forced, not MOVE), fuel arithmetic,
   stock contention (single-visit saturation covered by harvest dedup).
   Expected values derived by hand; see `notes` in the JSON.
2. Real problems in `../../../test_games/` — used for loader + solver
   self-consistency smoke (plan produced by our solver must simulate OK).

## Files

- `test_official_example.cpp` — replay hand fixture through `simulateDay`,
  assert every expected field; then load each test_game problem, build a plan
  via the solver's planbuilder path, and assert `SimResult::ok`.

## Status

- [x] Worked example located → not available; hand-verified fixture instead
- [x] Fixture JSON written
- [x] C++ test written (runs in imports/, graduates to src/tests/ when green)
- [ ] Green run
