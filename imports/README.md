# imports/ — Techniques borrowed from other PROCON37 teams

Code and ideas ported/adapted from external repos, kept separate from `src/`.
Nothing here is wired into the main build until proven, then merged deliberately.

Sources:
- [procon37kyogi](https://github.com/yss19411208/procon37kyogi) (pure Python, server-verified simulator)
- [procon37_kyogi_public](https://github.com/nitsc-proclub/procon37_kyogi_public) (3rd place, C++ portfolio + LAN relay)
- [KabutoEbi/Procon37_Kyogi](https://github.com/KabutoEbi/Procon37_Kyogi) (C++ + visualizer + match logs)
- [kitsune-nyo/procon37](https://github.com/kitsune-nyo/procon37) (minimal beam search)

## Folders

| Folder | Technique | Source repo | Value |
|---|---|---|---|
| `01_server_verify/` | Replay server responses vs our simulator, diff every day (positions, fuel, road states); mismatch = our bug | procon37kyogi `verify.py` | Highest — proves/refutes every ❌ flag in `RULES_ASSUMPTIONS.md` |
| `02_official_example_test/` | Exact-match our simulator against the organizer's published worked example (per-step coordinate/fuel table) | procon37kyogi `test_official_example.py` | Highest — free correctness oracle without server binary |
| `03_candidate_portfolio/` | Run multiple diverse candidate plans (balanced / coverage / bowls-first), fixed submit priority, greedy plan always included as floor | kyogi_public `engine/candidates/` + `PACKAGE_PRIOR` | High — robustness under pressure |
| `04_plan_polish/` | Take best plan, try 1-piece perturbations (transfer shop / swap / insert / drop), accept only if full sim re-run scores higher | procon37kyogi `improve.py` | High — cheap score gains on top of beam+SA |
| `05_visualizer/` | Browser viewer: step slider, fuel gauges, click road cell to see traffic computation | KabutoEbi `visualizer/`, procon37kyogi `viewer/` | Medium — debugging tool |

Note: `06_history_relay` (dual clients sharing history via LAN relay, from
3rd place team) was dropped — we compete on a single machine, no failover needed.

## Adoption order

1. `02` ✅ (done — `official_example` test, 5/5 green in CTest)
2. `01` (once we have any server / recorded match with moves)
3. `04` (score gain, pure C++ addition)
4. `03` (client-side restructure)
5. `05` (browser viewer)

## Integration rule

Each folder is self-contained. When a technique is validated it graduates:
move the code into `src/` (properly adapted to our `SimResult`/`Score`/`TimeManager`),
add tests in `src/tests/`, and delete the folder here.
