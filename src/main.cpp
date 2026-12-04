// main.cpp — Pipeline: load config, read match input, per-day:
//   APSP precompute -> role assignment (day 1 only) ->
//   Stage 1 greedy -> Stage 2 beam search -> Stage 3 SA/LNS -> emit plan.
// Input format (STDIO): line-based, then per-day markers. See parseInput().
#include "solver/config.hpp"
#include "solver/io_adapter.hpp"
#include <iostream>
#include <fstream>
#include <sstream>
#include <algorithm>

using namespace hexudon;

namespace {

GameMap parseMapBody(std::istream& in, int H, int W) {
    GameMap m;
    m.H = H; m.W = W; m.N = H * W;
    m.terrain.assign(m.N, Terrain::PLAIN);
    std::string tok;
    for (int i = 0; i < m.N; ++i) {
        in >> tok;
        // TEXT names AND official numeric cell codes. H2H root cause
        // (2026-11-26, cfg_05 8/10 rejects): the bridge sends the OFFICIAL
        // integer map (0=plain,1=road,2=mountain,3=pond) but only the text
        // names were recognized — every numeric token fell through and left
        // the whole board PLAIN, so the solver under-priced road/mountain
        // fuel (2 vs 1) and stepped through ponds; CoreSimulator validated
        // against the same fantasy map while the SERVER charged real prices:
        // patrols exhausted fuel mid-plan -> whole-day REJECT (rev -1) and,
        // because server fuel drains faster than modeled, every subsequent
        // day compounded (frozen dawn state). cf_05 day2 evidence: ag0 burned
        // 25 true fuel with 21 in the tank while our sim said 19/21.
        if (tok == "PLAIN" || tok == "P" || tok == "0") m.terrain[i] = Terrain::PLAIN;
        else if (tok == "MOUNTAIN" || tok == "M" || tok == "2") m.terrain[i] = Terrain::MOUNTAIN;
        else if (tok == "POND" || tok == "~" || tok == "3") m.terrain[i] = Terrain::POND;
        else if (tok == "ROAD" || tok == "R" || tok == "1") m.terrain[i] = Terrain::ROAD;
    }
    int numSpots; in >> numSpots;
    for (int i = 0; i < numSpots; ++i) {
        Spot s;
        in >> s.cell >> s.chain >> s.maxStock;
        m.spots.push_back(s);
    }
    m.numChains = 0;
    for (const auto& s : m.spots) m.numChains = std::max(m.numChains, s.chain + 1);
    int A; in >> A;
    for (int a = 0; a < A; ++a) { int c; in >> c; m.agentStartCells.push_back(c); }
    // FUELS (H2H bug #6): the bridge re-invokes the solver EVERY DAY and
    // sends carried fuel as a KEYWORD line right after positions (official
    // format: fuel does NOT reset overnight). Keyword avoids ambiguity
    // with the numeric F_max line that follows. Optional (back-compat):
    // absent -> empty vector -> callers assume F_max.
    {
        std::string peek;
        if (in >> peek) {
            if (peek == "FUELS") {
                for (int a = 0; a < A; ++a) { int f; in >> f; m.agentStartFuels.push_back(f); }
            } else {
                for (size_t i = 0; i < peek.size(); ++i) in.unget();
            }
        }
        // F_max (differential-audit D2, 2026-11-26): the integer AFTER the
        // FUELS line is the match fuelLimit. It used to fall into the day
        // loop's tag stream and get DISCARDED — Config kept its default 50,
        // so confirmed MEETs 'refilled' patrols to 50 on a 210-fuel board
        // (a downgrade!) and every cfg->F_max threshold (F_max/4, *3/4)
        // scaled to fiction. Optional for back-compat: absent -> keep 50.
        int fmax;
        if (in >> fmax) m.fuelLimit = fmax;
    }
    return m;
}

DayInfo parseDay(std::istream& in, int N) {
    DayInfo d;
    in >> d.steps;
    d.roadState.assign(N, RoadState::CLEAR);
    std::string tok; in >> tok; // "ROADSTATES" or "NONE"
    if (tok != "NONE") {
        // format: idx:state pairs until END
        while (in >> tok && tok != "END") {
            int idx = std::atoi(tok.c_str());
            in >> tok; // ':' separated? simplified: state token
            RoadState rs = (tok == "JAMMED" || tok == "2") ? RoadState::JAMMED
                        : (tok == "CROWDED" || tok == "1") ? RoadState::CROWDED
                                                           : RoadState::CLEAR;
            if (idx >= 0 && idx < N) d.roadState[idx] = rs;
        }
    }
    return d;
}

} // namespace

int main(int argc, char** argv) {
    std::string configPath = "config.json";
    if (argc > 1) configPath = argv[1];
    SolverConfig scfg;
    {
        std::ifstream f(configPath);
        if (f) { std::stringstream ss; ss << f.rdbuf(); scfg = loadSolverConfig(ss.str()); }
    }
    RuleVariant rules;
    rules.layout = scfg.offsetType;

    std::istream& in = std::cin;
    // Accept both formats: leading "MAP H W" (bench5/conv_replay style) and
    // bare "H W". Read the first token INTO A STRING then decide — multiple
    // unget() on an istream is UB (only ONE putback is guaranteed): ungetting
    // "32" twice silently set badbit and rejected every map whose H had more
    // than one digit (probe: "2 2" parsed, "32 32" did not).
    int H, W;
    {
        std::string first;
        in >> first;
        if (first == "MAP") {
            in >> H >> W;
        } else {
            // std::stoi unavailable (exceptions disabled): manual parse
            H = 0;
            for (char c : first) if (c >= '0' && c <= '9') H = H * 10 + (c - '0'); else { H = 0; break; }
            in >> W;
        }
    }
    if (!in || H <= 0 || W <= 0) {
        std::cerr << "[solver] bad or missing map header\n";
        return 1;
    }
    GameMap map = parseMapBody(in, H, W);
    Config cfg; // core unknowns: F_max, thresholds (TODO fill from final spec)
    // audit D2: bridge-sent fuelLimit overrides the fictional default 50 —
    // refill credit + all F_max-relative thresholds must use the REAL value.
    if (map.fuelLimit > 0) cfg.F_max = map.fuelLimit;
    HexGrid grid(map, rules.layout);
    static ApspTables ap; // 18MB — BSS, never on the stack

    int A = (int)map.agentStartCells.size();
    std::array<AgentType, MAX_AGENTS> types{};
    for (int a = 0; a < A; ++a) types[a] = AgentType::PATROL;

    std::vector<AgentState> states(A);
    for (int a = 0; a < A; ++a)
        states[a] = {map.agentStartCells[a],
                     (int)((size_t)a < map.agentStartFuels.size()
                           ? map.agentStartFuels[a] : cfg.F_max),
                     AgentType::PATROL};

    // ---- BOOT PRECOMPUTE (before any per-day clock starts) ----
    // Day 1 always has all-CLEAR roads (no traffic history), so the day-1 APSP
    // table can be built at startup; the day loop reuses it when states match.
    std::vector<int> apspDests;
    {
        apspDests.reserve(map.spots.size() + map.agentStartCells.size());
        for (const auto& s : map.spots) apspDests.push_back(s.cell);
        for (int c : map.agentStartCells) apspDests.push_back(c);
        std::sort(apspDests.begin(), apspDests.end());
        apspDests.erase(std::unique(apspDests.begin(), apspDests.end()), apspDests.end());
    }
    static ApspTables apBoot; // 18MB — BSS, never on the stack
    {
        DayInfo clearDay;
        clearDay.steps = 0;
        clearDay.roadState.assign(map.N, RoadState::CLEAR);
        apBoot.computeDestinations(grid, clearDay, apspDests);
    }
    auto allClear = [](const DayInfo& d) {
        for (RoadState rs : d.roadState) if (rs != RoadState::CLEAR) return false;
        return true;
    };

    auto emit = [&](const DayPlan& plan) {
        std::string out = serializePlanResponse(plan, 1);
        if (scfg.ioMode == SolverConfig::IoMode::STDIO) StdioAdapter::writeAll(out + "\n");
        else fprintf(stderr, "[rest] %s\n", out.c_str());
    };

    int dayNo = 0;
    bool assigned = false;
    std::string tag;
    while (in >> tag) {
        if (tag == "DAY") {
            ++dayNo;
            DayInfo day = parseDay(in, map.N);
            // Sparse APSP: destinations are spot cells + agent cells. Day 1 (all
            // CLEAR) reuses the boot-time table — no per-day clock spent.
            const ApspTables* apPtr;
            if (allClear(day)) {
                apPtr = &apBoot;
            } else {
                ap.computeDestinations(grid, day, apspDests);
                apPtr = &ap;
            }
            const ApspTables& apToday = *apPtr;

            long long budget = scfg.dailyBudgetMs;
            long long usable = budget - scfg.safetyBufferMs;
            TimeManager tmRole, tmSolve;
            EnergyWeights w = scfg.energyWeights();

            Schedule sched; sched.clear(A);
            DayEvaluation bestEv;

            // Stage 0: role assignment (once, before day 1).
            if (!assigned) {
                tmRole.start(std::chrono::milliseconds(scfg.roleAssignmentLimitMs));
                // HEXUDON_KINDS: externally-locked agent kinds (e.g. by the
                // official-server bridge) override the solver's own choice
                // — plans must match the server's locked role assignment.
                if (const char* forced = getenv("HEXUDON_KINDS")) {
                    int a = 0;
                    for (const char* p = forced; *p && a < A; ++p) {
                        if (*p == ',' || *p == ' ') continue;
                        types[a] = (*p == '1') ? AgentType::REFUEL
                                               : AgentType::PATROL;
                        states[a].type = types[a];
                        ++a;
                    }
                } else {
                    RoleAssigner<CoreSimulator> roleAssigner(map, grid, rules, cfg, apToday);
                    int K = roleAssigner.assign(states, day, types, scfg.tuning(), w, tmRole);
                    for (int a = 0; a < A; ++a)
                        states[a].type = types[a];
                    (void)K;
                }
            }

            tmSolve.start(std::chrono::milliseconds(usable));

            // Stage 1: constructive greedy.
            {
                RoleAssigner<CoreSimulator> ra(map, grid, rules, cfg, apToday);
                ra.setFuelPenalty(scfg.fuelPenalty);
                sched = ra.greedyRollout(states, day, types);
                auto ev = ra.evalSchedule(day, states, sched, types, w);
                if (ev.valid) bestEv = ev;
            }

            // Stage 2: macro-action beam search (until beam fraction).
            {
                TimeManager tmBeam;
                long long elapsed = tmSolve.elapsedMs();
                long long beamMs = usable * scfg.beamFractionPct / 100 - elapsed;
                if (beamMs > 10) {
                    tmBeam.start(std::chrono::milliseconds(beamMs));
                    BeamSearch<CoreSimulator> bs(map, grid, rules, cfg, apToday);
                    bs.weights_ = w;
                    bs.setFuelPenalty(scfg.fuelPenalty);
                    bs.fuelMargin_ = scfg.fuelReserveMargin;
                    DayEvaluation ev;
                    Schedule bsched = bs.run(states, day, types, sched,
                                             scfg.beamWidth, scfg.beamBranch, tmBeam, ev);
                    if (ev.valid && (!bestEv.valid || ev.energy > bestEv.energy)) {
                        bestEv = ev; sched = bsched;
                    }
                }
            }

            // Stage 3: SA / LNS (rest of budget minus safety buffer).
            {
                TimeManager tmSa;
                long long elapsed = tmSolve.elapsedMs();
                long long saMs = usable - scfg.safetyBufferMs - elapsed;
                if (saMs > 10 && bestEv.valid) {
                    tmSa.start(std::chrono::milliseconds(saMs));
                    Annealer<CoreSimulator> an(map, grid, rules, cfg, apToday);
                    an.weights_ = w;
                    an.setFuelPenalty(scfg.fuelPenalty);
                    an.fuelMargin_ = scfg.fuelReserveMargin;
                    an.setSeed(0xdeadbeefcafeULL + dayNo);
                    sched = an.runPortfolio(states, day, types, sched, bestEv,
                                             scfg.saStartTemp, scfg.saEndTemp, tmSa,
                                             scfg.saRestartCount);
                }
            }

            // Compile best schedule into the final DayPlan.
            PlanCompiler compiler;
            compiler.ap = &apToday; compiler.grid = &grid; compiler.map = &map; compiler.cfg = &cfg;
            DayPlan plan;
            bool compiled = compiler.compile(day, states, sched, types, plan);
            CoreSimulator cs;
            if (!compiled) {
                plan.perAgent.assign(A, {}); // safe fallback: no actions (forced wait)
            } else {
                SimResult r = cs.simulate(map, grid, rules, cfg, day, states, plan);
                if (!r.ok) {
                    // Graceful degradation (cfg_04B deadlock fix): a failed
                    // WHOLE-plan simulate used to void ALL agents' day (6
                    // identical frozen days while only 1 patrol stranded).
                    // Retry with per-agent salvage: keep the prefix of each
                    // agent's compiled path that the simulator still
                    // accepts — drop only the offending agent's tail.
                    DayPlan salvaged = plan;
                    bool changed = true;
                    while (changed && !cs.simulate(map, grid, rules, cfg, day,
                                                  states, salvaged).ok) {
                        changed = false;
                        // find the deepest planned move among agents and cut
                        // the busiest offender's tail (heuristic: the agent
                        // with most remaining steps is likeliest the illegal
                        // one — usually the fuel-stranded patrol)
                        int worstA = -1, worstSteps = -1;
                        for (int a = 0; a < A; ++a) {
                            int st = 0;
                            for (const Action& act : salvaged.perAgent[a])
                                st += (act.kind == Action::MOVE) ? 1 : act.k;
                            if (st > worstSteps) { worstSteps = st; worstA = a; }
                        }
                        if (worstA < 0 || worstSteps <= 0) break;
                        if (!salvaged.perAgent[worstA].empty()) {
                            salvaged.perAgent[worstA].pop_back();
                            changed = true;
                        }
                    }
                    if (cs.simulate(map, grid, rules, cfg, day, states, salvaged).ok)
                        plan = salvaged;
                    else
                        plan.perAgent.assign(A, {});
                }
            }
            // ---- End-of-day optimizer: position for tomorrow & avoid parking
            // on Road cells (cuts self-inflicted congestion). Patch + re-validate.
            {
                DayPlan patched = plan;
                EndOfDayOptimizer eod;
                eod.ap = &apToday; eod.grid = &grid; eod.map = &map; eod.cfg = &cfg;
                // remaining stock estimate: maxStock minus how many patrol cars
                // can plausibly harvest it today (upper bound); refine later.
                std::vector<int> stockLeft(map.spots.size());
                for (size_t si = 0; si < map.spots.size(); ++si)
                    stockLeft[si] = map.spots[si].maxStock;
                eod.apply(day, states, stockLeft, /*isDayLast=*/false, patched);
                SimResult r2 = cs.simulate(map, grid, rules, cfg, day, states, patched);
                if (r2.ok) plan = patched; // keep patch only if simulator accepts
            }
            // ---- TANKER SHADOW (cfg_01B forensics fix): our tanker parked
            // at a FIXED station 5 days straight while patrols clustered
            // 400+ cells away; they refused round-trips, ran dry, days
            // became fuel-illegal. P37's tanker shadows the fleet (136->6->
            // 58->6->291->408). SupplierTailOptimizer reuses the tanker's
            // trailing idle time to top patrols AT THEIR END CELLS — exactly
            // the mobile-serve policy, already implemented & battle-tested
            // (wash on fuel-rich LIVE5 = irrelevant there by design).
            // Gate TANKER_SHADOW=1 enables. DEFAULT OFF: cfg_04B A/B
            // (same config, same day): shadow ON 24/191, OFF 48/431 — the
            // trailing-idle top-up COMPETES with PROACTIVE_MEET for the
            // same tanker time and strands far-cluster patrols (near
            // clusters get refilled, far ones starve every day: signature
            // 3 patrols @ 30-39 fuel for days). PROACTIVE_MEET (mid-day,
            // position-aware) is the policy that composes with all clusters.
            {
                static const bool shadowOn = getenv("TANKER_SHADOW")
                                          && atoi(getenv("TANKER_SHADOW")) == 1;
                if (shadowOn) {
                    SupplierTailOptimizer sto;
                    sto.ap = &apToday; sto.grid = &grid; sto.map = &map; sto.cfg = &cfg;
                    DayPlan patched = plan;
                    if (sto.apply(day, states, types, rules, patched, cs)) {
                        SimResult r3 = cs.simulate(map, grid, rules, cfg, day, states, patched);
                        if (r3.ok) {
                            plan = patched;
                            if (getenv("TANKER_DEBUG"))
                                fprintf(stderr, "[solver] TANKER_SHADOW applied day %d\n", dayNo);
                        }
                    }
                }
            }
            SimResult rFinal = cs.simulate(map, grid, rules, cfg, day, states, plan);
            // FINAL_PLAN_DUMP: tees the exact emitted JSON + sim verdict to
            // stderr (bridged matches capture it via ours.log) so post-mortems
            // can bisect bridge encoding against the sim-validated plan.
            if (getenv("FINAL_PLAN_DUMP")) {
                fprintf(stderr, "[fpd] day=%d ok=%d err=%d\n", dayNo,
                        (int)rFinal.ok, (int)rFinal.errorCode);
                fprintf(stderr, "[fpd] %s\n", serializePlanResponse(plan, 1).c_str());
            }
            if (rFinal.ok) for (int a = 0; a < A; ++a) states[a] = rFinal.endStates[a];
            else plan.perAgent.assign(A, {});
            emit(plan);
        }
    }
    return 0;
}
