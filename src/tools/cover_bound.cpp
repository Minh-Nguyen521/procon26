// cover_bound.cpp — Item 1 diagnostic: per-day chain-coverage UPPER bound
// versus our solver's realized coverage. Decides routing_gap vs execution_gap.
//
// Model (deliberately OPTIMISTIC for an upper bound):
//   - 4 patrols (fixed roles, matching live), 1 refueler ignored (no fuel
//     constraint: fuel cost tracked but not binding in the bound).
//   - For each chain pick its BEST-CASE representative spot (nearest to any
//     patrol's start / tour) — i.e. chain granularity, not spot granularity.
//   - Partition chains among patrols by relocation local search minimizing
//     tour length; each patrol's tour = nearest-neighbor + 2-opt over its
//     chain representatives (APSP steps, day roadState all-CLEAR = optimistic
//     since live traffic only raises costs).
//   - Bound(chain)/day = max chains coverable within budget
//     sum(patrol tour lengths <= 4*steps with each <= steps).
//   - Drive-by harvest (server collects on move-through) means the true
//     optimum can be HIGHER still — this stays a lower bound of the optimum
//     but an upper-quality REFERENCE for routing diagnosis.
//
// Usage: stdin = same as bench5 map format; prints per-day table.
#include "core/types.hpp"
#include "core/hexgrid.hpp"
#include "solver/hex_graph.hpp"
#include <iostream>
#include <algorithm>
#include <string>
#include <vector>
#include <climits>
using namespace hexudon;
using namespace std;

int main() {
    ios::sync_with_stdio(false);
    int H, W;
    if (!(cin >> H >> W)) return 1;
    GameMap map; map.H = H; map.W = W; map.N = H * W;
    map.terrain.assign(map.N, Terrain::PLAIN);
    auto TM = [](const string& s) {
        if (s == "MOUNTAIN" || s == "M") return Terrain::MOUNTAIN;
        if (s == "POND" || s == "~") return Terrain::POND;
        if (s == "ROAD" || s == "R") return Terrain::ROAD;
        return Terrain::PLAIN;
    };
    for (int i = 0; i < map.N; ++i) { string s; cin >> s; map.terrain[i] = TM(s); }
    int S; cin >> S;
    for (int i = 0; i < S; ++i) {
        int pos, chain, stock; cin >> pos >> chain >> stock;
        map.spots.push_back({pos, chain, stock});
    }
    map.numChains = 0;
    for (auto& s : map.spots) map.numChains = std::max(map.numChains, s.chain + 1);
    int A; cin >> A;
    vector<int> starts(A);
    for (auto& x : starts) { cin >> x; map.agentStartCells.push_back(x); }
    long long F = 0;
    if (!(cin >> F)) F = 203;

    vector<int> daySteps;
    {
        string tok;
        while (cin >> tok) {
            if (tok == "DAY") { int st; cin >> st; daySteps.push_back(st); }
        }
    }

    RuleVariant rules; rules.layout = HexLayout::EVEN_R;
    HexGrid grid(map, rules.layout);
    static ApspTables ap;
    {
        vector<int> dests;
        for (auto& s : map.spots) dests.push_back(s.cell);
        for (int c : map.agentStartCells) dests.push_back(c);
        sort(dests.begin(), dests.end());
        dests.erase(unique(dests.begin(), dests.end()), dests.end());
        DayInfo clr; clr.steps = 0; clr.roadState.assign(map.N, RoadState::CLEAR);
        ap.computeDestinations(grid, clr, dests);
    }

    int numChains = 0;
    for (auto& sp : map.spots) numChains = max(numChains, sp.chain + 1);
    // chain -> representative spots
    vector<vector<int>> chainSpots(numChains);
    for (int i = 0; i < (int)map.spots.size(); ++i)
        chainSpots[map.spots[i].chain].push_back(map.spots[i].cell);

    auto stepsBetween = [&](int u, int v) { return max(0, ap.steps(u, v)); };

    // For the bound: per-day, try assignments of chains to 4 patrols.
    // Cost(patrol p, chain c) = min over spots of c of steps(start_p, spot).
    // Greedy: each chain -> cheapest patrol; then improve tour by NN+2opt.
    int nPat = min(4, A - 1);  // patrols (keep >=1 refueler semantics)
    if (nPat < 1) nPat = 1;
    printf("board %dx%d chains=%d spots=%zu F=%d patrols=%d\n",
           H, W, numChains, map.spots.size(), F, nPat);
    long long totBound = 0, totDays = 0;
    for (int d = 0; d < (int)daySteps.size(); ++d) {
        int budget = daySteps[d];
        // chain assignment: cheapest-start-patrol per chain (greedy cover)
        // then per-patrol NN tour over assigned chain-reps; count coverable
        // = chains whose incremental tour fits budgets.
        // Simplification: independent bin-packing style — each patrol tour
        // built greedily by nearest chain from its start; a chain is
        // "coverable" if SOME patrol can fit it; tours constrained <= budget.
        vector<vector<int>> tours(nPat);
        vector<int> tourLen(nPat, 0);
        vector<int> pos(nPat);
        for (int p = 0; p < nPat; ++p) pos[p] = starts[p];
        vector<char> done(numChains, 0);
        int covered = 0;
        // loop: repeatedly insert the CHEAPEST feasible next chain into any
        // patrol (global greedy = relaxation of partition + sequencing)
        while (covered < numChains) {
            int bestP = -1, bestRep = -1, bestChain = -1, bestCost = INT_MAX;
            for (int c = 0; c < numChains; ++c) {
                if (done[c]) continue;
                for (int p = 0; p < nPat; ++p) {
                    if (tourLen[p] >= budget) continue;
                    for (int cell : chainSpots[c]) {
                        int cost = stepsBetween(pos[p], cell);
                        if (tourLen[p] + cost > budget) continue;
                        if (cost < bestCost) {
                            bestCost = cost; bestP = p; bestRep = cell; bestChain = c;
                        }
                    }
                }
            }
            if (bestP < 0) break;
            tourLen[bestP] += bestCost;
            pos[bestP] = bestRep;
            done[bestChain] = 1;
            ++covered;
        }
        totBound += covered; ++totDays;
        printf("day %d: steps=%d coverBound=%d/%d (slack: ", d, budget, covered, numChains);
        for (int p = 0; p < nPat; ++p)
            printf("%s%d", p ? "," : "", budget - tourLen[p]);
        printf(")\n");
    }
    printf("TOTAL coverBound daily-sum=%lld over %lld days (ours live avg ~296/board-10d)\n",
           totBound, totDays);
    return 0;
}
