// score_replay.cpp — multi-team replay scorer over our verified
// CoreSimulator. Reads a recorded match on STDIN (text protocol below),
// simulates each team's submitted plans, and prints per-team C1/C2/C3.
//
// STDIN protocol:
//   MAP H W
//   <H*W terrain ints: 0 plain 1 road 2 mountain 3 pond>
//   <nSpots>
//   <nSpots lines: pos brand stocks>
//   <nAgents>
//   <start cells>
//   <Fmax> <busy> <jammed>
//   DAYS n
//   <n day steps>
//   TEAMS t
//   <t lines: token kinds...>            (kinds: 0/1 per agent)
//   per day d in 0..n-1:
//     DAY <steps>
//     TRAFFIC <n> [<pos st> ...]         (road states seen that day; 0 none)
//     <t blocks: TEAM ti PLAN
//        <A lines: actions...>           (ints: 0-5 dir, negative grouped wait)
//     > or TEAM ti SKIP if no plan recorded
#include "solver/config.hpp"
#include "solver/hex_graph.hpp"
#include "solver/solvers.hpp"
#include "solver/simulator_bridge.hpp"
#include <iostream>
#include <cstdio>
#include <numeric>
#include <vector>
#include <bitset>

using namespace hexudon;

int main() {
    std::string tag;
    int H, W;
    std::cin >> tag >> H >> W; // "MAP H W"
    GameMap map; map.H=H; map.W=W; map.N=H*W;
    map.terrain.assign(map.N, Terrain::PLAIN);
    for (int i = 0; i < map.N; ++i) {
        int t; std::cin >> t;
        map.terrain[i] = t==0?Terrain::PLAIN:t==1?Terrain::ROAD:t==2?Terrain::MOUNTAIN:Terrain::POND;
    }
    int ns; std::cin >> ns;
    for (int i = 0; i < ns; ++i) {
        Spot s; std::cin >> s.cell >> s.chain >> s.maxStock;
        map.spots.push_back(s);
    }
    map.numChains=0; for(auto&s:map.spots) map.numChains=std::max(map.numChains,s.chain+1);
    int A; std::cin >> A;
    for (int a = 0; a < A; ++a) { int c; std::cin >> c; map.agentStartCells.push_back(c); }
    int F, busy, jam; std::cin >> F >> busy >> jam;
    int nDays; std::cin >> tag >> nDays; // "DAYS n"
    std::vector<int> daySteps(nDays);
    for (auto& s : daySteps) std::cin >> s;
    int nTeams; std::cin >> tag >> nTeams; // "TEAMS t"
    std::vector<std::string> tokNames(nTeams);
    std::vector<std::array<AgentType,MAX_AGENTS>> ty(nTeams);
    for (int tI = 0; tI < nTeams; ++tI) {
        std::cin >> tokNames[tI];
        for (int a = 0; a < A; ++a) {
            int k; std::cin >> k;
            ty[tI][a] = (k==1)?AgentType::REFUEL:AgentType::PATROL;
        }
    }
    std::vector<std::vector<AgentState>> st(nTeams,
        std::vector<AgentState>(A));
    for (int tI=0;tI<nTeams;++tI)
        for (int a=0;a<A;++a)
            st[tI][a]={map.agentStartCells[a],F,ty[tI][a]};

    RuleVariant rules; rules.layout=HexLayout::EVEN_R;
    HexGrid grid(map, rules.layout);
    Config cfg; cfg.F_max=F; cfg.crowdedThreshold=busy; cfg.jammedThreshold=jam;
    cfg.numTeams=nTeams;
    CoreSimulator cs;
    std::vector<long long> sumDaily(nTeams,0), sumPortions(nTeams,0);
    std::vector<std::bitset<1024>> matchChains(nTeams);

    for (int d = 0; d < nDays; ++d) {
        DayInfo day; day.roadState.assign(map.N, RoadState::CLEAR);
        std::cin >> tag >> day.steps; // "DAY <steps>"
        int nTr; std::cin >> tag >> nTr; // "TRAFFIC n"
        for (int i = 0; i < nTr; ++i) {
            int pos, s2; std::cin >> pos >> s2;
            day.roadState[pos] = s2==2?RoadState::JAMMED:s2==1?RoadState::CROWDED:RoadState::CLEAR;
        }
        std::vector<bool> hasPlan(nTeams,false);
        std::vector<DayPlan> plans(nTeams);
        for (int tI = 0; tI < nTeams; ++tI) {
            std::cin >> tag >> tag; // "TEAM ti"
            std::cin >> tag;        // "PLAN" or "SKIP"
            if (tag=="SKIP") continue;
            hasPlan[tI]=true;
            plans[tI].perAgent.assign(A,{});
            for (int a = 0; a < A; ++a) {
                int pos = st[tI][a].cell;
                int waitAcc = 0;
                int nActs; std::cin >> nActs;
                for (int k = 0; k < nActs; ++k) {
                    int act; std::cin >> act;
                    if (act < 0) { waitAcc += -act; continue; }
                    if (waitAcc > 0) {
                        plans[tI].perAgent[a].push_back({Action::WAIT,0,waitAcc});
                        waitAcc = 0;
                    }
                    // Server dirs (0=NW..5=W) differ from engine dirs
                    // (0=NE..5=NW): translate via fixed permutation.
                    static const int SRV2ENG[6] = {5, 0, 1, 2, 3, 4};
                    if (act > 5) continue;
                    int next = grid.neighbor(pos, SRV2ENG[act]);
                    if (next < 0) continue; // OOB or pond: clip the walk
                    pos = next;
                    plans[tI].perAgent[a].push_back({Action::MOVE,pos,0});
                }
                if (waitAcc>0) plans[tI].perAgent[a].push_back({Action::WAIT,0,waitAcc});
            }
        }
        for (int tI = 0; tI < nTeams; ++tI) {
            if (!hasPlan[tI]) continue;
            SimResult r = cs.simulate(map, grid, rules, cfg, day, st[tI], plans[tI]);
            if (getenv("REPLAY_DBG") && !r.ok)
                fprintf(stderr, "[dbg] day=%d team=%d ok=0 err=%d badAgent=%d badAct=%d\n",
                        d, tI, (int)r.errorCode, r.badAgent, r.badActionIdx);
            if (getenv("REPLAY_DBG2") && !r.ok) {
                for (int a = 0; a < A; ++a) {
                    fprintf(stderr, "[dbg2] team=%d ag=%d startCell=%d nActs=%zu:", tI, a,
                            st[tI][a].cell, plans[tI].perAgent[a].size());
                    for (size_t k = 0; k < plans[tI].perAgent[a].size() && k < 8; ++k)
                        fprintf(stderr, " {%d,%d}", (int)plans[tI].perAgent[a][k].kind,
                                plans[tI].perAgent[a][k].target);
                    fprintf(stderr, "\n");
                }
            }
            if (r.ok) {
                sumPortions[tI]+=r.portions;
                sumDaily[tI]+=r.dayChains.count();
                for(int c=0;c<1024;++c) if(r.dayChains.test(c)) matchChains[tI].set(c);
                st[tI]=r.endStates;
                if (getenv("REPLAY_PERDAY")) {
                    fprintf(stderr, "PERDAY day=%d team=%s chains=%zu portions=%d fuel=[",
                            d, tokNames[tI].c_str(), r.dayChains.count(), r.portions);
                    for (int a = 0; a < A; ++a)
                        fprintf(stderr, "%s%d", a?", ":"", r.endStates[a].fuel);
                    fprintf(stderr, "] stops=%d\n", (int)r.stops.size()
                            ? std::accumulate(r.stops.begin(), r.stops.end(), 0) : 0);
                }
            }
        }
    }
    for (int tI = 0; tI < nTeams; ++tI)
        printf("%s %d %lld %lld\n", tokNames[tI].c_str(),
               (int)matchChains[tI].count(), sumDaily[tI], sumPortions[tI]);
    return 0;
}
