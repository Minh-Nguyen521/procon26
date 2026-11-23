// bench5.cpp — 5-day chained simulation: measures multi-day impact of params.
// Usage: bench5 <old|new> <iters> <restarts> <fuel_penalty> < input
#include "solver/config.hpp"
#include "solver/hex_graph.hpp"
#include "solver/solvers.hpp"
#include "solver/simulator_bridge.hpp"
#include <iostream>
#include <algorithm>
#include <optional>

using namespace hexudon;


int main(int argc, char** argv) {
    std::string MODE = argc > 1 ? argv[1] : "new";
    long long ITERS  = argc > 2 ? atoll(argv[2]) : 60000;
    int RESTARTS     = argc > 3 ? atoi(argv[3]) : 4;
    if (getenv("SA_RESTARTS")) RESTARTS = atoi(getenv("SA_RESTARTS"));
    int FP           = argc > 4 ? atoi(argv[4]) : 10;
    // env override (paired_ab passes arms via env; FUEL_PENALTY mirrors the
    // live knob exposed in solver/config.hpp)
    if (getenv("FUEL_PENALTY")) FP = atoi(getenv("FUEL_PENALTY"));

    int H, W; std::cin >> H >> W;
    GameMap map; map.H=H; map.W=W; map.N=H*W;
    map.terrain.assign(map.N, Terrain::PLAIN);
    std::string tok;
    for (int i = 0; i < map.N; ++i) {
        std::cin >> tok;
        if (tok=="MOUNTAIN"||tok=="M") map.terrain[i]=Terrain::MOUNTAIN;
        else if (tok=="POND"||tok=="~") map.terrain[i]=Terrain::POND;
        else if (tok=="ROAD"||tok=="R") map.terrain[i]=Terrain::ROAD;
    }
    int ns; std::cin >> ns;
    for (int i = 0; i < ns; ++i) { Spot s; std::cin >> s.cell >> s.chain >> s.maxStock; map.spots.push_back(s); }
    map.numChains=0; for (auto&s:map.spots) map.numChains=std::max(map.numChains,s.chain+1);
    int A; std::cin >> A;
    for (int a = 0; a < A; ++a) { int c; std::cin >> c; map.agentStartCells.push_back(c); }

    Config cfg; cfg.F_max=(getenv("BENCH_FMAX")?atoi(getenv("BENCH_FMAX")):203);
    // optional trailing token: "<Fmax>". Past A/B runs silently assumed F=203,
    // which badly mis-set AUTO_K on the F40/80/100 quadrants; converters now
    // emit it. Read failure (old-format input) keeps the default.
    if (!getenv("BENCH_FMAX")) {
        long long fpeek;
        if (std::cin >> fpeek && fpeek >= 1 && fpeek <= 10000) cfg.F_max = (int)fpeek;
    }
    RuleVariant rules; rules.layout = HexLayout::EVEN_R;
    HexGrid grid(map, rules.layout);
    static ApspTables ap;
    {
        std::vector<int> dests;
        for (auto&s:map.spots) dests.push_back(s.cell);
        for (int c:map.agentStartCells) dests.push_back(c);
        std::sort(dests.begin(),dests.end());
        dests.erase(std::unique(dests.begin(),dests.end()),dests.end());
        DayInfo clr; clr.steps=0; clr.roadState.assign(map.N,RoadState::CLEAR);
        ap.computeDestinations(grid, clr, dests);
    }

    // ---- Pass-through via-table: mirror rest_main's wiring. Its absence
    // silently disabled pass-through mining in every offline A/B while
    // production used it — h2h on generated maps under-scored us on
    // portions precisely where spot-grazing matters most.
    std::vector<int8_t> viaTbl;
    int viaNS = (int)map.spots.size();
    if (viaNS <= 64) {
        viaTbl.assign((size_t)viaNS * 64, 0);
        auto spotAt = [&](int cell) {
            for (int i = 0; i < viaNS; ++i)
                if (map.spots[i].cell == cell) return i;
            return -1;
        };
        for (int i = 0; i < viaNS; ++i) {
            for (int j = 0; j < viaNS; ++j) {
                if (i == j) continue;
                int u = map.spots[i].cell, v = map.spots[j].cell;
                if (ap.steps(u, v) < 0) continue;
                int cnt = 0;
                while (u != v) {
                    int h = ap.hop(u, v);
                    if (h < 0) break;
                    u = h;
                    if (u == v) break;
                    int k = spotAt(u);
                    if (k >= 0 && k != i && k != j) ++cnt;
                }
                viaTbl[(size_t)i * 64 + j] = (int8_t)std::min(cnt, 100);
            }
        }
    } else {
        viaNS = 0;
    }

    std::vector<AgentState> states(A);
    for (int a = 0; a < A; ++a) states[a] = {map.agentStartCells[a], cfg.F_max, AgentType::PATROL};
    std::array<AgentType,MAX_AGENTS> types{};

    // pre-read ALL days FIRST so role assignment + horizon know real lengths
    struct DayEntry { int steps; std::vector<RoadState> road; };
    std::vector<DayEntry> allDays;
    {
        std::string t2;
        while (std::cin >> t2) {
            if (t2 != "DAY") continue;
            int st; std::cin >> st;
            DayEntry de; de.steps = st; de.road.assign(map.N, RoadState::CLEAR);
            std::cin >> t2;
            if (t2 != "NONE") {
                while (std::cin >> t2 && t2 != "END") {
                    int idx = std::atoi(t2.c_str()); std::string stt; std::cin >> stt;
                    RoadState rs = (stt=="JAMMED"||stt=="2")?RoadState::JAMMED
                                 :(stt=="CROWDED"||stt=="1")?RoadState::CROWDED:RoadState::CLEAR;
                    if (idx>=0 && idx<map.N) de.road[idx]=rs;
                }
            }
            allDays.push_back(de);
        }
    }

    {
        TimeManager tm; tm.start(std::chrono::milliseconds(200));
        RoleAssigner<CoreSimulator> ra(map,grid,rules,cfg,ap);
        int KK = ra.assign(states, DayInfo{}, types, SolverTuning(), EnergyWeights(), tm);
        if (getenv("PROD_ASSIGN")) {
            // MIRROR the rest_main boot path: assignTwoDay + short-fuel
            // override v2. The default one-day assign() picks K=A (no
            // refuelers) on fuel-tight boards like 145b — benching a
            // fuel-starved strawman (daily 105 vs live 195). Set PROD_ASSIGN=1
            // when A/B-ing changes meant for live play.
            DayInfo d1; d1.steps = allDays.empty() ? 100 : allDays[0].steps;
            d1.roadState.assign(map.N, RoadState::CLEAR);
            DayInfo d2; d2.steps = allDays.size() > 1 ? allDays[1].steps : d1.steps;
            d2.roadState.assign(map.N, RoadState::CLEAR);
            ra.setFuelPenalty(FP);
            KK = ra.assignTwoDay(states, d1, d2, types, SolverTuning(), EnergyWeights(), tm);
            long long totalSteps = 0;
            for (const DayEntry& de : allDays) totalSteps += de.steps;
            long long demandPerPatrol = (totalSteps * 3 / 2) / std::max(1, KK);
            if (KK >= A && demandPerPatrol > (long long)cfg.F_max) {
                KK = A - 1;
                RoleAssigner<CoreSimulator>::fillTypes(types, A, KK);
            }
            fprintf(stderr, "PROD_ASSIGN (two-day + short-fuel v2) K=%d\n", KK);
        }
        if (getenv("FULLMATCH_ASSIGN")) {
            std::vector<DayInfo> dw;
            for (const DayEntry& de : allDays) { DayInfo d; d.steps = de.steps; d.roadState.assign(map.N, RoadState::CLEAR); dw.push_back(d); }
            RoleAssigner<CoreSimulator> raFm(map,grid,rules,cfg,ap);
            raFm.setFuelPenalty(FP);   // without this the eval ignores fuel bleed
            TimeManager tm2; tm2.start(std::chrono::milliseconds(5000));
            KK = raFm.assignFullMatch(states, dw, types, SolverTuning(), EnergyWeights(), tm2);
            fprintf(stderr, "FULLMATCH K=%d\n", KK);
        }
        if (getenv("FORCE_K")) { KK = atoi(getenv("FORCE_K"));
            RoleAssigner<CoreSimulator>::fillTypes(types, A, KK); }
        else if (getenv("AUTO_K")) {
            // verified K formula (day1+day2 sweeps): chain-coverage floor
            // (~4.5 fresh chains/patrol/day) x fuel ceiling (share of total
            // demand vs tank with 1.6x nightly-refueler headroom).
            long long totSteps = 0;
            for (const DayEntry& de : allDays) totSteps += de.steps;
            int Kcov = A - (A + 4) / 5;
            // A6 sweep (melee seed777 000/002/006/045): K5 >= K4 on 4/5
            // boards (only 033 mildly preferred K4, -3) — default to 5.
            if (A == 6) Kcov = 5;
            // A7: K=5 wins when patrol demand is moderate (FINAL +5 daily,
            // gen lf_02 +26 / lf_11 +48 portions) but LOSES when fuel is
            // razor-tight (lf_01 F=47: 149->146 daily at K=5) — very tight
            // boards want the extra refueler for rendezvous redundancy.
            // Boundary: >2.5 tanks of demand per patrol -> stay at 4.
            if (A >= 6) Kcov = std::min(Kcov, 5);
            // near-zero-refuel: whole-match demand per patrol at K=A-1 fits
            // in one tank -> go all-but-one patrol. Melee seed777 A7-rich
            // sweep: 037 K6 431 vs K5 381, 021 K6 343 vs K5 298 portions.
            // Tight A6 (045 F39) shows K6 catastrophic (95 vs 160) — the
            // one-tank guard excludes exactly those boards.
            if (A >= 6
                && (long long)totSteps * 3 / 2 / std::max(1, A - 1)
                       <= (long long)cfg.F_max)
                Kcov = A - 1;
            if (A >= 6 && (long long)totSteps * 3 / 2 / std::max(1, Kcov)
                          > (long long)cfg.F_max * 5 / 2)
                Kcov = std::min(Kcov, 4);
            int Kfuel = (int)((totSteps * 3 / 2)
                        / std::max((long long)1, (long long)cfg.F_max * 8 / 10));
            Kfuel = std::min(Kfuel, A);
            // Fuel-rich boards (whole-match demand well under one tank per
            // patrol): refuelers are dead weight — the Kfuel floor of 1 was
            // shrinking K below the COVERAGE optimum (h2h gen_000: F=771
            // chose K=1 while asahikawa ran K=2 and doubled our servings).
            // When one patrol's demand fits in one tank, trust Kcov.
            long long perPatrolDemand = totSteps * 3 / 2 / std::max(1, Kcov);
            if (perPatrolDemand <= (long long)cfg.F_max) Kfuel = Kcov;
            int K = std::min(Kcov >= 1 ? Kcov : A, std::max(1, Kfuel));
            if (A >= 2) K = std::min(K, A - 1);
            if (K < 1) K = std::max(1, A - 1);
            RoleAssigner<CoreSimulator>::fillTypes(types, A, K);
            KK = K;
            fprintf(stderr, "AUTO_K: chains=%d totSteps=%lld F_max=%d -> K=%d\n",
                    map.numChains, totSteps, cfg.F_max, K);
        }
        fprintf(stderr, "bench5 roles: %d patrol (steps in DayInfo{} = 0)\n", KK);
        for (int a=0;a<A;++a) states[a].type=types[a];
    }
    EnergyWeights w;
    if (getenv("W_CHAIN")) w.wChain = atoll(getenv("W_CHAIN"));
    if (getenv("W_DAILY")) w.wDailyChain = atoll(getenv("W_DAILY"));
    if (getenv("W_UDON")) w.wUdon = atoll(getenv("W_UDON"));
    if (getenv("W_ROAD_JAM")) w.wRoadJamRisk = atoll(getenv("W_ROAD_JAM"));
    if (getenv("W_ROAD_STOPS")) w.wRoadStops = atoll(getenv("W_ROAD_STOPS"));
    // end-game daily-chain targeting: on the last ENDGAME_DAYS days, boost
    // wDailyChain and/or shrink wUdon so SA/polisher favor daily chain
    // diversity over raw portions (criterion 2 >> 3). Kept env-gated for A/B.
    EnergyWeights wBase = w; // non-endgame profile
    int EG_DAYS = getenv("ENDGAME_DAYS") ? atoi(getenv("ENDGAME_DAYS")) : 2;  // default mirrors live
    long long EG_WDAILY = getenv("ENDGAME_W_DAILY") ? atoll(getenv("ENDGAME_W_DAILY")) : 400000;
    int EG_UDON_DIV = getenv("ENDGAME_UDON_DIV") ? atoi(getenv("ENDGAME_UDON_DIV")) : 1;
    double EG_BIAS = getenv("ENDGAME_BIAS") ? atof(getenv("ENDGAME_BIAS")) : 1.5;
    int LA = argc > 5 ? atoi(argv[5]) : 0; // lookahead discount percent (0=off)
    int HORIZON = getenv("HORIZON") ? atoi(getenv("HORIZON")) : 0; // future days in horizonScore
    long long totPortions=0, totDailyTypes=0; long long totChMask=0;
    std::bitset<1024> matchMask; // chains collected so far this MATCH
    CoreSimulator cs;
    // research #6: Park-then-Re-SA — end-of-day short SA on tomorrow's plan
    // from the parked end-states; next morning it competes with the greedy
    // anchor as a warm-start seed (gate PARK_RESA=1).
    std::optional<Schedule> warmNext;

    int dayNo=0;
    for (const DayEntry& de : allDays) {
        ++dayNo;
        int steps = de.steps;
        // per-day weight profile: end-game shift on the tail days
        int daysLeft = (int)allDays.size() - dayNo; // days after today
        bool endgame = EG_DAYS > 0 && daysLeft < EG_DAYS;
        // mid-match daily boost (mirrors rest_main): once criterion-1 is
        // >=90% locked, every further chain visit is worth pure criterion-2
        // value — boost wDailyChain for ALL remaining days, not just tail.
        bool midDaily = !endgame && EG_WDAILY > 0
                        && getenv("MID_DAILY_BOOST")
                        && (int)matchMask.count() * 10 >= map.numChains * 9;
        if (endgame || midDaily) {
            w = wBase;
            if (EG_WDAILY > 0) w.wDailyChain = EG_WDAILY;
            if (EG_UDON_DIV > 1) w.wUdon /= EG_UDON_DIV;
        } else {
            w = wBase;
        }
         double biasToday = endgame ? EG_BIAS : 1.0;
         // fuel endgame decay (mirror rest_main proton37-port): FP -> 0 across
         // the final EG_DAYS days; leftover fuel is worthless at match end.
         int fpToday = FP;
         if (endgame && !getenv("FUEL_DECAY_OFF"))
             fpToday = FP * daysLeft / std::max(1, EG_DAYS);
         DayInfo day; day.steps=steps; day.roadState=de.road;
         // Per-day APSP rebuild when roads are jammed/crowded (mirrors
         // rest_main): the boot table is CLEAR-only, so plans compiled
         // against it on jammed days exceed the step budget (SIM FAIL
         // NOT_ENOUGH_STEPS cascade froze every post-jam day in the
         // roads-enabled bench — HEX_TRAFFIC_PLAN A/B was unmeasurable).
         static ApspTables apJam;
         const ApspTables* apPtr = &ap;
         bool anyBad = false;
         for (RoadState rs : day.roadState) if (rs != RoadState::CLEAR) { anyBad = true; break; }
         if (anyBad) {
             std::vector<int> dests;
             for (auto&s:map.spots) dests.push_back(s.cell);
             for (int c:map.agentStartCells) dests.push_back(c);
             std::sort(dests.begin(),dests.end());
             dests.erase(std::unique(dests.begin(),dests.end()),dests.end());
             apJam.computeDestinations(grid, day, dests);
             apPtr = &apJam;
         }
         const ApspTables& apToday = *apPtr;
         RoleAssigner<CoreSimulator> ra(map,grid,rules,cfg,apToday);
          ra.setFuelPenalty(fpToday);
          ra.setDayPhaseBias(biasToday);
          double prog = allDays.empty() ? 0.0 : (double)(dayNo - 1) / (double)allDays.size();
          ra.setMatchProgress(prog);
          ra.setViaTable(viaTbl, viaNS);
          if (getenv("MATCH_MASK")) ra.setMatchCollected(matchMask);
        Schedule sched = ra.greedyRollout(states, day, types);
        DayEvaluation ev = ra.evalSchedule(day, states, sched, types, w);
        // research #7 prototype: two-phase planner — phase 1 partitions
        // chains among patrols (Voronoi by start cell to chain centroid),
        // phase 2 rolls out RESTRICTED to the partition. Competes with the
        // free greedy anchor; winner feeds beam/SA. HEX_TWO_PHASE=1 gates.
        if (getenv("HEX_TWO_PHASE") && atoi(getenv("HEX_TWO_PHASE")) == 1
            && ev.valid) {
            int nPat = 0, patIdx[MAX_AGENTS];
            for (int a = 0; a < A; ++a)
                if (types[a] == AgentType::PATROL) patIdx[nPat++] = a;
            if (nPat >= 2) {
                // chain -> nearest patrol by start-cell distance
                static std::vector<std::bitset<1024>> part;
                part.assign(A, {});
                std::vector<int> chainCnt(A, 0);
                for (auto& s : map.spots) {
                    int sx = s.cell % map.W, sy = s.cell / map.W;
                    int bestA = -1; long long bestD = LLONG_MAX;
                    for (int k = 0; k < nPat; ++k) {
                        int a = patIdx[k];
                        int ax = states[a].cell % map.W, ay = states[a].cell / map.W;
                        long long dd = (ax-sx)*(long long)(ax-sx) + (ay-sy)*(long long)(ay-sy);
                        if (dd < bestD) { bestD = dd; bestA = a; }
                    }
                    if (bestA >= 0 && !part[bestA].test(s.chain)) {
                        part[bestA].set(s.chain); ++chainCnt[bestA];
                    }
                }
                bool balanced = true;
                for (int k = 0; k < nPat; ++k)
                    if (chainCnt[patIdx[k]] == 0) balanced = false;
                if (balanced) {
                    ra.setChainPartition(&part, A);
                    Schedule rSched = ra.greedyRollout(states, day, types);
                    ra.clearChainPartition();
                    DayEvaluation rev = ra.evalSchedule(day, states, rSched, types, w);
                    if (rev.valid) {
                        // lexicographic compare (chains > portions > energy)
                        auto lexKey = [](const DayEvaluation& e) {
                            return std::make_tuple((int)e.dayChains.count(), e.portions, e.energy);
                        };
                        if (lexKey(rev) > lexKey(ev)) {
                            ev = rev; sched = rSched;
                            fprintf(stderr, "  TWO_PHASE adopted day %d\n", dayNo);
                        }
                    }
                }
            }
        }
        // research #6: compete the parked Re-SA warm seed against the
        // greedy anchor — beam/SA then refine whichever wins.
        if (warmNext.has_value() && ev.valid) {
            DayEvaluation evW = ra.evalSchedule(day, states, *warmNext, types, w);
            if (evW.valid && evW.energy > ev.energy) {
                ev = evW; sched = *warmNext;
                fprintf(stderr, "  RESA warm-start adopted day %d\n", dayNo);
            }
        }
        std::optional<Schedule> beamSched;
         {
            // beam budget knob: BEAM_MS (fixed ms, default 300). The SA
            // phase consumes the ITERATION budget independently, so this
            // ratio is what A/Bs the anchor->beam->SA split.
            int beamMs = getenv("BEAM_MS") ? atoi(getenv("BEAM_MS")) : 300;
            // beam params env-gated (was hardcoded 64/6): lets the sweep
            // harness A/B beam_width / beam_branch offline.
            int bw = getenv("BEAM_WIDTH") ? atoi(getenv("BEAM_WIDTH")) : 64;
            int bb = getenv("BEAM_BRANCH") ? atoi(getenv("BEAM_BRANCH")) : 6;
            TimeManager tmB; tmB.start(std::chrono::milliseconds(beamMs));
            BeamSearch<CoreSimulator> bs(map,grid,rules,cfg,apToday);
            bs.weights_=w; bs.setFuelPenalty(fpToday); bs.setViaTable(viaTbl, viaNS);
            bs.setMatchProgress(prog);
            if (getenv("MATCH_MASK")) bs.setMatchCollected(matchMask);
            DayEvaluation bev;
            Schedule bsc = bs.run(states, day, types, sched, bw, bb, tmB, bev);
            if (bev.valid && (!ev.valid || bev.energy > ev.energy)) { ev=bev; sched=bsc; beamSched = bsc; }
        }
        if (ev.valid) {
            Annealer<CoreSimulator> an(map,grid,rules,cfg,apToday);
            an.weights_=w; an.setFuelPenalty(fpToday);
            // BENCH_SEED: replicate control for sweep --repeats (paired A/B:
            // same seed set => only the swept param differs, killing SA noise)
            an.setSeed(getenv("BENCH_SEED") ? atoll(getenv("BENCH_SEED")) + dayNo : 777 + dayNo);
            an.setViaTable(viaTbl, viaNS);
            an.setMatchProgress(prog);
            if (getenv("MATCH_MASK")) an.setMatchCollected(matchMask);
            if (MODE=="old") sched = an.runCapped(states, day, types, sched, ev, 800.0, 5.0, ITERS);
            else if (MODE=="wclock") {
                // Wall-clock parallel-portfolio mode: mirrors LIVE exactly —
                // TimeManager budget in ms + runPortfolio (parallel K chains +
                // class sweep per restart). SA_RESTARTS env / RESTARTS argv
                // set the restart count; SA_MS env sets the wall budget
                // (default 5000ms/day ~ live's 40s scaled for bench pace).
                // Non-deterministic by design (CRN impossible) — paired_ab
                // verdicts must rely on n>=25 pairs, expect wider CIs.
                int saMs = getenv("SA_MS") ? atoi(getenv("SA_MS")) : 5000;
                TimeManager tmS;
                tmS.endBy(std::chrono::steady_clock::now()
                          + std::chrono::milliseconds(saMs));
                sched = an.runPortfolio(states, day, types, sched, ev,
                                        endgame ? std::min(800.0, 300.0) : 800.0, 5.0,
                                        tmS, RESTARTS);
            }
            else sched = an.runPortfolioCapped(states, day, types, sched, ev,
                                               endgame ? std::min(800.0, 300.0) : 800.0, 5.0,
                                               ITERS, RESTARTS);
        }
        // multi-day horizon: compare beam-best vs SA-best over the REMAINING
        // days (today simulated exactly + future greedy rollouts). Picks the
        // plan whose end-states keep the WHOLE match productive, not just today.
        if (HORIZON > 0 && beamSched.has_value()
            && (size_t)dayNo <= allDays.size()) {
            std::vector<DayInfo> fut;
            for (int d2 = dayNo; d2 < (int)allDays.size() && d2 < dayNo + HORIZON; ++d2) {
                DayInfo fd; fd.steps = allDays[d2].steps; fd.roadState = allDays[d2].road;
                fut.push_back(fd);
            }
            long long hsBeam = ra.horizonScore(day, states, *beamSched, types, fut, w, ra);
            long long hsSA   = ra.horizonScore(day, states, sched, types, fut, w, ra);
            if (hsBeam > hsSA) {
                fprintf(stderr, "HORIZON day %d: beam beats SA (%lld vs %lld)\n", dayNo, hsBeam, hsSA);
                sched = *beamSched;
            }
        }
        // legacy exploit 3 (1-day discounted lookahead), kept for comparison
        if (LA > 0 && beamSched.has_value()) {
            DayInfo tomorrow; tomorrow.steps = steps; tomorrow.roadState = day.roadState;
            long long laBeam = ra.lookaheadEnergy(day, states, *beamSched, types, tomorrow, w);
            long long laSA   = ra.lookaheadEnergy(day, states, sched, types, tomorrow, w);
            // discounted comparison: prefer SA best only if it doesn't lose
            // more than LA% of its lookahead advantage vs beam's
            if (laBeam > laSA && (laBeam - laSA) > (ev.energy) * LA / 100) {
                sched = *beamSched;
            }
        }
        // ExactPolisher (R8): exhaustive tail re-substitution, compound
        // 2-4-opt neighborhoods the SA cannot compose. Deadline-bounded.
        if (getenv("EXACT_POLISH") && atoi(getenv("EXACT_POLISH")) == 1) {
            ExactPolisher ep;
            TimeManager tmE;
            tmE.start(std::chrono::milliseconds(
                getenv("EXACT_MS") ? atoi(getenv("EXACT_MS")) : 400));
            sched = ep.polish(sched, ra, day, states, types, w, tmE);
        }
        // imports/04 plan polish: macro-level moves re-scored with the REAL
        // simulator; accept-only-if-strictly-better. Gate: POLISH_MS env.
        if (getenv("POLISH_MS")) {
            PlanPolisher pp; pp.bind(&apToday,&grid,&map,&cfg);
            TimeManager tmP; tmP.start(std::chrono::milliseconds(atoi(getenv("POLISH_MS"))));
            sched = pp.polish(sched, ra, day, states, types, w, tmP);
            if (getenv("EXHAUSTIVE_SWEEP")
                && atoi(getenv("EXHAUSTIVE_SWEEP")) == 1) {
                TimeManager tmX; tmX.start(std::chrono::milliseconds(
                    getenv("SWEEP_MS") ? atoi(getenv("SWEEP_MS")) : 2000));
                sched = ExhaustivePolisher::sweep(sched, ra, day, states, types, w, tmX);
            }
        }
        // Kyogi port (joint_neighborhood idea): consider DEFERRING the tail
        // GOTO_SPOT macros of today — the same chain is usually collectible
        // tomorrow, and skipping the tail frees fuel/steps that often nets a
        // better multi-day total. Candidate = today's schedule minus each
        // patrol's final GOTO_SPOT; judged by horizonScore over remaining days
        // (dropped chains are re-earnable, position preservation matters).
        if (getenv("HORDROP") && beamSched.has_value() && (size_t)dayNo <= allDays.size()) {
            std::vector<DayInfo> fut;
            for (int d2 = dayNo; d2 < (int)allDays.size() && d2 < dayNo + 2; ++d2) {
                DayInfo fd; fd.steps = allDays[d2].steps; fd.roadState = allDays[d2].road;
                fut.push_back(fd);
            }
            Schedule drop = sched;
            int dropped = 0;
            for (int a = 0; a < A; ++a) {
                if (types[a] != AgentType::PATROL) continue;
                // find LAST goto macro; schedule order = travel order
                for (int i = drop.len[a] - 1; i >= 0; --i)
                    if (drop.macro[a][i].kind == MacroKind::GOTO_SPOT) {
                        for (int k = i; k + 1 < drop.len[a]; ++k) drop.macro[a][k] = drop.macro[a][k+1];
                        drop.len[a]--; ++dropped; break;
                    }
            }
            if (dropped > 0) {
                // energy of the DROPPED day may fall, but horizon (today +
                // future rollouts) may rise thanks to fuel/position savings
                long long hsDrop = ra.horizonScore(day, states, drop, types, fut, w, ra);
                long long hsKeep = ra.horizonScore(day, states, sched, types, fut, w, ra);
                DayEvaluation evD = ra.evalSchedule(day, states, drop, types, w);
                if (hsDrop > hsKeep && evD.valid) {
                    fprintf(stderr, "HORDROP day %d: dropping %d tail macros (hs %lld > %lld)\n",
                            dayNo, dropped, hsDrop, hsKeep);
                    sched = drop;
                }
            }
        }
        fprintf(stderr, "day %d states:", dayNo);
        for (int a=0;a<A;++a) fprintf(stderr," (%d,f%d)", states[a].cell, states[a].fuel);
        fprintf(stderr, "\n");        PlanCompiler comp;
        comp.ap=&apToday; comp.grid=&grid; comp.map=&map; comp.cfg=&cfg;
        DayPlan plan;
        if (comp.compile(day, states, sched, types, plan)) {
            // EOD positioning (mirrors production finalizeSchedule): park
            // patrols advantageously for tomorrow — adjacent to good spots.
            if (getenv("PATROL_TAIL")) {
                // PatrolTailHarvest: patrols idle at day's end sweep nearby
                // unharvested spots — server harvests on move-through, so
                // trailing idle converts to free portions at zero chain risk.
                // Runs BEFORE EndOfDayOptimizer: the compiler pads the day
                // with a trailing WAIT, and EOD strips it for re-parking —
                // running after EOD sees a MOVE-tailed plan and never fires.
                PatrolTailHarvest pth;
                pth.ap=&apToday; pth.grid=&grid; pth.map=&map; pth.cfg=&cfg;
                if (pth.apply(day, states, types, rules, plan, cs))
                    fprintf(stderr, "  PATROL_TAIL: extra harvest accepted day %d\n", dayNo);
            }
            {
                DayPlan patched = plan;
                EndOfDayOptimizer eod;
                eod.ap=&apToday; eod.grid=&grid; eod.map=&map; eod.cfg=&cfg;
                // STOCK FIX (mirror rest_main 1a): post-harvest remaining
                std::vector<int> stock(map.spots.size());
                for (size_t si = 0; si < map.spots.size(); ++si)
                    stock[si] = map.spots[si].maxStock;
                {
                    SimResult rPre = cs.simulate(map, grid, rules, cfg, day, states, plan);
                    if (rPre.ok)
                        for (const HarvestEntry& h : rPre.harvest)
                            if (h.spot >= 0 && h.spot < (int)stock.size())
                                stock[h.spot] = std::max(0, stock[h.spot] - 1);
                }
                // patch 1b mirror: brand-fresh park bonus from match mask
                if (!getenv("PARK_BRAND_OFF")) {
                    static std::vector<uint8_t> bf;
                    bf.assign(map.spots.size(), 0);
                    for (size_t si = 0; si < map.spots.size(); ++si)
                        bf[si] = matchMask.test(map.spots[si].chain) ? 0 : 1;
                    eod.spotBrandFresh = &bf;
                }
                // Forensic fix 2 mirror: park-toward-orphan-clusters —
                // distance to nearest spot of an unserved chain (today).
                if (dayNo < (int)allDays.size() - 1) {
                    SimResult rO = cs.simulate(map, grid, rules, cfg, day, states, plan);
                    if (rO.ok && rO.dayChains.count() < (size_t)map.numChains) {
                        static std::vector<int> od;
                        od.assign(map.spots.size(), -1);
                        for (size_t si = 0; si < map.spots.size(); ++si) {
                            int best = -1;
                            for (size_t sj = 0; sj < map.spots.size(); ++sj)
                                if (!rO.dayChains.test(map.spots[sj].chain)) {
                                    int d = apToday.steps(map.spots[si].cell, map.spots[sj].cell);
                                    if (d >= 0 && (best < 0 || d < best)) best = d;
                                }
                            od[si] = best;
                        }
                        eod.spotOrphanDist = &od;
                    }
                }
                // research #3 mirror: DPRP rollout park (needs tomorrow day +
                // end states + RA oracle; gated PARK_ROLLOUT=0 disables).
                if (dayNo < (int)allDays.size() - 1
                    && getenv("PARK_ROLLOUT")
                    && atoi(getenv("PARK_ROLLOUT")) == 1) {
                    static DayInfo tmrD;
                    tmrD.steps = allDays[dayNo + 1].steps;
                    tmrD.roadState = allDays[dayNo + 1].road;
                    CoreSimulator csX;
                    SimResult rEnd = csX.simulate(map, grid, rules, cfg, day, states, plan);
                    if (rEnd.ok) {
                        static RoleAssigner<CoreSimulator>* raRoll = nullptr;
                        if (!raRoll) raRoll = new RoleAssigner<CoreSimulator>(map, grid, rules, cfg, ap);
                        raRoll->setMatchCollected(matchMask);
                        struct DPRPB {
                            RoleAssigner<CoreSimulator>* ra;
                            const GameMap* m;
                        };
                        static DPRPB sCtx{raRoll, &map};
                        static DayInfo sTmrD; static std::vector<AgentState> sSt;
                        static std::array<AgentType, MAX_AGENTS> sTy;
                        sTmrD = tmrD; sSt = rEnd.endStates; sTy = types;
                        eod.tmrDay = &sTmrD; eod.tmrStates = &sSt; eod.tmrTypes = &sTy;
                        eod.rolloutCtx = (void*)&sCtx;
                        eod.rolloutChainsFn =
                            [](void* ctx, const std::vector<AgentState>& st,
                               const DayInfo& tmr2,
                               const std::array<AgentType, MAX_AGENTS>& ty2) -> int {
                            auto* c = (DPRPB*)ctx;
                            Schedule s = c->ra->greedyRollout(st, tmr2, ty2);
                            std::bitset<1024> ch;
                            int A = (int)st.size();
                            for (int a = 0; a < A; ++a)
                                for (int i = 0; i < s.len[a]; ++i)
                                    if (s.macro[a][i].kind == MacroKind::GOTO_SPOT)
                                        ch.set(c->m->spots[s.macro[a][i].spot].chain);
                            return (int)ch.count();
                        };
                    }
                }
                if (!getenv("NO_EOD"))                 eod.apply(day, states, stock, dayNo >= (int)allDays.size(), patched);
                eod.tmrDay = nullptr; eod.tmrStates = nullptr;
                eod.tmrTypes = nullptr; eod.rolloutCtx = nullptr;
                eod.rolloutChainsFn = nullptr;
                if (cs.simulate(map, grid, rules, cfg, day, states, patched).ok) plan = patched;
            }
            if (!getenv("NO_EOD")) {
                // research #1 mirror: IdleMiner v2 (stock-aware, IDLEM_MAX
                // chained visits) replaces PTH tail fill; IDLEM_OFF = legacy.
                if (getenv("IDLEM_OFF")) {
                    PatrolTailHarvest pth;
                    pth.ap=&apToday; pth.grid=&grid; pth.map=&map; pth.cfg=&cfg;
                    pth.apply(day, states, types, rules, plan, cs);
                } else {
                    IdleMiner im;
                    im.ap=&apToday; im.grid=&grid; im.map=&map; im.cfg=&cfg;
                    im.apply(day, states, types, rules, plan, cs);
                }
            }
            if (getenv("SUPPLIER_TAIL")) {
                // Kyogi SupplierTail port: refueler's trailing idle -> walk to
                // patrol end-cells and top them up for tomorrow. Exact-gated.
                SupplierTailOptimizer sto;
                sto.ap=&apToday; sto.grid=&grid; sto.map=&map; sto.cfg=&cfg;
                if (sto.apply(day, states, types, rules, plan, cs))
                    fprintf(stderr, "  SUPPLIER_TAIL: refuel top-up accepted day %d\n", dayNo);
            }
            SimResult r = cs.simulate(map, grid, rules, cfg, day, states, plan);
            if (getenv("SIM_ERR_DEBUG") && !r.ok)
                fprintf(stderr, "  !! day %d SIM FAIL err=%d\n", dayNo, (int)r.errorCode);
            if (r.ok) {
                totPortions += r.portions;
                totDailyTypes += r.dayChains.count();
                fprintf(stderr, "  -> day %d result: portions=%d daily=%zu\n",
                        dayNo, r.portions, r.dayChains.count());
                for (int c=0;c<64;++c) if (r.dayChains.test(c)) totChMask |= 1LL<<c;
                for (int c=0;c<1024;++c) if (r.dayChains.test(c)) matchMask.set(c);
                for (int a=0;a<A;++a) states[a]=r.endStates[a];
                // research #6: Park-then-Re-SA — from the parked end
                // states, spend a short SA budget sketching TOMORROW's
                // schedule. Everything (parking shapes start cells/fuel,
                // matchMask/stock carry over) is already post-park truth.
                warmNext.reset();
                if (getenv("PARK_RESA") && atoi(getenv("PARK_RESA")) == 1
                    && dayNo < (int)allDays.size()) {
                    DayInfo tmr; tmr.steps = allDays[dayNo].steps;
                    tmr.roadState = allDays[dayNo].road;
                    // tomorrow's weight profile (endgame/mid-daily shift)
                    int dl = (int)allDays.size() - dayNo - 1;
                    EnergyWeights wT = wBase;
                    if (EG_DAYS > 0 && dl < EG_DAYS) {
                        if (EG_WDAILY > 0) wT.wDailyChain = EG_WDAILY;
                        if (EG_UDON_DIV > 1) wT.wUdon /= EG_UDON_DIV;
                    } else if (EG_WDAILY > 0 && getenv("MID_DAILY_BOOST")
                               && (int)matchMask.count() * 10 >= map.numChains * 9) {
                        wT.wDailyChain = EG_WDAILY;
                    }
                    RoleAssigner<CoreSimulator> raT(map,grid,rules,cfg,apToday);
                    raT.setFuelPenalty(FP);
                    raT.setViaTable(viaTbl, viaNS);
                    if (getenv("MATCH_MASK")) raT.setMatchCollected(matchMask);
                    Schedule seed = raT.greedyRollout(states, tmr, types);
                    DayEvaluation evT = raT.evalSchedule(tmr, states, seed, types, wT);
                    if (evT.valid) {
                        Annealer<CoreSimulator> anT(map,grid,rules,cfg,apToday);
                        anT.weights_=wT; anT.setFuelPenalty(FP);
                        anT.setSeed((getenv("BENCH_SEED") ? atoll(getenv("BENCH_SEED")) : 777) + 100*dayNo);
                        anT.setViaTable(viaTbl, viaNS);
                        if (getenv("MATCH_MASK")) anT.setMatchCollected(matchMask);
                        long long ri = getenv("PARK_RESA_ITERS")
                                     ? atoll(getenv("PARK_RESA_ITERS"))
                                     : ITERS / 4;
                        warmNext = anT.runCapped(states, tmr, types, seed, evT,
                                                 800.0, 5.0, ri);
                    }
                }
            }
        }
    }
    printf("%s FP=%d portions=%lld dailyTypes=%lld uniqueTypes=%lld\n",
           MODE.c_str(), FP, totPortions, totDailyTypes,
           (long long)__builtin_popcountll(totChMask));
    return 0;
}
