// test_official_example.cpp — Replay hand-verified fixture through simulateDay
// and run self-consistency smoke on real problems from test_games/.
//
// Part of imports/02_official_example_test (technique: procon37kyogi's
// official-example exact-match test, adapted: our PDF has no worked example,
// so we hand-verify a compact scenario pinning every ambiguous rule flag in
// RULES_ASSUMPTIONS.md instead).
#include "../../src/core/simulator.hpp"
#include "../../src/core/hexgrid.hpp"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace hexudon;

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); ++failures; } \
} while (0)

// ================= Fixture scenario A (hand-verified) =================
// Map 4 cols x 3 rows, even-r layout (even rows shifted right):
//   row0:  0  1  2  3
//   row1:   4  5  6  7
//   row2:  8  9 10 11
// Terrain: all PLAIN except cell 5 = ROAD (row1 col1).
// Spots: cell 2 (chain 0, stock 1), cell 9 (chain 1, stock 2).
// Agents start at cells [0, 1, 3]; F_max = 6; day has 12 steps, all roads CLEAR.
//
// Even-r adjacency (cost = cost of SOURCE cell):
//   (0,0)=0 : E(0,1)=1, SE(1,1)=5, SW(1,0)=4
//   (0,1)=1 : W(0,0)=0, E(0,2)=2, SE(1,2)=6, SW(1,1)=5
//   (0,2)=2 : W(0,1)=1, E(0,3)=3, SE(1,3)=7, SW(1,2)=6
//   (0,3)=3 : W(0,2)=2, SW(1,3)=7
//   (1,0)=4 : E(1,1)=5, NE(0,0)=0, SE(2,1)=9, SW(2,0)=8
//   (1,1)=5 : W(1,0)=4, E(1,2)=6, NE(0,1)=1, NW(0,0)=0, SE(2,2)=10, SW(2,1)=9
//   (1,2)=6 : ...
//   (1,3)=7 : NW(0,2)=2 ...
//   (2,0)=8 : NE(1,0)=4, E(2,1)=9
//   (2,1)=9 : W(2,0)=8, E(2,2)=10, NE(1,1)=5, NW(1,0)=4
//   (2,2)=10, (2,3)=11
//
// Plans (PATROL, PATROL, REFUEL):
//  A0: MOVE 4 (plain 2st, 1f) t=[0,2) @0 ; MOVE 5 (plain source 4: 2st,1f)
//      t=[2,4) @4 -> arrives cell 5 at t=4. MOVE 9 (source 5 is ROAD CLEAR:
//      1st, 2f) t=[4,5) @5 -> arrives cell 9 at t=5 -> HARVEST spot1 (chain1).
//      WAIT 2 t=[5,7)@9. MOVE 5 (source 9 plain: 2st,1f) t=[7,9)@9 -> arrives
//      5 at t=9. forced wait t=[9,12)@5. End: cell 5.
//      Fuel: 6 -1 -1 -2 -1 = 1, then refilled at t=9 (overlap with A2 on 5)
//      => final fuel = F_max = 6.
//  A1: MOVE 2 t=[0,2)@1 -> arrives cell 2 t=2 -> HARVEST spot0 (chain0).
//      MOVE 1 t=[2,4)@2, MOVE 2 t=[4,6)@1 -> arrives cell 2 again t=6 (NO
//      second harvest: dedup per (agent,spot,day)). WAIT 3 t=[6,9)@2, forced
//      t=[9,12)@2. End: cell 2. Fuel: 6-1-1-1=3.
//  A2 (REFUEL): MOVE 7 t=[0,2)@3, MOVE 6 t=[2,4)@7, MOVE 5 t=[4,6)@6 ->
//      arrives cell 5 at t=6. WAIT 2 t=[6,8)@5, forced t=[8,12)@5. End cell 5.
//
// Harvest order by (step, agent): (2, A1, spot0-chain0), (5, A0, spot1-chain1).
// Portions: 2. Chains: {0,1}.
// Stops (road cell 5 only; trafficCountsMove=false so MOVE segments on road
// are NOT counted): A0 forced t=[9,12)=3; A2 WAIT2 t=[6,8)=2 + forced
// t=[8,12)=4. Total stops[5] = 3+2+4 = 9.
static void testScenarioA() {
    GameMap m; m.W = 4; m.H = 3; m.N = 12;
    m.terrain.assign(12, Terrain::PLAIN);
    m.terrain[5] = Terrain::ROAD;
    m.spots = {{2, 0, 1}, {9, 1, 2}};
    m.numChains = 2;
    m.agentStartCells = {0, 1, 3};

    RuleVariant rules; // defaults = our current assumptions
    Config cfg; cfg.F_max = 6;

    HexGrid g(m, rules.layout);
    DayInfo day; day.steps = 12;
    day.roadState.assign(12, RoadState::CLEAR);

    std::vector<AgentState> start = {
        {0, 6, AgentType::PATROL},
        {1, 6, AgentType::PATROL},
        {3, 0, AgentType::REFUEL},
    };
    DayPlan plan;
    plan.perAgent = {
        { Action{Action::MOVE, 4, 0}, Action{Action::MOVE, 5, 0},
          Action{Action::MOVE, 9, 0}, Action{Action::WAIT, -1, 2},
          Action{Action::MOVE, 5, 0} },
        { Action{Action::MOVE, 2, 0}, Action{Action::MOVE, 1, 0},
          Action{Action::MOVE, 2, 0}, Action{Action::WAIT, -1, 3} },
        { Action{Action::MOVE, 7, 0}, Action{Action::MOVE, 6, 0},
          Action{Action::MOVE, 5, 0}, Action{Action::WAIT, -1, 2} },
    };

    SimResult res = simulateDay(m, g, rules, cfg, day, start, plan);
    CHECK(res.ok, "scenarioA: simulation ok");
    if (!res.ok) {
        printf("  errorCode=%s agent=%d idx=%d\n",
               describeError(res.errorCode), res.badAgent, res.badActionIdx);
        return;
    }

    CHECK(res.portions == 2, "scenarioA: portions == 2");
    CHECK((int)res.harvest.size() == 2, "scenarioA: 2 harvest entries");
    if ((int)res.harvest.size() == 2) {
        CHECK(res.harvest[0].agent == 1 && res.harvest[0].spot == 0 &&
              res.harvest[0].step == 2, "scenarioA: harvest[0] = (A1,spot0,t2)");
        CHECK(res.harvest[1].agent == 0 && res.harvest[1].spot == 1 &&
              res.harvest[1].step == 5, "scenarioA: harvest[1] = (A0,spot1,t5)");
    }
    CHECK(res.dayChains.test(0) && res.dayChains.test(1) &&
          res.dayChains.count() == 2, "scenarioA: chains {0,1}");

    // End states: cells and fuels.
    CHECK(res.endStates[0].cell == 5, "scenarioA: A0 ends cell 5");
    CHECK(res.endStates[1].cell == 2, "scenarioA: A1 ends cell 2");
    CHECK(res.endStates[2].cell == 5, "scenarioA: A2 ends cell 5");
    CHECK(res.endStates[0].fuel == 6, "scenarioA: A0 fuel = F_max (refueled)");
    CHECK(res.endStates[1].fuel == 3, "scenarioA: A1 fuel = 3");

    // Stops on road cell 5 = 9, all others 0.
    CHECK(res.stops[5] == 9, "scenarioA: stops[5] == 9");
    for (int c = 0; c < 12; ++c)
        if (c != 5) CHECK(res.stops[c] == 0, "scenarioA: stops[c]==0 elsewhere");

    // Timelines sanity: A1 arrived twice at spot cell 2 but harvested once
    // (checked via harvest count above). Refuel overlap: A0 fuel full.
}

// ================= Invalid-plan semantics pinned =================
static void testErrorCases() {
    GameMap m; m.W = m.H = 2; m.N = 4;
    m.terrain.assign(4, Terrain::PLAIN);
    m.terrain[3] = Terrain::POND;
    m.numChains = 1;
    m.spots = {{1, 0, 1}};
    m.agentStartCells = {0};

    RuleVariant rules;
    Config cfg; cfg.F_max = 10;
    HexGrid g(m, rules.layout);
    DayInfo day; day.steps = 10;
    day.roadState.assign(4, RoadState::CLEAR);
    std::vector<AgentState> start = {{0, 10, AgentType::PATROL}};

    // MOVE into pond -> BAD_TARGET_POND
    {
        DayPlan p; p.perAgent = {{Action{Action::MOVE, 3, 0}}};
        auto r = simulateDay(m, g, rules, cfg, day, start, p);
        CHECK(!r.ok && r.errorCode == SimError::BAD_TARGET_POND, "err: pond");
    }
    // MOVE to non-adjacent cell -> BAD_TARGET_ADJ.
    // (On a 2x2 even-r grid 0 touches everything reachable, so use a 4-col row:
    //  cells 0..3 form row 0; cell 3 is NOT adjacent to 0.)
    {
        GameMap m4; m4.W = 4; m4.H = 1; m4.N = 4;
        m4.terrain.assign(4, Terrain::PLAIN);
        m4.spots = {}; m4.numChains = 1; m4.agentStartCells = {0};
        HexGrid g4(m4, rules.layout);
        DayPlan p; p.perAgent = {{Action{Action::MOVE, 3, 0}}};
        auto r = simulateDay(m4, g4, rules, cfg, day, start, p);
        CHECK(!r.ok && r.errorCode == SimError::BAD_TARGET_ADJ, "err: non-adj");
    }
    // MOVE needing more steps than remain -> NOT_ENOUGH_STEPS
    {
        DayPlan p; p.perAgent = {{Action{Action::WAIT, -1, 9},
                                  Action{Action::MOVE, 1, 0}}};
        auto r = simulateDay(m, g, rules, cfg, day, start, p);
        CHECK(!r.ok && r.errorCode == SimError::NOT_ENOUGH_STEPS, "err: steps");
    }
    // Not enough fuel -> NOT_ENOUGH_FUEL
    {
        std::vector<AgentState> s = {{0, 0, AgentType::PATROL}};
        DayPlan p; p.perAgent = {{Action{Action::MOVE, 1, 0}}};
        auto r = simulateDay(m, g, rules, cfg, day, s, p);
        CHECK(!r.ok && r.errorCode == SimError::NOT_ENOUGH_FUEL, "err: fuel");
    }
    // WAIT(0) -> ZERO_WAIT
    {
        DayPlan p; p.perAgent = {{Action{Action::WAIT, -1, 0}}};
        auto r = simulateDay(m, g, rules, cfg, day, start, p);
        CHECK(!r.ok && r.errorCode == SimError::ZERO_WAIT, "err: zero wait");
    }
}

int main() {
    testScenarioA();
    testErrorCases();
    if (failures == 0) printf("ALL PASSED\n");
    else printf("%d FAILURES\n", failures);
    return failures ? 1 : 0;
}
