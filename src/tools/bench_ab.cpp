// bench_ab.cpp — A/B: old (single SA, small iters) vs new (portfolio+ALNS).
// Reads a stdin-format map (same as solver), solves ONE day, prints energies.
#include "solver/config.hpp"
#include "solver/hex_graph.hpp"
#include "solver/solvers.hpp"
#include "solver/simulator_bridge.hpp"
#include <iostream>
#include <fstream>
#include <sstream>

using namespace hexudon;

int main(int argc, char** argv) {
    int OLD_ITERS = argc > 1 ? atoi(argv[1]) : 20000;   // ~ old 1.25s equiv
    int NEW_ITERS = argc > 2 ? atoi(argv[2]) : 80000;   // ~ new 8s equiv (4 restarts)
    int RESTARTS  = argc > 3 ? atoi(argv[3]) : 4;
    int FP        = argc > 4 ? std::atoi(argv[4]) : 1000;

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

    std::cin >> tok;              // "DAY"
    int steps; std::cin >> steps;
    DayInfo day; day.steps=steps; day.roadState.assign(map.N,RoadState::CLEAR);
    std::cin >> tok;
    if (tok != "NONE") {
        while (std::cin >> tok && tok != "END") {
            int idx=std::atoi(tok.c_str()); std::string st; std::cin >> st;
            RoadState rs = (st=="JAMMED"||st=="2")?RoadState::JAMMED:(st=="CROWDED"||st=="1")?RoadState::CROWDED:RoadState::CLEAR;
            if (idx>=0 && idx<map.N) day.roadState[idx]=rs;
        }
    }

    Config cfg; cfg.F_max=203;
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

    std::vector<AgentState> states(A);
    for (int a = 0; a < A; ++a) states[a] = {map.agentStartCells[a], cfg.F_max, AgentType::PATROL};
    std::array<AgentType,MAX_AGENTS> types{};
    {
        TimeManager tm; tm.start(std::chrono::milliseconds(200));
        RoleAssigner<CoreSimulator> ra(map,grid,rules,cfg,ap);
        ra.assign(states, day, types, SolverTuning(), EnergyWeights(), tm);
        for (int a=0;a<A;++a) states[a].type=types[a];
    }

    EnergyWeights w;
    RoleAssigner<CoreSimulator> ra(map,grid,rules,cfg,ap);
    ra.setFuelPenalty(FP);
    Schedule g = ra.greedyRollout(states, day, types);
    DayEvaluation gev = ra.evalSchedule(day, states, g, types, w);

    // OLD: single capped run
    {
        Annealer<CoreSimulator> an(map,grid,rules,cfg,ap);
        an.weights_=w; an.setFuelPenalty(FP); an.setSeed(123);
        DayEvaluation ev=gev;
        Schedule s = an.runCapped(states, day, types, g, ev, 800.0, 5.0, OLD_ITERS);
        printf("OLD  energy=%lld portions=%d chains=%d\n", ev.energy, ev.portions, (int)ev.dayChains.count());
    }
    // NEW: portfolio+ALNS capped
    {
        Annealer<CoreSimulator> an(map,grid,rules,cfg,ap);
        an.weights_=w; an.setFuelPenalty(FP); an.setSeed(123);
        DayEvaluation ev=gev;
        Schedule s = an.runPortfolioCapped(states, day, types, g, ev, 800.0, 5.0, NEW_ITERS, RESTARTS);
        printf("NEW  energy=%lld portions=%d chains=%d\n", ev.energy, ev.portions, (int)ev.dayChains.count());
    }
    return 0;
}
