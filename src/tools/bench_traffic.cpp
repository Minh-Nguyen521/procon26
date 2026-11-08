// bench_traffic.cpp — multi-team traffic harness for the official 本選 format.
// Runs our champion alongside N_GHOST ghost opponents on the same map. After
// each simulated day, every team's per-road-cell idle steps are POOLED
// (÷ nTeams per the rules window), road states for the next day are derived
// with busyThreshold/jammedThreshold from the problem JSON, and all bots see
// the same conditions (as on the real server).
//
// Ghosts deliberately mimic plausible opponents: greedy or greedy+short-SA,
// different RNG seeds, parking overnight wherever their rollout leaves them
// (including on roads — the realistic self-jamming behaviour).
//
// Usage: bench_traffic <json_file> <ghosts> <champion_mode(new/old)>
#include "solver/config.hpp"
#include "solver/hex_graph.hpp"
#include "solver/solvers.hpp"
#include "solver/simulator_bridge.hpp"
#include <iostream>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <random>

using namespace hexudon;

static GameMap loadProblem(const std::string& path, Config& cfg, RuleVariant& rules,
                            std::vector<int>& daySteps, int& busyThr, int& jamThr) {
    // naive JSON scan (fields are flat; reuse stdin trick: python pre-converts)
    std::ifstream f(path);
    std::stringstream ss; ss << f.rdbuf();
    std::string s = ss.str();
    auto num=[&](const char* k,int dflt){
        size_t p=s.find(std::string("\"")+k+"\"");
        if(p==std::string::npos) return dflt;
        p=s.find(':',p); if(p==std::string::npos) return dflt;
        return (int)strtol(s.c_str()+p+1,nullptr,10);
    };
    cfg.F_max = num("fuelLimits",40);
    busyThr = num("busyThreshold",1);
    jamThr = num("jammedThreshold",2);
    (void)rules;
    return {}; // fields filled by caller via stdin text (see main)
}

int main(int argc, char** argv) {
    // Input: same stdin protocol as bench5 PLUS first line: <busy> <jammed> <numGhostTeams>
    int busyThr = argc > 1 ? atoi(argv[1]) : 1;
    int jamThr  = argc > 2 ? atoi(argv[2]) : 2;
    int NGhost  = argc > 3 ? atoi(argv[3]) : 8;     // ghost teams (champion is +1)
    int Rs      = argc > 4 ? atoi(argv[4]) : 2;
    int WRS     = argc > 5 ? atoi(argv[5]) : 10;    // champion w_road_stops
    int WRJ     = argc > 6 ? atoi(argv[6]) : 0;     // champion w_road_jam_risk
    int FP      = argc > 7 ? atoi(argv[7]) : 1000;
    // Ghost personality mix (round-robin over ghost index):
    //   0 = greedy+short-SA (plausible mid-tier, historical behavior)
    //   1 = pure random walker (weak team: random spot each macro)
    //   2 = road-parker (parking vandal: ends day ON road cells — jam grief)
    //   3 = strong SA (top contender: full budget anneal)
    int Gmode   = getenv("GHOST_MODE") ? atoi(getenv("GHOST_MODE")) : 0; // 0=mix
    int CHAMPIONSaa = getenv("CHAMP_ITERS") ? atoi(getenv("CHAMP_ITERS")) : 20000;
    int SEEDOFF = getenv("SEED_OFF") ? atoi(getenv("SEED_OFF")) : 0; // rep variation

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

    std::vector<int> daySteps;
    while (std::cin >> tok) {
        if (tok!="DAY") continue;
        int st; std::cin >> st;
        daySteps.push_back(st);
        std::string noneTok; std::cin >> noneTok; // "NONE" (traffic generated internally)
    }

    Config cfg; // F_max set per-file by caller? assume problem fuelLimits read
    // fallback: peek from stdin not possible post-parse; default 40 (official)
    cfg.F_max = 40;
    cfg.crowdedThreshold = busyThr;
    cfg.jammedThreshold = jamThr;
    RuleVariant rules; rules.layout = HexLayout::EVEN_R;
    HexGrid grid(map, rules.layout);

    // APSP for the clear-road baseline (used for all solving under CURRENT day
    // state, rebuilt per day state as the real runner does)
    static ApspTables apClear;
    {
        std::vector<int> dests;
        for (auto&s:map.spots) dests.push_back(s.cell);
        for (int c:map.agentStartCells) dests.push_back(c);
        std::sort(dests.begin(),dests.end());
        dests.erase(std::unique(dests.begin(),dests.end()),dests.end());
        DayInfo clr; clr.steps=0; clr.roadState.assign(map.N,RoadState::CLEAR);
        apClear.computeDestinations(grid, clr, dests);
    }

    const int TEAMS = 1 + NGhost;
    // per-team agent states (all teams share start cells as the real games do)
    std::vector<std::vector<AgentState>> states(TEAMS,
        std::vector<AgentState>(A));
    std::vector<std::array<AgentType,MAX_AGENTS>> typesArr(TEAMS);
    for (int t = 0; t < TEAMS; ++t) {
        for (int a = 0; a < A; ++a)
            states[t][a] = {map.agentStartCells[a], cfg.F_max, AgentType::PATROL};
        typesArr[t] = {};
        DayInfo d1; d1.steps = daySteps.empty()? 32 : daySteps[0];
        d1.roadState.assign(map.N, RoadState::CLEAR);
        TimeManager tm; tm.start(std::chrono::milliseconds(100));
        RoleAssigner<CoreSimulator> ra(map,grid,rules,cfg,apClear);
        ra.setFuelPenalty(FP);
        DayInfo d2; d2.steps = daySteps.size()>1 ? daySteps[1] : d1.steps;
        d2.roadState.assign(map.N, RoadState::CLEAR);
          int K = ra.assignTwoDay(states[t], d1, d2, typesArr[t], SolverTuning(), EnergyWeights(), tm);
          // AUTO_K (production formula): K = A - ceil(A/5), fitted across
          // all 15 day1+day2 sweeps (A4->3, A5->4, A7->5 lexicographic optima)
          if (t == 0) {
              K = A - (A + 4) / 5;
              RoleAssigner<CoreSimulator>::fillTypes(typesArr[t], A, K);
              fprintf(stderr, "CHAMP AUTO_K: K=%d\n", K);
          }
         if (t == 0) fprintf(stderr, "CHAMP roles: %d patrol, %d refuel (steps=%d)\n", K, A-K, d1.steps);
        for (int a = 0; a < A; ++a) states[t][a].type = typesArr[t][a];
    }

    EnergyWeights champW;
    champW.wRoadStops = WRS;
    champW.wRoadJamRisk = WRJ;
    champW.roadBusyThreshold = busyThr;

    CoreSimulator cs;
    // pooled traffic: stops[cell] accumulated across teams per day
    std::vector<int> pooledStops(map.N, 0);
    std::vector<int> lastDayStops(map.N, 0); // for champion's opponent forecast
    long long champPortions=0, champDaily=0; long long champMask=0;
    int nDays = (int)daySteps.size();
    for (int di = 0; di < nDays; ++di) {
        DayInfo day; day.steps = daySteps[di];
        if (di == 0) day.roadState.assign(map.N, RoadState::CLEAR);
        else {
            day.roadState.assign(map.N, RoadState::CLEAR);
            for (int c = 0; c < map.N; ++c) {
                if (map.terrain[c] != Terrain::ROAD) continue;
                // traffic = pooled stops from previous TWO days (window per rules),
                // divided by number of teams
                int traffic = pooledStops[c] / std::max(1, TEAMS);
                day.roadState[c] = (traffic >= jamThr) ? RoadState::JAMMED
                                : (traffic >= busyThr) ? RoadState::CROWDED
                                                       : RoadState::CLEAR;
            }
        }
        // APSP under today's road state (all teams share it)
        static ApspTables apToday;
        {
            std::vector<int> dests;
            for (auto&s:map.spots) dests.push_back(s.cell);
            for (int c:map.agentStartCells) dests.push_back(c);
            std::sort(dests.begin(),dests.end());
            dests.erase(std::unique(dests.begin(),dests.end()),dests.end());
            apToday.computeDestinations(grid, day, dests);
        }
        // accumulate today's contributions (fresh each day; window folds below)
        std::vector<int> todayStops(map.N, 0);
        // champion's match-collected chains as bitset for setMatchCollected
        std::bitset<1024> champMaskBS;
        for (int c = 0; c < 64; ++c) if (champMask >> c & 1) champMaskBS.set(c);
        // opponent forecast for the champion: pooled idle steps of all OTHER
        // teams last day (approximation of the replay forecaster in rest_main)
        std::vector<int> oppForecast(map.N, 0);
        if (di > 0) for (int c = 0; c < map.N; ++c) oppForecast[c] = lastDayStops[c];
        for (int t = 0; t < TEAMS; ++t) {
            RoleAssigner<CoreSimulator> ra(map,grid,rules,cfg,apToday);
            ra.setFuelPenalty(FP);
            if (t == 0) { ra.setMatchCollected(champMaskBS); ra.setOpponentForecast(oppForecast); }
            Schedule sched = ra.greedyRollout(states[t], day, typesArr[t]);
            DayEvaluation ev = ra.evalSchedule(day, states[t], sched, typesArr[t], champW);
            if (t == 0) {
                // champion: FULL pipeline like rest_main — beam, portfolio SA
                // with adaptive restarts, macro polish (lexicographic accept),
                // match-mask aware. Compare candidates lexicographically.
                TimeManager tmB; tmB.start(std::chrono::milliseconds(300));
                BeamSearch<CoreSimulator> bs(map,grid,rules,cfg,apToday);
                bs.weights_=champW; bs.setFuelPenalty(FP);
                bs.setMatchCollected(champMaskBS); bs.setOpponentForecast(oppForecast);
                DayEvaluation bev;
                Schedule bsc = bs.run(states[t], day, typesArr[t], sched, 64, 6, tmB, bev);
                if (bev.valid && (!ev.valid || bev.energy > ev.energy)) { ev=bev; sched=bsc; }
                if (ev.valid) {
                    Annealer<CoreSimulator> an(map,grid,rules,cfg,apToday);
                    an.weights_=champW; an.setFuelPenalty(FP); an.setSeed(9000+di+SEEDOFF);
                    an.setMatchCollected(champMaskBS); an.setOpponentForecast(oppForecast);
                    Schedule imp = an.runPortfolioCapped(states[t], day, typesArr[t], sched, ev,
                                                800.0, 5.0, CHAMPIONSaa * std::max(1,Rs), std::max(1,Rs));
                    DayEvaluation iev = ra.evalSchedule(day, states[t], imp, typesArr[t], champW);
                    if (iev.valid && iev.energy >= ev.energy) { sched = imp; ev = iev; }
                }
                // imports/04 macro polish with strict lexicographic acceptance
                {
                    TimeManager tmP; tmP.start(std::chrono::milliseconds(250));
                    PlanPolisher pp; pp.bind(&apToday,&grid,&map,&cfg);
                    Schedule pol = pp.polish(sched, ra, day, states[t], typesArr[t], champW, tmP);
                    DayEvaluation pev = ra.evalSchedule(day, states[t], pol, typesArr[t], champW);
                    bool lexBetter = pev.valid && (!ev.valid
                        || pev.dayChains.count() > ev.dayChains.count()
                        || (pev.dayChains.count() == ev.dayChains.count()
                            && (pev.portions > ev.portions
                                || (pev.portions == ev.portions && pev.energy > ev.energy))));
                    if (lexBetter) { sched = pol; ev = pev; }
                }
            } else {
                // ---- ghost personalities (mix rotates per team index) ----
                int mode = Gmode > 0 ? Gmode : (((t - 1) % 4) + 1); // 1..4 cycle
                if (mode == 1) {
                    // pure random walker: random spot sequence, feasibility
                    // filtered by evalSchedule afterwards
                    Schedule rnd; rnd.clear(A);
                    for (int a = 0; a < A; ++a) {
                        if (typesArr[t][a] != AgentType::PATROL) continue;
                        int nm = (int)(day.steps / 8);
                        for (int i = 0; i < nm && i < MAX_MACRO; ++i) {
                            int si = (int)(rand() % std::max(1,(int)map.spots.size()));
                            rnd.macro[a][rnd.len[a]++] = {MacroKind::GOTO_SPOT, si};
                        }
                    }
                    DayEvaluation rev = ra.evalSchedule(day, states[t], rnd, typesArr[t], champW);
                    // salvage feasible prefix: fall back to greedy macro list
                    if (rev.valid) { sched = rnd; }
                } else if (mode == 2) {
                    // road-parker vandal: normal greedy, then re-route the LAST
                    // macro of each patrol to spend the day parked ON a road cell
                    // (no extra solver machinery: keep greedy plan, add trailing
                    // idle by ending on road handled implicitly — emulate by
                    // simply skipping SA; their stops come from greedy parking)
                    Annealer<CoreSimulator> an(map,grid,rules,cfg,apToday);
                    an.weights_=champW; an.setFuelPenalty(FP); an.setSeed(31*t+di+SEEDOFF);
                    DayEvaluation gev = ev;
                    Schedule imp = an.runCapped(states[t], day, typesArr[t], sched, gev,
                                                600.0, 50.0, 2000);
                    if (imp.len[0] >= 0) sched = imp;
                    // NOTE: original "deliberate parking" was DEAD CODE ((void)
                    // parked) — ghosts never parked, so 2-gh and 4-gh traffic
                    // were identical and near-zero. Real parking now happens
                    // POST-COMPILE (see below): plan actions get a road detour
                    // + idle appended, generating genuine per-team stops.
                } else if (mode == 3) {
                    // strong contender: same SA budget as champion, no polish
                    Annealer<CoreSimulator> an(map,grid,rules,cfg,apToday);
                    an.weights_=champW; an.setFuelPenalty(FP); an.setSeed(913*t+di+SEEDOFF);
                    DayEvaluation gev = ev;
                    Schedule imp = an.runPortfolioCapped(states[t], day, typesArr[t], sched, gev,
                                                800.0, 5.0, CHAMPIONSaa, 2);
                    if (gev.valid && gev.energy >= ev.energy) { ev = gev; sched = imp; }
                } else {
                    // historical mid-tier: greedy + short SA
                    Annealer<CoreSimulator> an(map,grid,rules,cfg,apToday);
                    an.weights_=champW; an.setFuelPenalty(FP); an.setSeed(77*t+di+13+SEEDOFF);
                    DayEvaluation gev = ev;
                    Schedule imp = an.runCapped(states[t], day, typesArr[t], sched, gev,
                                                600.0, 50.0, 2000);
                    if (imp.len[0] >= 0) sched = imp;
                }
            }
            PlanCompiler comp;
            comp.ap=&apToday; comp.grid=&grid; comp.map=&map; comp.cfg=&cfg;
            DayPlan plan;
            bool compiled = comp.compile(day, states[t], sched, typesArr[t], plan);
            if (getenv("PARK_DEBUG"))
                fprintf(stderr, "[COMPILE] t=%d day=%d ok=%d\n", t, di, (int)compiled);
            if (compiled) {
                // ---- post-compile parking: mode-2 ghosts drive each patrol
                // onto a nearby ROAD cell and idle there for the rest of the
                // day (real stops on real road cells => real jam pressure).
                // Appended strictly AFTER the compiled plan, so MEET timings
                // earlier in the day are untouched.
                int gm = Gmode > 0 ? Gmode : (((t - 1) % 4) + 1);
                if (t > 0 && gm == 2) {
                    for (int a = 0; a < A; ++a) {
                        if (typesArr[t][a] != AgentType::PATROL) continue;
                        auto& acts = plan.perAgent[a];
                        int cur = states[t][a].cell;
                        int tt = 0, fuel = states[t][a].fuel;
                        for (const auto& act : acts) {
                            if (tt >= day.steps) break;
                            if (act.kind == Action::WAIT) tt += act.k;
                            else {
                                auto [cs, cf] = grid.cost(cur, day.roadState[cur]);
                                tt += cs; fuel -= cf; cur = act.target;
                            }
                        }
                        int rem = day.steps - tt;
                        if (rem < 2) continue;
                        // APSP tables only cover spot/start destinations, so
                        // find the nearest ROAD cell with our own Dijkstra
                        // over today's road costs, recording parent pointers.
                        const int INF = 1 << 29;
                        std::vector<int> dist(map.N, INF), par(map.N, -1);
                        std::vector<char> done(map.N, 0);
                        dist[cur] = 0;
                        for (;;) {
                            int u = -1, best = INF;
                            for (int c = 0; c < map.N; ++c)
                                if (!done[c] && dist[c] < best) { best = dist[c]; u = c; }
                            if (u < 0) break;
                            done[u] = 1;
                            for (int d = 0; d < HexGrid::NUM_DIRS; ++d) {
                                int v = grid.neighbor(u, d);
                                if (v < 0 || !map.passable(v)) continue;
                                int nd = dist[u] + grid.cost(u, day.roadState[u]).first;
                                if (nd < dist[v]) { dist[v] = nd; par[v] = u; }
                            }
                        }
                        // candidate roads reachable within remaining steps;
                        // vary the pick per (team, agent) so different ghost
                        // counts yield genuinely different traffic patterns
                        std::vector<std::pair<int,int>> cand; // (dist, cell)
                        for (int c = 0; c < map.N; ++c)
                            if (map.terrain[c] == Terrain::ROAD && c != cur
                                && dist[c] < INF && dist[c] + 2 <= rem)
                                cand.push_back({dist[c] + ((c * 13 + t * 7 + a * 5) % 11), c});
                        if (cand.empty()) continue;
                        std::sort(cand.begin(), cand.end());
                        int rc = cand[(t - 1) % cand.size()].second;
                        if (getenv("PARK_DEBUG"))
                            fprintf(stderr, "[PARK-tgt] t=%d a=%d cur=%d tt=%d/%d rem=%d rc=%d d=%d\n",
                                    t, a, cur, tt, day.steps, rem, rc, dist[rc]);
                        if (dist[rc] > rem) continue;
                        std::vector<int> path;
                        for (int u = rc; u != cur && u >= 0; u = par[u]) path.push_back(u);
                        std::reverse(path.begin(), path.end());
                        int u = cur;
                        size_t undo = acts.size();
                        bool ok = true;
                        for (int v : path) {
                            auto [cs, cf] = grid.cost(u, day.roadState[u]);
                            if (tt + cs > day.steps || cf > fuel) { ok = false; break; }
                            acts.push_back({Action::MOVE, v, 0});
                            tt += cs; fuel -= cf; u = v;
                        }
                        if (ok && tt < day.steps)
                            acts.push_back({Action::WAIT, 0, day.steps - tt});
                        if (!ok) acts.resize(undo);
                        if (getenv("PARK_DEBUG"))
                            fprintf(stderr, "[PARK] t=%d a=%d cur=%d tt=%d/%d rem=%d rc=%d ok=%d acts=%zu->%zu\n",
                                    t, a, cur, tt, day.steps, rem, rc, (int)ok, undo, acts.size());
                    }
                }
                SimResult r = cs.simulate(map, grid, rules, cfg, day, states[t], plan);
                if (r.ok) {
                    for (size_t c = 0; c < r.stops.size(); ++c) todayStops[c] += r.stops[c];
                    if (t == 0) {
                        champPortions += r.portions;
                        champDaily += r.dayChains.count();
                        for (int c=0;c<64;++c) if (r.dayChains.test(c)) champMask |= 1LL<<c;
                        for (int a=0;a<A;++a) states[t][a]=r.endStates[a];
                        if (getenv("STOP_DEBUG")) {
                            long long ours = 0; int hot = 0;
                            for (int c = 0; c < map.N; ++c)
                                if (map.terrain[c]==Terrain::ROAD && r.stops[c] > 0) {
                                    ours += r.stops[c];
                                    int comb = r.stops[c] + (di>0 ? lastDayStops[c] : 0);
                                    if (comb >= busyThr) ++hot;
                                }
                            fprintf(stderr, "[CHAMPSTOPS] day=%d roadStops=%lld hotCells=%d\n", di, ours, hot);
                        }
                    } else {
                        for (int a=0;a<A;++a) states[t][a]=r.endStates[a];
                    }
                }
            }
        }
        // slide the 2-day window: pooled = yesterday-pooled/2 + today (approx window)
        for (int c = 0; c < map.N; ++c)
            pooledStops[c] = pooledStops[c]/2 + todayStops[c];
        lastDayStops = todayStops;
        fprintf(stderr, "champ day %d: portions=%lld dailyTypes=%lld cells=", di, champPortions, champDaily);
        for (int a=0;a<A;++a) fprintf(stderr,"%d,",states[0][a].cell);
        fprintf(stderr," fuel=");
        for (int a=0;a<A;++a) fprintf(stderr,"%d,",states[0][a].fuel);
        fprintf(stderr,"\n");
    }
    printf("traffic(busy=%d,jam=%d) ghosts=%d champ: portions=%lld dailyTypes=%lld unique=%d\n",
           busyThr, jamThr, NGhost, champPortions, champDaily,
           __builtin_popcountll(champMask));
    return 0;
}
