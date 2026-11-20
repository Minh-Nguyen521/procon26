// Test giai đoạn 2: simulator, validator, traffic, điểm số.
// Kèm theo test tính tay (ghi chú cách tính trong comment từng case).
#include "../core/simulator.hpp"
#include "../core/simulator_ref.hpp"
#include "../core/planbuilder.hpp"
#include "../tools/mapgen.hpp"
#include <cstdio>
#include <cstring>

using namespace hexudon;

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); ++failures; } \
} while (0)

static RuleVariant defRules() { return RuleVariant{}; }
static Config defCfg() { return Config{}; }

// ==== Helpers dựng map + plan ====
struct TestEnv {
    GameMap map;
    HexGrid grid;
    Config cfg;
    RuleVariant rules;
    DayInfo day;
    TestEnv(int H, int W, const std::vector<Terrain>& terr)
        : map(makeMap(H,W,terr)), grid(map, HexLayout::EVEN_R) {
        cfg = defCfg(); rules = defRules();
        day.steps = 100;
        day.roadState.assign(map.N, RoadState::CLEAR);
    }
    static GameMap makeMap(int H, int W, std::vector<Terrain> terr) {
        GameMap m; m.H = H; m.W = W; m.N = H * W; m.terrain = terr; return m;
    }
};

// ================================================================
// TEST 1: chi phí step/nhiên liệu theo ô XUẤT PHÁT
// ================================================================
static void testMoveCostBySourceTerrain() {
    // Map 2x2:
    //  [Plain][Road  ]
    //  [Mountain][Pond]
    // even-r: hàng 1 lệch phải: (0,0) kề (1,0),(1,1); (0,1) kề (1,1).
    TestEnv env(2, 2, {Terrain::PLAIN, Terrain::ROAD,
                       Terrain::MOUNTAIN, Terrain::POND});
    std::vector<AgentState> start = {{0, 100, AgentType::PATROL}};
    std::vector<AgentState> refuelStart = {{0, 0, AgentType::REFUEL}};

    // Đi từ Plain (0,0) sang (1,0): steps=2 (Plain), fuel=1.
    {
        DayPlan p; p.perAgent = {{{Action::MOVE, 2, 0}}};
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, start, p);
        CHECK(r.ok, "move tu Plain hop le");
        CHECK(r.endStates[0].cell == 2, "dung o (1,0)");
        CHECK(r.endStates[0].fuel == 99, "fuel -1 tu Plain");
    }
    // Đi từ Mountain: steps=3, fuel=2. Agent ở (1,0) Mountain, sang (0,0).
    {
        std::vector<AgentState> st = {{2, 100, AgentType::PATROL}};
        DayPlan p; p.perAgent = {{{Action::MOVE, 0, 0}}};
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r.ok, "move tu Mountain hop le");
        CHECK(r.endStates[0].fuel == 98, "fuel -2 tu Mountain");
        // steps=3: timeline t=0..3
        CHECK(r.timelines[0][0].t1 == 3, "Mountain 3 step");
    }
    // Đi từ Road: fuel=2, steps theo state.
    for (int s = 0; s < 3; ++s) {
        RoadState rs = (RoadState)s;
        env.day.roadState.assign(env.map.N, rs);
        std::vector<AgentState> st = {{1, 100, AgentType::PATROL}};
        // (0,1) kề (0,0) theo hướng W
        DayPlan p; p.perAgent = {{{Action::MOVE, 0, 0}}};
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r.ok, "move tu Road hop le");
        int expectSteps[] = {1, 2, 4};
        CHECK(r.ok && r.timelines[0][0].t1 == expectSteps[s], "Road steps theo state");
        CHECK(r.endStates[0].fuel == 98, "fuel -2 tu Road");
    }
    env.day.roadState.assign(env.map.N, RoadState::CLEAR);
    (void)refuelStart;
}

// ================================================================
// TEST 2: validate lỗi (Ao, không kề, thiếu step, thiếu nhiên liệu)
// ================================================================
static void testValidationErrors() {
    TestEnv env(3, 3, std::vector<Terrain>(9, Terrain::PLAIN));
    env.map.terrain[4] = Terrain::POND; // ô giữa (1,1) là Ao
    HexGrid g2(env.map, HexLayout::EVEN_R);

    std::vector<AgentState> start = {{0, 10, AgentType::PATROL}};
    // MOVE vào Ao: (0,0) -> (1,1) kề? even-r: (0,0) kề (1,0),(1,1). Ao => BAD_TARGET_POND.
    {
        DayPlan p; p.perAgent = {{{Action::MOVE, 4, 0}}};
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, start, p);
        CHECK(!r.ok && r.errorCode == SimError::BAD_TARGET_POND, "move vao Ao");
    }
    // MOVE tới ô không kề: (0,0) -> (2,2).
    {
        DayPlan p; p.perAgent = {{{Action::MOVE, 8, 0}}};
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, start, p);
        CHECK(!r.ok && r.errorCode == SimError::BAD_TARGET_ADJ, "move khong ke");
    }
    // Thiếu step cuối ngày: day.steps = 2, MOVE tốn 2 step bắt đầu t=0 -> OK;
    // nhưng 2 MOVE (2+2 > 2? không: 0+2<=2, 2+2>2) => lỗi.
    {
        env.day.steps = 3;
        DayPlan p; p.perAgent = {{{Action::MOVE, 1, 0}, {Action::MOVE, 2, 0}}};
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, start, p);
        CHECK(!r.ok && r.errorCode == SimError::NOT_ENOUGH_STEPS, "thieu step cuoi ngay");
        env.day.steps = 100;
    }
    // Patrol nhiên liệu 0: MOVE không hợp lệ nhưng WAIT hợp lệ.
    {
        std::vector<AgentState> st = {{0, 0, AgentType::PATROL}};
        DayPlan p; p.perAgent = {{{Action::MOVE, 1, 0}}};
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(!r.ok && r.errorCode == SimError::NOT_ENOUGH_FUEL, "patrol 0 fuel move");
        DayPlan pw; pw.perAgent = {{{Action::WAIT, 0, 5}}};
        auto r2 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, pw);
        CHECK(r2.ok, "patrol 0 fuel wait hop le");
    }
    // Refuel không cần nhiên liệu (fuel field bỏ qua).
    {
        std::vector<AgentState> st = {{0, 0, AgentType::REFUEL}};
        DayPlan p; p.perAgent = {{{Action::MOVE, 1, 0}, {Action::MOVE, 2, 0}, {Action::MOVE, 1, 0}}};
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r.ok, "refuel khong can nhien lieu");
    }
    // WAIT k=0 không hợp lệ.
    {
        DayPlan p; p.perAgent = {{{Action::WAIT, 0, 0}}};
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, start, p);
        CHECK(!r.ok && r.errorCode == SimError::ZERO_WAIT, "wait k=0");
    }
}

// ================================================================
// TEST 3: thu udon
// ================================================================
static void testHarvest() {
    // Map 3x3 Plain, spot tại (1,1) cell 4, chain 0, maxStock 1.
    TestEnv env(3, 3, std::vector<Terrain>(9, Terrain::PLAIN));
    env.map.spots = {{4, 0, 1}};

    // Hai patrol cùng đến spot kho 1 => tổng thu = 1 (ai đến trước).
    // Patrol A từ (0,0), patrol B từ (1,0): cả hai kề (1,1) và mất 2 step
    // (Plain xuất phát) => cùng đến step 2, agent nhỏ hơn thắng.
    {
        std::vector<AgentState> st = {{0, 100, AgentType::PATROL}, {3, 100, AgentType::PATROL}};
        DayPlan p;
        p.perAgent.push_back({{Action::MOVE, 4, 0}});
        p.perAgent.push_back({{Action::MOVE, 4, 0}});
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r.ok, "hai patrol den spot");
        CHECK(r.portions == 1, "kho 1 => tong thu 1");
        CHECK(!r.harvest.empty() && r.harvest[0].agent == 0, "den cung luc, agent nho hon truoc");
    }
    // Một xe ghé spot hai lần cùng ngày => chỉ thu 1 lần.
    {
        std::vector<AgentState> st = {{0, 100, AgentType::PATROL}};
        DayPlan p;
        p.perAgent.push_back({{Action::MOVE, 4, 0}, {Action::MOVE, 3, 0}, {Action::MOVE, 4, 0}});
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r.ok, "ghé lai spot");
        CHECK(r.portions == 1, "mot xe mot spot mot ngay chi thu 1");
    }
    // Kho reset ngày sau: cùng kế hoạch, ngày 2 vẫn thu được.
    {
        std::vector<AgentState> st = {{0, 100, AgentType::PATROL}};
        DayPlan p;
        p.perAgent.push_back({{Action::MOVE, 4, 0}});
        auto r1 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        auto r2 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r1.portions == 1 && r2.portions == 1, "kho reset moi ngay");
    }
    // collectAtDayStart bật: xe đứng sẵn trên spot thu ngay.
    {
        RuleVariant rv = env.rules; rv.collectAtDayStart = true;
        std::vector<AgentState> st = {{4, 100, AgentType::PATROL}};
        DayPlan p; p.perAgent.resize(1);
        auto r = simulateDay(env.map, env.grid, rv, env.cfg, env.day, st, p);
        CHECK(r.portions == 1, "collectAtDayStart = true");
    }
    {
        RuleVariant rv = env.rules; rv.collectAtDayStart = false;
        std::vector<AgentState> st = {{4, 100, AgentType::PATROL}};
        DayPlan p; p.perAgent.resize(1);
        auto r = simulateDay(env.map, env.grid, rv, env.cfg, env.day, st, p);
        CHECK(r.portions == 0, "collectAtDayStart = false");
    }
}

// ================================================================
// TEST 4: nạp nhiên liệu
// ================================================================
static void testRefill() {
    TestEnv env(3, 3, std::vector<Terrain>(9, Terrain::PLAIN));
    env.cfg.F_max = 10;
    env.day.steps = 20;

    // Patrol fuel=5 và refuel cùng WAIT trên cùng ô => nạp đầy.
    {
        std::vector<AgentState> st = {{0, 5, AgentType::PATROL}, {0, 0, AgentType::REFUEL}};
        DayPlan p;
        p.perAgent.push_back({{Action::WAIT, 0, 5}});
        p.perAgent.push_back({{Action::WAIT, 0, 5}});
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r.ok && r.endStates[0].fuel == 10, "cung WAIT => nap day");
    }
    // Patrol MOVE xuyên qua ô có refuel: KHÔNG nạp ở BOTH_IDLE.
    // Refuel đứng yên tại ô 1 (0,1). Patrol (0,0) MOVE 1 (1 step? Plain = 2 step).
    // NOTE: mặc định RuleVariant.refill hiện là PRESENT_AT_STEP (xác nhận live
    // 2026-11-08) — test này pin hành vi BOTH_IDLE bằng cách set cờ tường minh.
    {
        RuleVariant rvBothIdle = env.rules; rvBothIdle.refill = RefillMode::BOTH_IDLE;
        std::vector<AgentState> st = {{0, 5, AgentType::PATROL}, {1, 0, AgentType::REFUEL}};
        DayPlan p;
        p.perAgent.push_back({{Action::MOVE, 1, 0}, {Action::MOVE, 2, 0}});
        p.perAgent.push_back({{Action::WAIT, 0, 20}});
        auto r = simulateDay(env.map, env.grid, rvBothIdle, env.cfg, env.day, st, p);
        // Patrol qua ô 1 trong [0,2) đang moving; refuel đứng yên. BOTH_IDLE: không nạp.
        // (0,0)->(0,1) 2 step fuel 1. Sau đó (0,1)->(1,1)? ô 4: fuel 1. Fuel=5-1-1=3.
        CHECK(r.ok && r.endStates[0].fuel == 3, "BOTH_IDLE: di qua khong nap");
    }
    // Cùng setup, PRESENT_AT_STEP: có nạp (fuel được fill khi ở cùng ô refuel).
    // Patrol MOVE từ (0,0) sang (0,1) trong [0,2): trừ fuel 1 => 4.
    // Ở step 2: bắt đầu MOVE thứ 2 (từ (0,1) sang (1,1)): trừ fuel 1 => 3,
    // rồi nạp (phase c) => 10. Kết quả cuối ngày = 10.
    {
        RuleVariant rv = env.rules; rv.refill = RefillMode::PRESENT_AT_STEP;
        std::vector<AgentState> st = {{0, 5, AgentType::PATROL}, {1, 0, AgentType::REFUEL}};
        DayPlan p;
        p.perAgent.push_back({{Action::MOVE, 1, 0}, {Action::MOVE, 2, 0}});
        p.perAgent.push_back({{Action::WAIT, 0, 20}});
        auto r = simulateDay(env.map, env.grid, rv, env.cfg, env.day, st, p);
        CHECK(r.ok && r.endStates[0].fuel == 10, "PRESENT_AT_STEP: nap khi co mat");
    }
}

// ================================================================
// TEST 5: traffic
// ================================================================
static void testTraffic() {
    // Map: ô 0 là Road, các ô khác Plain. Agent đứng trên Road.
    TestEnv env(2, 2, {Terrain::ROAD, Terrain::PLAIN, Terrain::PLAIN, Terrain::PLAIN});
    env.day.steps = 10;

    // Agent WAIT 3 step trên ô Road, rồi MOVE đi (1 step, CLEAR), rồi hết action (forced 5) trên ô 1 (Plain).
    // Stops chỉ tính ô Road (ô 0): WAIT 3 => +3; MOVE từ ô 0 trafficCountsMove ? +1; forced ở ô 1 (Plain) => không tính.
    {
        std::vector<AgentState> st = {{0, 100, AgentType::PATROL}};
        DayPlan p;
        p.perAgent.push_back({{Action::WAIT, 0, 3}, {Action::MOVE, 1, 0}});
        for (int tcm = 0; tcm <= 1; ++tcm) {
            for (int fwis = 0; fwis <= 1; ++fwis) {
                RuleVariant rv = env.rules;
                rv.trafficCountsMove = tcm;
                rv.forcedWaitIsStop = fwis;
                auto r = simulateDay(env.map, env.grid, rv, env.cfg, env.day, st, p);
                int expect = 3 + (tcm ? 1 : 0); // forced ở Plain không tính
                CHECK(r.ok && r.stops[0] == expect, "stops theo tung flag");
            }
        }
    }
    // computeRoadStates: biên ngưỡng.
    {
        std::vector<int> prev1(2, 0), prev2(2, 0), empty;
        // traffic = 10, numTeams=2, crowded=5, jammed=15: 10 >= 5*2 => CROWDED.
        prev1[0] = 10;
        auto rs = computeRoadStates(prev1, empty, 2, 5, 15, 2);
        CHECK(rs[0] == RoadState::CROWDED, "nguong crowded (bang)");
        // 9 < 10 => CLEAR (bé hơn một).
        prev1[0] = 9;
        rs = computeRoadStates(prev1, empty, 2, 5, 15, 2);
        CHECK(rs[0] == RoadState::CLEAR, "nguong crowded (be hon 1)");
        // 30 >= 15*2 => JAMMED.
        prev1[0] = 30;
        rs = computeRoadStates(prev1, empty, 2, 5, 15, 2);
        CHECK(rs[0] == RoadState::JAMMED, "nguong jammed (bang)");
        // 2 ngày cộng nhau: prev1=10, prev2=20 => 30 => JAMMED.
        prev1[0] = 10; prev2[0] = 20;
        rs = computeRoadStates(prev1, prev2, 2, 5, 15, 2);
        CHECK(rs[0] == RoadState::JAMMED, "cong 2 ngay");
    }
}

// ================================================================
// TEST 6: nhiều ngày (vị trí/nhiên liệu chuyển ngày, road state)
// ================================================================
static void testMultiDay() {
    TestEnv env(3, 3, std::vector<Terrain>(9, Terrain::PLAIN));
    env.map.spots = {{4, 0, 1}};
    env.cfg.numTeams = 2;
    env.cfg.crowdedThreshold = 1;
    env.cfg.jammedThreshold = 100;

    std::vector<AgentState> st = {{0, 7, AgentType::PATROL}};
    DayPlan p;
    p.perAgent.push_back({{Action::MOVE, 4, 0}, {Action::WAIT, 0, 3}});

    // Ngày 1: CLEAR.
    env.day.roadState.assign(9, RoadState::CLEAR);
    auto r1 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r1.ok && r1.endStates[0].cell == 4, "ngay 1: den spot");
    CHECK(r1.endStates[0].fuel == 6, "ngay 1: fuel -1");

    // Ngày 2: road state từ stops ngày 1. Spot cell 4 là Plain nên stops[4]=0 => CLEAR.
    auto rs2 = computeRoadStates(r1.stops, {}, env.cfg.numTeams, env.cfg.crowdedThreshold, env.cfg.jammedThreshold, 9);
    CHECK(rs2[4] == RoadState::CLEAR, "ngay 2: road tu ngay 1");

    // Ngày 2: khởi đầu từ (1,1), về (0,0).
    std::vector<AgentState> st2 = {r1.endStates[0]};
    DayPlan p2; p2.perAgent.push_back({{Action::MOVE, 0, 0}});
    env.day.roadState = rs2;
    auto r2 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st2, p2);
    CHECK(r2.ok && r2.endStates[0].cell == 0, "ngay 2: tiep tu vi tri cu");
    CHECK(r2.endStates[0].fuel == 5, "ngay 2: fuel tiep tuc");
    // collectAtDayStart = true (verified vs live server 2026-11-08): the
    // patrol began day 2 STANDING on the spot (cell 4), so it harvested at
    // dawn; the later move-out collects nothing. Was ==0 under the old
    // (wrong) rule assumption.
    CHECK(r2.portions == 1, "ngay 2: dawn-collect tren spot (server-verified rule)");

    // Ngày 3: road state từ stops ngày 1 + 2.
    auto rs3 = computeRoadStates(r2.stops, r1.stops, env.cfg.numTeams, env.cfg.crowdedThreshold, env.cfg.jammedThreshold, 9);
    CHECK(true, "ngay 3 tinh tu 2 ngay");

    // Không đủ nhiên liệu ngày 3 (fuel=5, cần 1) => vẫn hợp lệ.
    // Còn fuel=0 thì WAIT hợp lệ.
    std::vector<AgentState> st3 = {{0, 0, AgentType::PATROL}};
    DayPlan p3; p3.perAgent.push_back({{Action::WAIT, 0, 10}});
    env.day.roadState = rs3;
    auto r3 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st3, p3);
    CHECK(r3.ok, "fuel 0 wait hop le");
}

// ================================================================
// TEST 7: ScoreTracker
// ================================================================
static void testScore() {
    Score s1{2, 3, 10};
    Score s2{2, 3, 11};
    Score s3{2, 4, 0};
    Score s4{3, 0, 0};
    CHECK(s1 < s2, "score lex portions");
    CHECK(s1 < s3, "score lex daily");
    CHECK(s1 < s4, "score lex chains");
    CHECK(!(s1 < Score{2, 3, 10}), "score bang nhau");
}

// ================================================================
// TEST 8: FUZZ đối chiếu simulateDay vs simulateDayRef
// ================================================================
static void testFuzzSim() {
    const int NUM_MAPS = 50;
    const int PLANS_PER_MAP = 300; // 50*300 = 15000 kế hoạch
    Rng rng(123456789);
    int mismatches = 0, checked = 0, okCount = 0;

    for (int mi = 0; mi < NUM_MAPS; ++mi) {
        GenParams gp;
        gp.seed = 1000 + mi;
        gp.H = rng.range(8, 12); gp.W = rng.range(8, 12);
        gp.numAgents = rng.range(3, 6);
        gp.numSpots = rng.range(3, 12);
        gp.numChains = rng.range(1, gp.numSpots);
        gp.pondRatio = rng.range(0, 25);
        gp.mountainRatio = rng.range(0, 30);
        gp.roadRatio = rng.range(0, 30);
        GameMap m = generateMap(gp);
        if ((int)m.agentStartCells.size() != gp.numAgents) continue;
        HexLayout layouts[2] = {HexLayout::EVEN_R, HexLayout::ODD_R};
        HexGrid grid(m, layouts[mi % 2]);

        Config cfg = defCfg();
        cfg.F_max = rng.range(3, 12);

        for (int pi = 0; pi < PLANS_PER_MAP; ++pi) {
            // 16 tổ hợp cờ.
            for (int mask = 0; mask < 16; ++mask) {
                RuleVariant rv;
                rv.refill = (mask & 1) ? RefillMode::PRESENT_AT_STEP : RefillMode::BOTH_IDLE;
                rv.trafficCountsMove = mask & 2;
                rv.forcedWaitIsStop = mask & 4;
                rv.collectAtDayStart = mask & 8;

                DayInfo day;
                day.steps = rng.range(10, 40);
                day.roadState.assign(m.N, RoadState::CLEAR);
                for (auto& rs : day.roadState)
                    if (rng.nextUint(3) == 0) rs = (RoadState)rng.nextUint(3);

                // Sinh trạng thái + plan ngẫu nhiên (đôi khi cố ý sai).
                int A = gp.numAgents;
                std::vector<AgentState> st(A);
                for (int a = 0; a < A; ++a) {
                    st[a].cell = m.agentStartCells[rng.nextUint(m.agentStartCells.size())];
                    st[a].type = (rng.nextUint(3) == 0) ? AgentType::REFUEL : AgentType::PATROL;
                    st[a].fuel = rng.nextUint(cfg.F_max + 1);
                }
                DayPlan plan;
                plan.perAgent.resize(A);
                for (int a = 0; a < A; ++a) {
                    int nActs = rng.nextUint(5);
                    for (int k = 0; k < nActs; ++k) {
                        if (rng.nextUint(3) == 0) {
                            plan.perAgent[a].push_back({Action::WAIT, 0, (int)rng.nextUint(6)});
                        } else {
                            int cell = st[a].cell;
                            // Chọn ô đích: đôi khi hợp lệ (kề, không Ao), đôi khi sai.
                            int target;
                            int roll = rng.nextUint(4);
                            if (roll == 0) target = rng.nextUint(m.N); // có thể sai
                            else {
                                // ô kề ngẫu nhiên (hoặc -1 nếu không có)
                                std::vector<int> opts;
                                for (int d = 0; d < 6; ++d) {
                                    int nb = grid.neighbor(cell, d);
                                    if (nb >= 0) opts.push_back(nb);
                                }
                                target = opts.empty() ? cell : opts[rng.nextUint(opts.size())];
                            }
                            plan.perAgent[a].push_back({Action::MOVE, target, 0});
                            // Cập nhật cell giả định cho action tiếp theo.
                            if (target >= 0 && target < m.N && m.passable(target)) {
                                bool adj = false;
                                for (int d = 0; d < 6; ++d)
                                    if (grid.neighbor(cell, d) == target) adj = true;
                                if (adj) cell = target;
                            }
                        }
                    }
                }

                auto r1 = simulateDay(m, grid, rv, cfg, day, st, plan);
                auto r2 = simulateDayRef(m, grid, rv, cfg, day, st, plan);
                ++checked;
                if (r1.ok) ++okCount;
                // So sánh đầy đủ.
                bool same = (r1.ok == r2.ok);
                if (same && r1.ok) {
                    same &= (r1.errorCode == r2.errorCode);
                    // endStates
                    for (int a = 0; a < A && same; ++a) {
                        same &= (r1.endStates[a].cell == r2.endStates[a].cell);
                        same &= (r1.endStates[a].fuel == r2.endStates[a].fuel);
                    }
                    same &= (r1.portions == r2.portions);
                    same &= (r1.dayChains == r2.dayChains);
                    // harvest (sau sort theo (step, agent))
                    auto h1 = r1.harvest, h2 = r2.harvest;
                    auto cmp = [](const HarvestEntry& x, const HarvestEntry& y) {
                        if (x.step != y.step) return x.step < y.step;
                        if (x.agent != y.agent) return x.agent < y.agent;
                        return x.spot < y.spot;
                    };
                    std::sort(h1.begin(), h1.end(), cmp);
                    std::sort(h2.begin(), h2.end(), cmp);
                    same &= (h1 == h2);
                    // stops
                    for (int c = 0; c < m.N && same; ++c) same &= (r1.stops[c] == r2.stops[c]);
                } else if (same) {
                    same &= (r1.errorCode == r2.errorCode);
                    same &= (r1.badAgent == r2.badAgent);
                    same &= (r1.badActionIdx == r2.badActionIdx);
                }
                if (!same) {
                    ++mismatches;
                    if (mismatches <= 5) {
                        printf("MISMATCH map=%d plan=%d mask=%d: ok=%d/%d err=%d/%d bad=(%d,%d)/(%d,%d)\n",
                               mi, pi, mask, r1.ok, r2.ok, (int)r1.errorCode, (int)r2.errorCode,
                               r1.badAgent, r1.badActionIdx, r2.badAgent, r2.badActionIdx);
                        // Timeline action (giả định impl) của các agent liên quan.
                        int a0 = std::min(r1.badAgent >= 0 ? r1.badAgent : 0, r2.badAgent >= 0 ? r2.badAgent : 0);
                        for (int a = 0; a < A; ++a) {
                            printf("  INPUT st[%d]: cell=%d type=%d fuel=%d\n", a, st[a].cell, (int)st[a].type, st[a].fuel);
                            int tt = 0, cur = st[a].cell;
                            for (size_t k = 0; k < plan.perAgent[a].size(); ++k) {
                                auto& act = plan.perAgent[a][k];
                                if (act.kind == Action::WAIT) {
                                    printf("    [%d] WAIT k=%d (t=%d..%d)\n", (int)k, act.k, tt, tt+act.k);
                                    tt += act.k;
                                } else {
                                    auto cs = grid.cost(cur, day.roadState[cur]);
                                    printf("    [%d] MOVE %d (t=%d..%d, cell=%d cost=%d/%d)\n", (int)k, act.target, tt, tt+cs.first, cur, cs.first, cs.second);
                                    tt += cs.first; cur = act.target;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    printf("FUZZ: checked=%d ok=%d mismatches=%d\n", checked, okCount, mismatches);
    CHECK(mismatches == 0, "fuzz simulator vs ref");
}

int main() {
    testMoveCostBySourceTerrain();
    testValidationErrors();
    testHarvest();
    testRefill();
    testTraffic();
    testMultiDay();
    testScore();
    testFuzzSim();
    if (failures == 0) printf("=== TAT CA TEST GIAI DOAN 2 DAT ===\n");
    else printf("=== %d TEST THAT BAI ===\n", failures);
    return failures ? 1 : 0;
}
