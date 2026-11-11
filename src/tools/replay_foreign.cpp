
// Replay foreign action-plans (asahikawa dir encoding) through OUR
// rule-verified CoreSimulator. Settles whether their reported visit counts
// hold under OUR server-rule reading (pass-through harvest, 1/agent/spot/day).
// stdin: bench5 problem format (MAP...) + day lines + final JSON plan blob.
#include "core/types.hpp"
#include "solver/hex_graph.hpp"
#include "core/simulator.hpp"
#include "solver/simulator_bridge.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <array>

using namespace hexudon;
constexpr int RA_MAX_AGENTS = 8;

int main() {
    std::string t;
    int H, W;
    std::cin >> t >> H >> W; // "MAP H W"
    GameMap map; map.H=H; map.W=W; map.N=H*W;
    map.terrain.assign(map.N, Terrain::PLAIN);
    for (int r=0;r<H;++r) for(int c=0;c<W;++c){ int v; std::cin >> v; map.terrain[r*W+c]=(Terrain)v; }
    int ns; std::cin >> ns;
    for (int i=0;i<ns;++i){ Spot s; std::cin >> s.cell >> s.chain >> s.maxStock; map.spots.push_back(s);}
    map.numChains=0; for(auto&s:map.spots) map.numChains=std::max(map.numChains,s.chain+1);
    int A; std::cin >> A;
    for(int a=0;a<A;++a){int c;std::cin>>c;map.agentStartCells.push_back(c);}

    Config cfg; cfg.F_max=203;
    { long long fp; if (std::cin >> fp && fp>=1 && fp<=10000) cfg.F_max=(int)fp; }
    std::string daysTok; int nDays = 0;
    std::cin >> daysTok >> nDays; // "DAYS n"
    std::vector<int> daySteps(nDays);
    for (int i=0;i<nDays;++i) std::cin >> daySteps[i];

    RuleVariant rules; rules.layout = HexLayout::EVEN_R;
    HexGrid grid(map, rules.layout);

    // JSON blob: the ENTIRE rest of the stream (single write, no inner newlines)
    std::string blob((std::istreambuf_iterator<char>(std::cin)),
                      std::istreambuf_iterator<char>());
    size_t jpos = blob.find("{\"actions_by_day\"");
    if (jpos == std::string::npos) jpos = blob.find("{\"kinds\"");
    if (jpos == std::string::npos) { fprintf(stderr,"no JSON (blob len %zu)\n", blob.size()); return 1; }
    // parse days: nested arrays of ints (depth1=day, depth2=agent, depth3=action)
    std::vector<std::vector<std::vector<int>>> byDay;
    {
        size_t kd = blob.find("\"actions_by_day\":", jpos);
        if (kd == std::string::npos) kd = blob.find("\"days\":", jpos);
        size_t p = blob.find('[', kd);
        int depth = 0;
        std::vector<int> nums;
        std::vector<std::vector<int>> agents;
        for (size_t i=p; i<blob.size(); ++i) {
            char ch = blob[i];
            if (ch=='[') { ++depth; if(depth==3) nums.clear(); }
            else if (ch==']') {
                if (depth==3) { agents.push_back(nums); }
                else if (depth==2) { byDay.push_back(agents); agents.clear(); }
                --depth;
                if (depth==0) break;
            }
            else if (depth==3 && ch>='0'&&ch<='9') {
                int v=atoi(blob.c_str()+i);
                while(i+1<blob.size() && blob[i+1]>='0'&&blob[i+1]<='9') ++i;
                nums.push_back(v);
            } else if (depth==3 && ch=='-') {
                int i2=i+1; int v=atoi(blob.c_str()+i2);
                while(i2<blob.size() && blob[i2]>='0'&&blob[i2]<='9') ++i2;
                i=i2-1; nums.push_back(-v);
            }
        }
    }
    // kinds
    std::array<AgentType, RA_MAX_AGENTS> types{};
    {
        size_t kp = blob.find("\"kinds\":[", jpos);
        int a=0;
        if (kp != std::string::npos)
            for (size_t i=kp+9;i<blob.size() && a<A;++i){
                if (blob[i]=='0'||blob[i]=='1') types[a++]= blob[i]=='0'?AgentType::PATROL:AgentType::REFUEL;
                else if (blob[i]==']') break;
            }
    }
    fprintf(stderr, "replay: %zu days, %d agents, daySteps=%zu\n", byDay.size(), A, daySteps.size());

    // asa dirs: 0=UL,1=UR,2=R,3=LR,4=LL,5=L in THEIR (x=col,y=row) odd/even tables.
    // ours (EVEN_R): compute per (row,dir): offsets. Build mapping by brute force:
    // for each row parity, for each asa dir d: target offset (dr,dc) from their
    // tables; find our dir whose dirOffset equals it.
    auto ourOffset = [&](int r)->std::vector<std::pair<int,int>> {
        std::vector<std::pair<int,int>> off(6);
        for (int d=0; d<6; ++d) {
            // replicate HexGrid::dirOffset for EVEN_R
            bool shiftedRight = !(r & 1);
            int west = shiftedRight ? 0 : -1;
            switch(d){
                case 0: off[d]={-1, west+1}; break;
                case 1: off[d]={0, 1}; break;
                case 2: off[d]={1, west+1}; break;
                case 3: off[d]={1, west}; break;
                case 4: off[d]={0, -1}; break;
                case 5: off[d]={-1, west}; break;
            }
        }
        return off;
    };
    // their tables (odd row): {-1,-1},{0,-1},{+1,0},{0,+1},{-1,+1},{-1,0}
    // (even row): {0,-1},{+1,-1},{+1,0},{+1,+1},{0,+1},{-1,0}
    int theirOdd[6][2]={{-1,-1},{0,-1},{1,0},{0,1},{-1,1},{-1,0}};
    int theirEven[6][2]={{0,-1},{1,-1},{1,0},{1,1},{0,1},{-1,0}};
    // parity probe (dirtest, EVEN_R 2x5): our row0 UL=(dr-1,dc-1) == their
    // ODD-table UL, and our row1 UL=(dr-1,dc0) == their EVEN-table UL — the
    // two layouts pick opposite stagger parities. Map their even<->our odd.
    int map2ours[2][6];
    {
        // KYOGI_FLIP=1: try the non-flipped assignment (assumes foreign
        // layout matches ours). Default stays flipped (asa convention).
        bool flip = !(getenv("KYOGI_FLIP") && atoi(getenv("KYOGI_FLIP")) == 1);
        for (int par=0; par<2; ++par) {
            auto off = ourOffset(par==0?0:1); // row 0 = even, row 1 = odd
            for (int d=0; d<6; ++d) {
                const int* td = ((par==0) == flip) ? theirOdd[d] : theirEven[d];
                int found=-1;
                for (int od=0; od<6; ++od)
                    if (off[od].first==td[1] && off[od].second==td[0]) { found=od; break; }
                map2ours[par][d]=found;
            }
        }
    }

    std::vector<AgentState> states(A);
    for (int a=0;a<A;++a) states[a]={map.agentStartCells[a], cfg.F_max, types[a]};
    long long totP=0, totD=0;
    for (size_t d=0; d<byDay.size(); ++d) {
        if (d >= daySteps.size()) break;
        DayInfo day; day.steps=daySteps[d];
        day.roadState.assign(map.N, RoadState::CLEAR);
        DayPlan plan; plan.perAgent.assign(A, {});
        for (int a=0; a<A && a<(int)byDay[d].size(); ++a) {
            int cur = states[a].cell;
            for (int raw : byDay[d][a]) {
                if (raw >= 0 && raw <= 5) {
                    int r = cur / W;
                    int od = map2ours[r&1][raw];
                    if (od < 0) continue;
                    int nxt = grid.neighbor(cur, od);
                    if (nxt < 0) { continue; } // blocked by border: sim rejects whole plan... clamp: stay
                    plan.perAgent[a].push_back({Action::MOVE, nxt, 0});
                    cur = nxt;
                } else if (raw == 6 || raw == 7) {
                    // stay-marker: WAIT(1) — MUST be preserved: the patrol/refueler
                    // co-location windows are planned around these idles. Dropping
                    // them starves patrols of mid-route refills.
                    plan.perAgent[a].push_back({Action::WAIT, 0, 1});
                } else if (raw < 0) {
                    plan.perAgent[a].push_back({Action::WAIT, 0, -raw});
                }
            }
        }
        SimResult r = hexudon::simulateDay(map, grid, rules, cfg, day, states, plan);
        if (!r.ok) { fprintf(stderr, "day %zu INVALID: code=%d agent=%d idx=%d\n",
                              d, (int)r.errorCode, r.badAgent, r.badActionIdx); }
        else {
            totP += r.portions; totD += r.dayChains.count();
            printf("day %zu: portions=%d daily=%zu\n", d, r.portions, r.dayChains.count());
            for (int a=0;a<A;++a) states[a]=r.endStates[a];
        }
    }
    printf("TOTAL portions=%lld daily=%lld\n", totP, totD);
    return 0;
}
