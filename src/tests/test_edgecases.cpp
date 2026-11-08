// Edge-case suite for the solver layer: degenerate maps, extreme budgets,
// refueling corner cases, EOD optimizer boundaries.
#include "solver/solvers.hpp"
#include "solver/config.hpp"
#include "core/dijkstra.hpp"
#include <cstdio>
#include <memory>
#include <random>
using namespace hexudon;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); ++failures; } } while (0)

static GameMap mkMap(int H, int W, std::vector<Terrain> terr) {
    GameMap m; m.H=H; m.W=W; m.N=H*W; m.terrain=terr; return m;
}

static DayInfo mkDay(int N, int steps, RoadState rs = RoadState::CLEAR) {
    DayInfo d; d.steps=steps; d.roadState.assign(N, rs); return d;
}

// ---------- A. Degenerate geometry ----------
static void testAllPondExceptSpawns() {
    // 8x8, everything POND except 3 cells (agent starts + 1 spot chain 0)
    std::vector<Terrain> t(64, Terrain::POND);
    t[0] = Terrain::PLAIN; t[1] = Terrain::PLAIN; t[9] = Terrain::PLAIN;
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0, 1, 9};
    m.spots.push_back({9, 0, 1});
    m.numChains = 1;
    RuleVariant rules; Config cfg;
    HexGrid grid(m, rules.layout);
    DayInfo day = mkDay(m.N, 50);
    auto ap = std::make_unique<ApspTables>();
    std::vector<int> dests = {9, 0, 1};
    ap->computeDestinations(grid, day, dests);
    int A = 3;
    std::vector<AgentState> states = {{0,cfg.F_max,AgentType::PATROL},{1,cfg.F_max,AgentType::PATROL},{9,cfg.F_max,AgentType::PATROL}};
    std::array<AgentType, MAX_AGENTS> types{};
    for (int a = 0; a < 3; ++a) types[a] = AgentType::PATROL;
    RoleAssigner<CoreSimulator> ra(m, grid, rules, cfg, *ap);
    Schedule sched = ra.greedyRollout(states, day, types);
    PlanCompiler comp; comp.ap=ap.get(); comp.grid=&grid; comp.map=&m; comp.cfg=&cfg;
    DayPlan plan;
    comp.compile(day, states, sched, types, plan);
    CoreSimulator cs;
    SimResult r = cs.simulate(m, grid, rules, cfg, day, states, plan);
    CHECK(r.ok, "all-pond map: plan must be legal");
    // r.portions depends on whether 0->9 is adjacent (layout dependent): 0..1 max
    CHECK(r.portions <= 1, "all-pond: at most 1 portion collectible");
}

static void testSingleSpotSingleChain() {
    std::vector<Terrain> t(64, Terrain::PLAIN);
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0, 1, 2};
    m.spots.push_back({63, 0, 3});
    m.numChains = 1;
    RuleVariant rules; Config cfg;
    HexGrid grid(m, rules.layout);
    DayInfo day = mkDay(m.N, 200);
    auto ap = std::make_unique<ApspTables>();
    ap->computeDestinations(grid, day, std::vector<int>{63, 0, 1, 2});
    std::vector<AgentState> states = {{0,cfg.F_max,AgentType::PATROL},{1,cfg.F_max,AgentType::PATROL},{2,cfg.F_max,AgentType::PATROL}};
    std::array<AgentType, MAX_AGENTS> types{};
    for (int a = 0; a < 3; ++a) types[a] = AgentType::PATROL;
    RoleAssigner<CoreSimulator> ra(m, grid, rules, cfg, *ap);
    Schedule sched = ra.greedyRollout(states, day, types);
    PlanCompiler comp; comp.ap=ap.get(); comp.grid=&grid; comp.map=&m; comp.cfg=&cfg;
    DayPlan plan;
    comp.compile(day, states, sched, types, plan);
    CoreSimulator cs;
    SimResult r = cs.simulate(m, grid, rules, cfg, day, states, plan);
    CHECK(r.ok, "1-spot: legal");
    // Greedy policy: STRICT claiming (1 claim/spot/day). Loose maxStock
    // claiming (multi-agent same-spot) is LEGAL per the rules (sim permits
    // 1 harvest/agent/spot/day up to maxStock) but regressed 本選-format
    // A/B (36 vs 45 portions game-1): duplicate journeys shadow patrols on
    // multi-spot maps. Strict: first claimant wins, others idle.
    CHECK(r.portions == 1, "1-spot: strict claiming yields 1 portion (policy)");
}

// ---------- B. Extreme day budgets ----------
static void testTinyDay() {
    std::vector<Terrain> t(64, Terrain::PLAIN);
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0};
    m.spots.push_back({10, 0, 1});
    m.numChains = 1;
    RuleVariant rules; Config cfg;
    HexGrid grid(m, rules.layout);
    for (int steps : {0, 1, 2, 3}) {
        DayInfo day = mkDay(m.N, steps);
        auto ap = std::make_unique<ApspTables>();
        ap->computeDestinations(grid, day, std::vector<int>{10, 0});
        std::vector<AgentState> states = {{0,cfg.F_max,AgentType::PATROL}};
        std::array<AgentType, MAX_AGENTS> types{};
        types[0] = AgentType::PATROL;
        RoleAssigner<CoreSimulator> ra(m, grid, rules, cfg, *ap);
        Schedule sched = ra.greedyRollout(states, day, types);
        PlanCompiler comp; comp.ap=ap.get(); comp.grid=&grid; comp.map=&m; comp.cfg=&cfg;
        DayPlan plan;
        comp.compile(day, states, sched, types, plan);
        CoreSimulator cs;
        SimResult r = cs.simulate(m, grid, rules, cfg, day, states, plan);
        CHECK(r.ok, "tiny day legal");
    }
}

// ---------- C. Fuel extremes ----------
static void testZeroFuelPatrol() {
    std::vector<Terrain> t(64, Terrain::PLAIN);
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0, 1};
    m.spots.push_back({5, 0, 1});
    m.numChains = 1;
    RuleVariant rules; Config cfg;
    HexGrid grid(m, rules.layout);
    DayInfo day = mkDay(m.N, 100);
    auto ap = std::make_unique<ApspTables>();
    ap->computeDestinations(grid, day, std::vector<int>{5, 0, 1});
    // patrol starts with ZERO fuel + a refueler spawned ON it
    std::vector<AgentState> states = {{0,0,AgentType::PATROL},{0,0,AgentType::REFUEL}};
    std::array<AgentType, MAX_AGENTS> types{};
    types[0] = AgentType::PATROL; types[1] = AgentType::REFUEL;
    RoleAssigner<CoreSimulator> ra(m, grid, rules, cfg, *ap);
    Schedule sched = ra.greedyRollout(states, day, types);
    // greedy assumes refuel... but meets need refueler to co-idle. Patrol starts
    // fuel-less at refueler's cell: with BOTH_IDLE both idle at t=0 => refill.
    PlanCompiler comp; comp.ap=ap.get(); comp.grid=&grid; comp.map=&m; comp.cfg=&cfg;
    DayPlan plan;
    comp.compile(day, states, sched, types, plan);
    CoreSimulator cs;
    SimResult r = cs.simulate(m, grid, rules, cfg, day, states, plan);
    CHECK(r.ok, "zero-fuel patrol + co-located refueler: legal");
}

static void testFuelOne() {
    // F_max = 1: patrol can make exactly one plain move. Verify no illegal plan.
    std::vector<Terrain> t(64, Terrain::PLAIN);
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0};
    m.spots.push_back({1, 0, 1});
    m.numChains = 1;
    RuleVariant rules; Config cfg;
    cfg.F_max = 1;
    HexGrid grid(m, rules.layout);
    DayInfo day = mkDay(m.N, 100);
    auto ap = std::make_unique<ApspTables>();
    ap->computeDestinations(grid, day, std::vector<int>{1, 0});
    std::vector<AgentState> states = {{0,1,AgentType::PATROL}};
    std::array<AgentType, MAX_AGENTS> types{};
    types[0] = AgentType::PATROL;
    RoleAssigner<CoreSimulator> ra(m, grid, rules, cfg, *ap);
    Schedule sched = ra.greedyRollout(states, day, types);
    PlanCompiler comp; comp.ap=ap.get(); comp.grid=&grid; comp.map=&m; comp.cfg=&cfg;
    DayPlan plan;
    comp.compile(day, states, sched, types, plan);
    CoreSimulator cs;
    SimResult r = cs.simulate(m, grid, rules, cfg, day, states, plan);
    CHECK(r.ok, "F_max=1: legal");
    CHECK(r.portions >= 0, "sanity");
}

// ---------- D. Greedy early-exit regression: stuck patrol must not block others ----------
static void testStuckPatrolDoesNotBlockOthers() {
    // patrol 0 trapped in a pond pocket (can't reach ANY spot),
    // patrol 1 in the open with plenty of spots.
    std::vector<Terrain> t(64, Terrain::PLAIN);
    // pocket: cells 0,8 sealed off (row 0-1 col 0) — make ring of POND around cell 0
    t[1] = Terrain::POND; t[8] = Terrain::POND;
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0, 20};
    m.spots.push_back({30, 0, 1});
    m.spots.push_back({40, 1, 1});
    m.numChains = 2;
    RuleVariant rules; Config cfg;
    HexGrid grid(m, rules.layout);
    DayInfo day = mkDay(m.N, 300);
    auto ap = std::make_unique<ApspTables>();
    ap->computeDestinations(grid, day, std::vector<int>{30, 40, 0, 20});
    std::vector<AgentState> states = {{0,cfg.F_max,AgentType::PATROL},{20,cfg.F_max,AgentType::PATROL}};
    std::array<AgentType, MAX_AGENTS> types{};
    types[0] = AgentType::PATROL; types[1] = AgentType::PATROL;
    RoleAssigner<CoreSimulator> ra(m, grid, rules, cfg, *ap);
    Schedule sched = ra.greedyRollout(states, day, types);
    CHECK(sched.len[1] >= 1, "stuck patrol must NOT stop healthy patrol from collecting");
}

// ---------- E. MEET at current cell (zero-length path) ----------
static void testMeetAtSpawn() {
    std::vector<Terrain> t(64, Terrain::PLAIN);
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0, 0}; // same spawn cell!
    m.spots.push_back({20, 0, 1});
    m.numChains = 1;
    RuleVariant rules; Config cfg;
    HexGrid grid(m, rules.layout);
    DayInfo day = mkDay(m.N, 100);
    auto ap = std::make_unique<ApspTables>();
    ap->computeDestinations(grid, day, std::vector<int>{20, 0});
    std::vector<AgentState> states = {{0,cfg.F_max,AgentType::PATROL},{0,0,AgentType::REFUEL}};
    std::array<AgentType, MAX_AGENTS> types{};
    types[0] = AgentType::PATROL; types[1] = AgentType::REFUEL;
    // hand-build a schedule: meet AT SPAWN (spot 20 is far; rendezvous = spot cell)
    // Instead force: patrol low fuel so greedy inserts MEET first.
    states[0].fuel = 3;
    RoleAssigner<CoreSimulator> ra(m, grid, rules, cfg, *ap);
    Schedule sched = ra.greedyRollout(states, day, types);
    PlanCompiler comp; comp.ap=ap.get(); comp.grid=&grid; comp.map=&m; comp.cfg=&cfg;
    DayPlan plan;
    comp.compile(day, states, sched, types, plan);
    CoreSimulator cs;
    SimResult r = cs.simulate(m, grid, rules, cfg, day, states, plan);
    CHECK(r.ok, "meet-at-spawn scenario: legal");
    if (r.ok) CHECK(r.endStates[0].fuel >= 3, "no fuel burned below start if nothing feasible");
}

// ---------- F. MAX_MACRO saturation ----------
static void testMacroSaturation() {
    // 8x8 plain, MANY spots closely packed => greedy will try to fill 96 macros
    std::vector<Terrain> t(64, Terrain::PLAIN);
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0};
    int chain = 0;
    for (int cell = 1; cell < 64 && (int)m.spots.size() < 63; ++cell) {
        m.spots.push_back({cell, chain % 5, 1});
        ++chain;
    }
    m.numChains = 5;
    RuleVariant rules; Config cfg;
    HexGrid grid(m, rules.layout);
    DayInfo day = mkDay(m.N, 100000); // effectively unlimited steps
    auto ap = std::make_unique<ApspTables>();
    std::vector<int> dests;
    for (auto& s : m.spots) dests.push_back(s.cell);
    dests.push_back(0);
    ap->computeDestinations(grid, day, dests);
    std::vector<AgentState> states = {{0,cfg.F_max,AgentType::PATROL}};
    std::array<AgentType, MAX_AGENTS> types{};
    types[0] = AgentType::PATROL;
    RoleAssigner<CoreSimulator> ra(m, grid, rules, cfg, *ap);
    Schedule sched = ra.greedyRollout(states, day, types);
    CHECK(sched.len[0] <= MAX_MACRO, "greedy respects MAX_MACRO bound");
    PlanCompiler comp; comp.ap=ap.get(); comp.grid=&grid; comp.map=&m; comp.cfg=&cfg;
    DayPlan plan;
    comp.compile(day, states, sched, types, plan);
    CoreSimulator cs;
    SimResult r = cs.simulate(m, grid, rules, cfg, day, states, plan);
    CHECK(r.ok, "macro saturation: legal");
}

// ---------- G. EOD optimizer boundaries ----------
static void testEodAllRoad() {
    // everything Road except spawns: EOD can't find a non-Road cell -> must no-op
    std::vector<Terrain> t(64, Terrain::ROAD);
    t[0] = Terrain::PLAIN; t[9] = Terrain::PLAIN;
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0};
    m.spots.push_back({40, 0, 1});
    m.numChains = 1;
    RuleVariant rules; Config cfg;
    HexGrid grid(m, rules.layout);
    DayInfo day = mkDay(m.N, 20); // short day -> lots of idle
    auto ap = std::make_unique<ApspTables>();
    ap->computeDestinations(grid, day, std::vector<int>{40, 0});
    std::vector<AgentState> states = {{0,cfg.F_max,AgentType::PATROL}};
    std::array<AgentType, MAX_AGENTS> types{};
    types[0] = AgentType::PATROL;
    DayPlan plan; // empty plan = all forced wait
    plan.perAgent.assign(1, {});
    EndOfDayOptimizer eod;
    eod.ap=ap.get(); eod.grid=&grid; eod.map=&m; eod.cfg=&cfg;
    DayPlan patched = plan;
    eod.apply(day, states, {}, false, patched);
    CoreSimulator cs;
    SimResult r = cs.simulate(m, grid, rules, cfg, day, states, patched);
    CHECK(r.ok, "EOD all-road map: patched plan still legal");
}

static void testEodNoIdle() {
    // day exactly consumed: no room to patch -> plan unchanged
    std::vector<Terrain> t(64, Terrain::PLAIN);
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0};
    m.spots.push_back({1, 0, 1}); // adjacent
    m.numChains = 1;
    RuleVariant rules; Config cfg;
    HexGrid grid(m, rules.layout);
    DayInfo day = mkDay(m.N, 2); // one plain move fills the day exactly
    auto ap = std::make_unique<ApspTables>();
    ap->computeDestinations(grid, day, std::vector<int>{1, 0});
    std::vector<AgentState> states = {{0,cfg.F_max,AgentType::PATROL}};
    DayPlan plan;
    plan.perAgent.assign(1, {{{Action::MOVE, 1, 0}}});
    EndOfDayOptimizer eod;
    eod.ap=ap.get(); eod.grid=&grid; eod.map=&m; eod.cfg=&cfg;
    DayPlan patched = plan;
    eod.apply(day, states, {1}, false, patched);
    CHECK(patched.perAgent[0].size() == plan.perAgent[0].size(),
          "EOD must not patch when idle < 2 (replay-time idle is 0)");
}

// ---------- H. Refueler too slow for meet ----------
static void testRefuelerTooSlow() {
    // refueler starts far away; patrol low on fuel heads to a spot expecting a
    // refill that cannot happen -> compile must not rely on it (no crash, plan legal)
    std::vector<Terrain> t(64, Terrain::PLAIN);
    GameMap m = mkMap(8, 8, t);
    m.agentStartCells = {0, 63}; // opposite corners
    m.spots.push_back({1, 0, 1});
    m.numChains = 1;
    RuleVariant rules; Config cfg;
    HexGrid grid(m, rules.layout);
    DayInfo day = mkDay(m.N, 10); // very short day: refueler (needs ~14 steps) can't reach
    auto ap = std::make_unique<ApspTables>();
    ap->computeDestinations(grid, day, std::vector<int>{1, 0, 63});
    std::vector<AgentState> states = {{0,4,AgentType::PATROL},{63,0,AgentType::REFUEL}};
    std::array<AgentType, MAX_AGENTS> types{};
    types[0] = AgentType::PATROL; types[1] = AgentType::REFUEL;
    RoleAssigner<CoreSimulator> ra(m, grid, rules, cfg, *ap);
    Schedule sched = ra.greedyRollout(states, day, types);
    PlanCompiler comp; comp.ap=ap.get(); comp.grid=&grid; comp.map=&m; comp.cfg=&cfg;
    DayPlan plan;
    comp.compile(day, states, sched, types, plan);
    CoreSimulator cs;
    SimResult r = cs.simulate(m, grid, rules, cfg, day, states, plan);
    CHECK(r.ok, "refueler-too-slow: legal plan (truncated, no phantom refill)");
}

// ---------- I. Randomized stress: legal-plan invariant across weird configs ----------
static void testStressLegalPlans() {
    std::mt19937 rng(31337);
    int checks = 0;
    for (int trial = 0; trial < 60; ++trial) {
        int H = 8 + rng()%6, W = 8 + rng()%6;
        GameMap m; m.H=H; m.W=W; m.N=H*W;
        m.terrain.assign(m.N, Terrain::PLAIN);
        int mode = trial % 4;
        for (int i = 0; i < m.N; ++i) {
            if (mode == 0) m.terrain[i] = (rng()%100 < 40) ? Terrain::POND : Terrain::PLAIN;
            else if (mode == 1) m.terrain[i] = (rng()%100 < 70) ? Terrain::MOUNTAIN : Terrain::PLAIN;
            else if (mode == 2) m.terrain[i] = (rng()%100 < 60) ? Terrain::ROAD : Terrain::PLAIN;
            else m.terrain[i] = (i % 3 == 0) ? Terrain::POND : Terrain::PLAIN;
        }
        m.agentStartCells.clear();
        int A = 3 + rng()%6;
        std::vector<int> free;
        for (int i = 0; i < m.N; ++i) if (m.terrain[i] != Terrain::POND) free.push_back(i);
        if ((int)free.size() < A + 1) continue;
        std::shuffle(free.begin(), free.end(), rng);
        for (int a = 0; a < A; ++a) m.agentStartCells.push_back(free[a]);
        int nSpots = 1 + rng()%20;
        for (int s = 0; s < nSpots && A + s < (int)free.size(); ++s)
            m.spots.push_back({free[A + s], s % std::max(1, nSpots/2), 1 + (int)(rng()%A)});
        m.numChains = 0;
        for (auto& s : m.spots) m.numChains = std::max(m.numChains, s.chain + 1);
        if (m.spots.empty()) continue;

        RuleVariant rules; Config cfg;
        if (rng()%3 == 0) cfg.F_max = 2 + rng()%5; // sometimes tiny tanks
        HexGrid grid(m, rules.layout);
        DayInfo day = mkDay(m.N, 2 + rng()%200, (RoadState)(rng()%3));
        auto ap = std::make_unique<ApspTables>();
        std::vector<int> dests;
        for (auto& s : m.spots) dests.push_back(s.cell);
        for (int c : m.agentStartCells) dests.push_back(c);
        std::sort(dests.begin(), dests.end());
        dests.erase(std::unique(dests.begin(), dests.end()), dests.end());
        ap->computeDestinations(grid, day, dests);

        std::vector<AgentState> states(A);
        for (int a = 0; a < A; ++a)
            states[a] = {m.agentStartCells[a], (rng()%2) ? cfg.F_max : (int)(rng()%(cfg.F_max+1)), AgentType::PATROL};
        // random role split incl. extremes: all-patrol, single-patrol
        std::array<AgentType, MAX_AGENTS> types{};
        int K = 1 + rng()%A;
        for (int a = 0; a < A; ++a) { types[a] = (a < K) ? AgentType::PATROL : AgentType::REFUEL; states[a].type = types[a]; }

        fprintf(stderr, "=== trial %d A=%d K=%d steps=%d road=%d ===\n", trial, A, K, day.steps, (int)day.roadState[0]);
        RoleAssigner<CoreSimulator> ra(m, grid, rules, cfg, *ap);
        Schedule sched = ra.greedyRollout(states, day, types);
        PlanCompiler comp; comp.ap=ap.get(); comp.grid=&grid; comp.map=&m; comp.cfg=&cfg;
        DayPlan plan;
        comp.compile(day, states, sched, types, plan);
        CoreSimulator cs;
        SimResult r = cs.simulate(m, grid, rules, cfg, day, states, plan);
        if (!r.ok) fprintf(stderr, "ILLEGAL err=%d K=%d steps=%d agent=%d idx=%d\n", (int)r.errorCode, K, day.steps, r.badAgent, r.badActionIdx);
        // EOD patch + revalidate
        DayPlan patched = plan;
        EndOfDayOptimizer eod;
        eod.ap=ap.get(); eod.grid=&grid; eod.map=&m; eod.cfg=&cfg;
        std::vector<int> stock(m.spots.size(), 1);
        eod.apply(day, states, stock, false, patched);
        SimResult r2 = cs.simulate(m, grid, rules, cfg, day, states, patched);
        if (!r2.ok) {
            fprintf(stderr, "EOD-ILLEGAL err=%d K=%d steps=%d agent=%d idx=%d starts=", (int)r2.errorCode, K, day.steps, r2.badAgent, r2.badActionIdx);
            for (int aa = 0; aa < (int)plan.perAgent.size(); ++aa) {
                fprintf(stderr, " [a%d]", aa);
                for (auto& ac : patched.perAgent[aa])
                    fprintf(stderr, "(%d,%d,%d)", (int)ac.kind, ac.target, ac.k);
            }
            for (auto& st : states) fprintf(stderr, "(%d,f%d,t%d)", st.cell, st.fuel, (int)st.type);
            fprintf(stderr, "\n");
        }
        CHECK(r2.ok, "stress: EOD-patched plan must always be legal");
        ++checks;
    }
    printf("stress legal-plan checks: %d configurations\n", checks);
}

int main() {
    testAllPondExceptSpawns();
    testSingleSpotSingleChain();
    testTinyDay();
    testZeroFuelPatrol();
    testFuelOne();
    testStuckPatrolDoesNotBlockOthers();
    testMeetAtSpawn();
    testMacroSaturation();
    testEodAllRoad();
    testEodNoIdle();
    testRefuelerTooSlow();
    testStressLegalPlans();
    if (failures == 0) printf("=== EDGE-CASE SUITE: ALL PASS ===\n");
    else printf("=== EDGE FAILURES: %d ===\n", failures);
    return failures != 0;
}
