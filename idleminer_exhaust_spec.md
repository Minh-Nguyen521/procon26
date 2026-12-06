# IdleMiner EXHAUST mode — research spec (no edits)

## Q1: Why IdleMiner leaves steps unused (binding constraints, solvers.hpp refs)

Guards inside IdleMiner::apply (struct @ solvers.hpp:1323-1415):

1. **IDLEM_MAX cap** (:1332-1334, loop bound :1368) — visit count hard-capped at 8
   regardless of idle window size or board fuel. With 60-110 idle steps and
   nearby dense spots, 8 visits often exhaust far less than the window. BINDING #1.
2. **Prize-density filter requires round trip NOT, only `d+1 <= day.steps-t2`**
   (:1375) — OK for settle, but every candidate must be UNTOUCHED by this agent
   (`mineTaken`, :1372) AND globally stocked (`stock[si]>0`, :1372). Once the
   nearby stocked pool drains, the loop breaks at :1379 even though idle steps
   remain. Per-agent dedup forbids MICRO-FARM LOOPS (same spot twice): server
   regen (verified: exceeds naive ceilings) makes revisits profitable, but
   mineTaken blocks them. BINDING #2.
3. **No revisit / partial-stock model** — stock decremented once per visit (:1394)
   and reset only on adopt (:1404-1408); a spot with maxStock>k consumed by k
   agents is treated gone for everyone else forever within the call.
   Understates what regen permits. BINDING #3.
4. **Fuel check implicit only** — :1385-1387 checks time (t2+cs<=day.steps) but
   the fuel cost `cf` is explicitly DISCARDED (`(void)cf`, :1386). Feasibility
   deferred entirely to the final `sim.simulate` gate (:1398). So fuel is NOT
   a pre-filter here; a fuel failure kills the whole dp (continue, :1399),
   losing all visits — conservative rejection, not a binding constraint per se,
   but wastes attempts on fuel-infeasible chains. SOFT BINDING #4.
5. **Acceptance gate** (:1400-1401): `portions > bestP && dayChains >= base`
   — fine, but combined with the single-shot full-chain construction, one
   infeasible hop anywhere aborts the entire tail batch (`break` :1391,1395
   outer-loop exits with `visits==0 -> continue`). BINDING #5 (batch all-or-nothing).
6. Pipeline note (rest_main.cpp:1479-1491): runs last, after
   EndOfDayOptimizer + SupplierTailOptimizer; StockOptimizer ordering means
   leftover stocked spots further away are what remain — distance growth
   steepens density, compounding #1/#2.

Net: cap #1 + dedup/revisit ban #2 + drained-local-pool #3 dominate; ~900
unspent fuel-steps confirm fuel is NOT the limiter mid-match — visits are.

## Q2: EXHAUST mode spec (patch, <70 lines in solvers.hpp)

Env: `IDLEM_EXHAUST=1` gates everything; defaults preserve current behavior.

1. **Dynamic visit cap** (:1368): replace `visits < maxVisits` with
   `visits < maxVisitsEff`, where
   `maxVisitsEff = exhaust ? min(IDLEM_HARD_CAP=64, idleT) : maxVisits`,
   scaled by fuel ratio: `if exhaust: maxVisitsEff *= clamp(F_rem/S_rem,1,4)`
   (F_rem = remaining team fuel budget / expected steps left). Simplest: cap
   64 when exhaust, else 8.
2. **Micro-farm revisits** (:1372): keep `mineTaken` (per-agent dedup: one
   serving per agent per spot per plan-build — server rule), but allow the
   SAME spot to be re-listed for OTHER agents, and re-loop an agent after a
   WAIT-equivalent gap when regen plausibly refilled: approximation — if
   `map->spots[si].maxStock > 1`, treat stock[si] as regenerating at
   +1 per `REGEN_GAP` steps (est. from day length; env `IDLEM_REGEN_GAP`,
   default 20). Concretely: track per-spot lastVisitT; candidate eligible if
   `stock[si] + (t2-lastVisitT)/REGEN_GAP > 0` (model only; sim gate validates).
3. **Fuel reserve relaxation**: IdleMiner has no explicit reserve; the EOD
   reserve lives in the MEET logic / planner, not here. In exhaust, final 2
   days (`dayDone+1 >= numDays-1` passed in via day struct or new param):
   no change needed in miner itself EXCEPT do not run trailing SupplierTail
   re-sync — instead let sim-time fuel burn ride to empty. Add flag
   `finalTwoDays` plumbed from rest_main.cpp:1479 condition; when set,
   suppress the SupplierTailOptimizer block (:1467-1475) and let IdleMiner
   consume the tank the tanker would otherwise ferry.
4. **Batch robustness** (#5): on sim failure, retry with the LAST half of
   appended moves removed (binary shrink: drop visits until sim ok or
   visits==0) instead of `continue` — salvages partial tails. Reuse
   salvage precedent ("accept-patch-only-if-sim-ok" ledger rule).

## Q3: Overnight fuel risk analysis

The low-tank-dawn guard is SupplierTailOptimizer (rest_main.cpp:1462-1475):
tops patrols at final cells so dawn harvest isn't fuel-starved. If EXHAUST
burns patrols to near-zero on non-final days:

- Interaction: STO appends trailing-idle tanker MEETs AFTER the mining
  stage only if IdleMiner ran before it — but pipeline order is
  EOD → STO → IdleMiner (rest_main.cpp:1467 then :1479). **IdleMiner runs
  AFTER the overnight top-up**, appending moves the MEET plan didn't account
  for. Two failure modes:
  (a) Patrol moves post-MEET → ends elsewhere than the topped-up cell →
      tanker credit wasted, patrol arrives at dawn hungry anyway.
  (b) Fuel spent on detour legs > MEET surplus → net negative if tomorrow's
      first leg is long (mountainous boards).
- Mitigations (include in patch):
  1. EXHAUST full-burn only in final 2 days (fuel value decays to zero
     endgame — the tank is a wasting asset; carrying it is pure loss).
  2. Mid-match: exhaust capped at `fuel_end >= fuel_at_arrival_leg_cost` —
     i.e., estimate tomorrow's dawn-leg cost from apToday tables and keep
     `dawnReserve = ap->fuel(endCell, nearestDawnSpotChain)` (already
     computable); skip candidates that would breach it.
  3. When STO improvements existed (tanker MEET booked), restrict mining to
     loops returning within `MEET_RADIUS` of the topped-up cell so the MEET
     stays valid, or re-run STO after mining (cheap: it's a tail append).
  Safest sequencing: reorder to EOD → IdleMiner → STO for exhaust days,
  letting the tanker re-plan around the new end positions.

## Verdict
Feasible. Primary win: lift IDLEM cap + permit regen-aware micro-loops +
partial-batch salvage. Keep dawnReserve mid-match; free-burn only final 2
days, and let STO re-run after mining.
