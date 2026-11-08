// Test bổ sung simulation (nhóm A-G): biên, topology, nhiên liệu, thu hoạch,
// traffic, fuzz nâng cao, determinism, benchmark.
// Mỗi test có comment cách tính tay khi cần.
#include "../core/simulator.hpp"
#include "../core/simulator_ref.hpp"
#include "../core/planbuilder.hpp"
#include "../tools/mapgen.hpp"
#include <cstdio>
#include <cstring>
#include <chrono>
#include <algorithm>

using namespace hexudon;

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); ++failures; } \
} while (0)

static RuleVariant defRules() { return RuleVariant{}; }
static Config defCfg() { return Config{}; }

struct TestEnv {
    GameMap map;
    HexGrid grid;
    Config cfg;
    RuleVariant rules;
    DayInfo day;
    TestEnv(int H, int W, const std::vector<Terrain>& terr)
        : map(makeMap(H, W, terr)), grid(map, HexLayout::EVEN_R) {
        cfg = defCfg(); rules = defRules();
        day.steps = 100;
        day.roadState.assign(map.N, RoadState::CLEAR);
    }
    TestEnv& withLayout(HexLayout ly) { grid = HexGrid(map, ly); return *this; }
    static GameMap makeMap(int H, int W, std::vector<Terrain> terr) {
        GameMap m; m.H = H; m.W = W; m.N = H * W; m.terrain = terr; return m;
    }
};

// ================================================================
// NHÓM A — Biên & degenerate
// ================================================================

// A1+A2: map 1x1 và 1x2.
static void testTinyMaps() {
    // 1x1: không thể MOVE (không có ô kề), WAIT hợp lệ, forced wait cả ngày.
    {
        TestEnv env(1, 1, {Terrain::PLAIN});
        std::vector<AgentState> st = {{0, 10, AgentType::PATROL}};
        DayPlan p; p.perAgent.resize(1); // không action gì
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r.ok, "1x1: plan trong hop le");
        CHECK(r.endStates[0].cell == 0, "1x1: dung yen");
        CHECK(r.timelines[0].size() == 1 && r.timelines[0][0].forced, "1x1: forced wait");
        CHECK(r.timelines[0][0].t1 == 100, "1x1: forced het ngay");
        DayPlan pm; pm.perAgent.push_back({{Action::MOVE, 0, 0}}); // MOVE vào chính mình
        auto rm = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, pm);
        CHECK(!rm.ok && rm.errorCode == SimError::BAD_TARGET_ADJ, "1x1: move tu than khong ke");
    }
    // 1x2: (0,0)-(0,1) kề nhau theo E/W.
    {
        TestEnv env(1, 2, {Terrain::PLAIN, Terrain::PLAIN});
        std::vector<AgentState> st = {{0, 10, AgentType::PATROL}};
        DayPlan p; p.perAgent.push_back({{Action::MOVE, 1, 0}, {Action::MOVE, 0, 0},
                                         {Action::MOVE, 1, 0}, {Action::MOVE, 0, 0}});
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r.ok, "1x2: qua lai 4 lan");
        CHECK(r.endStates[0].cell == 0, "1x2: ve o xuat phat");
        CHECK(r.endStates[0].fuel == 6, "1x2: fuel 10-4"); // 4 MOVE Plain moi lan -1
        // WAIT 100 step (cả ngày) rồi MOVE: action nằm sau khi ngày đã hết => bị
        // BỎ QUA (không validate) theo semantics đã chốt, không báo lỗi.
        DayPlan p2; p2.perAgent.push_back({{Action::WAIT, 0, 100}, {Action::MOVE, 1, 0}});
        auto r2 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p2);
        CHECK(r2.ok, "1x2: wait het ngay roi move => move bi bo qua");
        // Còn WAIT 99 rồi MOVE cần 2 step (101 > 100) => NOT_ENOUGH_STEPS thật.
        DayPlan p3; p3.perAgent.push_back({{Action::WAIT, 0, 99}, {Action::MOVE, 1, 0}});
        auto r3 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p3);
        CHECK(!r3.ok && r3.errorCode == SimError::NOT_ENOUGH_STEPS, "1x2: wait 99 + move vuot");
    }
}

// A3: map sàn Ao trừ ô xuất phát: mọi MOVE fail, chỉ WAIT hợp lệ.
static void testAllPondExceptStart() {
    std::vector<Terrain> terr(9, Terrain::POND);
    terr[0] = Terrain::PLAIN;
    TestEnv env(3, 3, terr);
    std::vector<AgentState> st = {{0, 10, AgentType::PATROL}};
    DayPlan p; p.perAgent.push_back({{Action::MOVE, 1, 0}});
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(!r.ok && r.errorCode == SimError::BAD_TARGET_POND, "sàn Ao: move vao Ao");
    // neighbor của ô 0 toàn -1 (các ô kề đều Ao).
    int cntValid = 0;
    for (int d = 0; d < 6; ++d) if (env.grid.neighbor(0, d) >= 0) ++cntValid;
    CHECK(cntValid == 0, "sàn Ao: khong co neighbor");
    DayPlan pw; pw.perAgent.push_back({{Action::WAIT, 0, 100}});
    auto rw = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, pw);
    CHECK(rw.ok, "sàn Ao: wait van hop le");
}

// A4: day.steps = 1 — ngày ngắn nhất.
static void testSingleStepDay() {
    TestEnv env(2, 2, {Terrain::ROAD, Terrain::PLAIN, Terrain::PLAIN, Terrain::PLAIN});
    env.day.steps = 1;
    // MOVE từ Road CLEAR đúng 1 step => vừa khít.
    {
        std::vector<AgentState> st = {{0, 10, AgentType::PATROL}};
        DayPlan p; p.perAgent.push_back({{Action::MOVE, 1, 0}});
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r.ok, "steps=1: move Road CLEAR vua khit");
        CHECK(r.timelines[0].size() == 1, "steps=1: 1 segment");
    }
    // MOVE từ Plain cần 2 step > 1 => fail.
    {
        std::vector<AgentState> st = {{1, 10, AgentType::PATROL}};
        DayPlan p; p.perAgent.push_back({{Action::MOVE, 0, 0}});
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(!r.ok && r.errorCode == SimError::NOT_ENOUGH_STEPS, "steps=1: move Plain vuot ngay");
    }
    // WAIT k=1 hợp lệ, k=2 fail.
    {
        std::vector<AgentState> st = {{0, 10, AgentType::PATROL}};
        DayPlan p1; p1.perAgent.push_back({{Action::WAIT, 0, 1}});
        auto r1 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p1);
        CHECK(r1.ok && r1.timelines[0][0].t1 == 1, "steps=1: wait 1 ok");
        DayPlan p2; p2.perAgent.push_back({{Action::WAIT, 0, 2}});
        auto r2 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p2);
        CHECK(!r2.ok, "steps=1: wait 2 fail");
    }
}

// A5: ngày cực dài — không tràn số, timeline đúng độ dài.
static void testVeryLongDay() {
    TestEnv env(1, 2, {Terrain::PLAIN, Terrain::PLAIN});
    env.day.steps = 10000;
    std::vector<AgentState> st = {{0, 100000, AgentType::PATROL}};
    DayPlan p; p.perAgent.push_back({{Action::WAIT, 0, 10000}});
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r.ok && r.timelines[0][0].t1 == 10000, "ngay 10000 step: timeline dung");
    // Qua lai 5000 lan (moi lan 2 step): 10000 step, 5000 MOVE, fuel can 5000.
    // MOVE i (0-based): i chan -> target 1, i le -> target 0. 5000 MOVE =>
    // MOVE cuoi i=4999 (le) => ket thuc o o 0.
    DayPlan p2; p2.perAgent.push_back({});
    for (int i = 0; i < 5000; ++i)
        p2.perAgent[0].push_back({Action::MOVE, (i % 2) ? 0 : 1, 0});
    auto r2 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p2);
    CHECK(r2.ok && r2.endStates[0].cell == 0, "ngay 10000: 5000 move");
    CHECK(r2.endStates[0].fuel == 100000 - 5000, "ngay 10000: fuel -5000");
    // So tham chieu.
    auto rr = simulateDayRef(env.map, env.grid, env.rules, env.cfg, env.day, st, p2);
    CHECK(rr.ok && rr.endStates[0].fuel == r2.endStates[0].fuel, "ngay 10000: khop ref");
}

// ================================================================
// NHÓM B — Grid topology (hai layout)
// ================================================================

// B6: tính đối xứng kề: A kề B <=> B kề A, trên map không Ao, cả 2 layout.
static void testAdjacencySymmetry() {
    for (int li = 0; li < 2; ++li) {
        HexLayout ly = (HexLayout)li;
        GameMap m; m.H = 7; m.W = 5; m.N = 35;
        m.terrain.assign(35, Terrain::PLAIN);
        HexGrid g(m, ly);
        for (int c = 0; c < 35; ++c)
            for (int d = 0; d < 6; ++d) {
                int nb = g.neighbor(c, d);
                if (nb < 0) continue;
                bool back = false;
                for (int d2 = 0; d2 < 6; ++d2)
                    if (g.neighbor(nb, d2) == c) back = true;
                CHECK(back, "doi xung ke (keo trai layout nao cung phai)");
            }
    }
}

// B7: hàng lệch phải có ô kề chéo ở cột c và c+1; hàng không lệch: c-1 và c.
// E/W luôn cùng hàng.
static void testDiagonalColumns() {
    for (int li = 0; li < 2; ++li) {
        HexLayout ly = (HexLayout)li;
        GameMap m; m.H = 8; m.W = 8; m.N = 64;
        m.terrain.assign(64, Terrain::PLAIN);
        HexGrid g(m, ly);
        for (int r = 0; r < 8; ++r) {
            bool shiftedRight = (ly == HexLayout::ODD_R) ? (r & 1) : !(r & 1);
            for (int c = 0; c < 8; ++c) {
                int cell = r * 8 + c;
                // E (d=1) và W (d=4): cùng hàng, c+1 / c-1.
                if (c + 1 < 8) CHECK(g.neighbor(cell, 1) == cell + 1, "E = cung hang +1 cot");
                if (c - 1 >= 0) CHECK(g.neighbor(cell, 4) == cell - 1, "W = cung hang -1 cot");
                // Cặp chéo lên: NE (d=0), NW (d=5) — hàng r-1.
                if (r - 1 >= 0) {
                    // Tập cột chéo trên hàng r-1.
                    int lo = shiftedRight ? c : c - 1;
                    int hi = lo + 1;
                    bool neOk = (g.neighbor(cell, 0) == (r-1)*8 + std::clamp(hi,0,7)) ||
                                (g.neighbor(cell, 0) == (r-1)*8 + std::clamp(lo,0,7));
                    bool nwOk = (g.neighbor(cell, 5) == (r-1)*8 + std::clamp(lo,0,7)) ||
                                (g.neighbor(cell, 5) == (r-1)*8 + std::clamp(hi,0,7));
                    if (lo >= 0 && hi < 8) {
                        CHECK(neOk && nwOk, "cheo tren: cot trong {lo,hi}");
                        CHECK(std::abs(g.neighbor(cell, 0) % 8 - g.neighbor(cell, 5) % 8) <= 1,
                              "NE/NW khac nhau toi da 1 cot");
                    }
                }
                // Cặp chéo xuống: SE (d=2), SW (d=3) — hàng r+1, tương tự.
                if (r + 1 < 8) {
                    int lo = shiftedRight ? c : c - 1;
                    int hi = lo + 1;
                    if (lo >= 0 && hi < 8) {
                        int se = g.neighbor(cell, 2), sw = g.neighbor(cell, 3);
                        CHECK(se >= 0 && sw >= 0, "cheo xuon ton tai trong");
                        CHECK(std::abs(se - sw) <= 1, "SE/SW ke nhau");
                    }
                }
            }
        }
    }
}

// B8: bảng chi phí đầy đủ (terrain × roadState) theo ô xuất phát.
static void testCostTable() {
    // 4 ô: Plain, Mountain, Road, Pond(không đi được, cost không gọi).
    GameMap m; m.H = 2; m.W = 2; m.N = 4;
    m.terrain = {Terrain::PLAIN, Terrain::MOUNTAIN, Terrain::ROAD, Terrain::POND};
    HexGrid g(m, HexLayout::EVEN_R);
    // Plain: (2,1) mọi roadState.
    for (int rs = 0; rs < 3; ++rs) {
        auto c = g.cost(0, (RoadState)rs);
        CHECK(c.first == 2 && c.second == 1, "Plain cost (2,1)");
    }
    // Mountain: (3,2).
    for (int rs = 0; rs < 3; ++rs) {
        auto c = g.cost(1, (RoadState)rs);
        CHECK(c.first == 3 && c.second == 2, "Mountain cost (3,2)");
    }
    // Road: steps (1,2,4), fuel 2.
    int expSteps[3] = {1, 2, 4};
    for (int rs = 0; rs < 3; ++rs) {
        auto c = g.cost(2, (RoadState)rs);
        CHECK(c.first == expSteps[rs] && c.second == 2, "Road cost theo state");
    }
}

// ================================================================
// NHÓM C — Nhiên liệu
// ================================================================

// C9: nạp ở step 0 KHÔNG dùng được cho MOVE bắt đầu ở step 0 (trừ trước, nạp sau).
static void testRefillAtStepZero() {
    TestEnv env(1, 4, std::vector<Terrain>(4, Terrain::PLAIN));
    env.cfg.F_max = 10;
    env.day.steps = 20;
    // Patrol fuel 0, refuel cùng ô. MOVE đầu (t=0) KHÔNG được nạp trước đó.
    {
        std::vector<AgentState> st = {{0, 0, AgentType::PATROL}, {0, 0, AgentType::REFUEL}};
        DayPlan p;
        p.perAgent.push_back({{Action::MOVE, 1, 0}});
        p.perAgent.push_back({});
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(!r.ok && r.errorCode == SimError::NOT_ENOUGH_FUEL, "nap step 0: move dau tien van thieu fuel");
    }
    // Nhưng MOVE thứ hai (bắt đầu t=2, sau khi nạp t=0) thì được.
    {
        std::vector<AgentState> st = {{0, 0, AgentType::PATROL}, {0, 0, AgentType::REFUEL}};
        DayPlan p;
        p.perAgent.push_back({{Action::MOVE, 1, 0}}); // se fail fuel
        p.perAgent.push_back({});
        // Cach khac: WAIT 2 truoc roi MOVE — khong can, tai fail.
        // Su dung: patrol fuel 0, WAIT 2 step cung o voi refuel => nap o t=0,
        // roi MOVE o t=2 duoc fuel day.
        DayPlan p2;
        p2.perAgent.push_back({{Action::WAIT, 0, 2}, {Action::MOVE, 1, 0}});
        p2.perAgent.push_back({{Action::WAIT, 0, 20}});
        auto r2 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p2);
        CHECK(r2.ok, "wait 2 cung refuel roi move: nap thanh cong");
        CHECK(r2.endStates[0].fuel == 9, "fuel sau nap va tru 1 = 9");
    }
}

// C10: ranh giới nạp — refuel rời ô đúng lúc patrol bắt đầu MOVE.
static void testRefillBoundary() {
    TestEnv env(1, 4, std::vector<Terrain>(4, Terrain::PLAIN));
    env.cfg.F_max = 10;
    env.day.steps = 20;
    // Patrol tại ô 0, fuel 5. Refuel ở ô 0 WAIT 2 rồi MOVE sang ô 1.
    // Patrol WAIT 4 (đoạn giao [0,2) => nạp t=0) rồi MOVE (bắt đầu t=4):
    // nạp đã xảy ra trước (0 < 4) => fuel đầy trước khi trừ 1 => 9.
    // NHƯNG patrol đến ô 1 ở t=6 rồi forced-wait [6,20) CÙNG ô refuel
    // (refuel hết action ở ô 1) => nạp lần nữa => fuel cuối = F_max = 10.
    {
        std::vector<AgentState> st = {{0, 5, AgentType::PATROL}, {0, 0, AgentType::REFUEL}};
        DayPlan p;
        p.perAgent.push_back({{Action::WAIT, 0, 4}, {Action::MOVE, 1, 0}});
        p.perAgent.push_back({{Action::WAIT, 0, 2}, {Action::MOVE, 1, 0}});
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        CHECK(r.ok, "ranh gioi nap: plan hop le");
        CHECK(r.ok && r.endStates[0].fuel == 10, "nap t=0 va nap lai cuoi ngay => 10");
    }
    // Ngược lại: refuel CHỈ đến ô patrol sau khi patrol đã rời đi => không nạp.
    // Patrol ô 0 MOVE sang ô 1 (t=0..2, rời ô 0). Refuel ô 1 (đứng sẵn) — patrol
    // đến ô 1 ở t=2 và CÙNG MOVE tiếp ở t=2 => BOTH_IDLE không nạp (patrol moving).
    {
        std::vector<AgentState> st = {{0, 5, AgentType::PATROL}, {1, 0, AgentType::REFUEL}};
        DayPlan p;
        p.perAgent.push_back({{Action::MOVE, 1, 0}, {Action::MOVE, 2, 0}}); // 0→1→2
        p.perAgent.push_back({{Action::WAIT, 0, 20}});                      // refuel ở ô 1
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        // Patrol ở ô 1: [2,4) đang MOVE sang 2 => không nạp. Fuel 5-1-1=3.
        CHECK(r.ok && r.endStates[0].fuel == 3, "di ngang refuel (BOTH_IDLE): khong nap");
    }
}

// C11: chuỗi nạp — patrol fuel 1 (F_max 3): MOVE, WAIT cạnh refuel để nạp, MOVE tiếp.
static void testRefillChain() {
    TestEnv env(1, 8, std::vector<Terrain>(8, Terrain::PLAIN));
    env.cfg.F_max = 3;
    env.day.steps = 100;
    // Patrol ô 0 fuel 1; refuel đứng yên ở ô 1.
    // Plan patrol: MOVE 1 (t=0..2, fuel 0), WAIT 2 tại ô 1 (t=2..4) => nạp t=2 (fuel 3),
    // rồi MOVE 2,3,4,5 (mỗi MOVE 2 step, t=4,6,8,10; mỗi MOVE -1 fuel => sau 3 MOVE fuel 0,
    // MOVE thứ 4 (action idx 5) KHÔNG đủ => NOT_ENOUGH_FUEL.
    std::vector<AgentState> st = {{0, 1, AgentType::PATROL}, {1, 0, AgentType::REFUEL}};
    DayPlan p;
    p.perAgent.push_back({{Action::MOVE, 1, 0}, {Action::WAIT, 0, 2},
                          {Action::MOVE, 2, 0}, {Action::MOVE, 3, 0},
                          {Action::MOVE, 4, 0}, {Action::MOVE, 5, 0}});
    p.perAgent.push_back({{Action::WAIT, 0, 100}});
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(!r.ok && r.errorCode == SimError::NOT_ENOUGH_FUEL, "chuoi nap: move cuoi thieu fuel");
    CHECK(r.badActionIdx == 5, "chuoi nap: loi tai action index 5");
    CHECK(r.badAgent == 0, "chuoi nap: loi thuoc patrol");
}

// C12: refuel MOVE ngang qua patrol đứng yên.
static void testMovingRefuelNoRefill() {
    TestEnv env(1, 6, std::vector<Terrain>(6, Terrain::PLAIN));
    env.cfg.F_max = 10;
    env.day.steps = 30;
    // Patrol đứng yên ô 2. Refuel MOVE 0→1→2→3: đi NGANG QUA (có mặt ở ô 2
    // trong khoảng nào đó) — cả 2 refill mode: PRESENT_AT_STEP nạp được
    // (refuel ở ô 2 ít nhất 1 step), BOTH_IDLE không (refuel đang move).
    // Refuel 1→2: 2 step, refuel "ở" ô 1 trong [t, t+2), đến ô 2 ở t+2,
    // bắt đầu MOVE 2→3 NGAY t+2 (nếu liền kế) => không bao giờ đứng ở ô 2.
    // => Muốn có présence ở ô 2, refuel phải WAIT ở đó.
    {
        std::vector<AgentState> st = {{2, 5, AgentType::PATROL}, {0, 0, AgentType::REFUEL}};
        DayPlan p;
        p.perAgent.push_back({{Action::WAIT, 0, 30}});
        p.perAgent.push_back({{Action::MOVE, 1, 0}, {Action::MOVE, 2, 0}, {Action::MOVE, 3, 0}});
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        // Refuel KHÔNG bao giờ đứng yên ở ô 2 (MOVE liên tục) => cả 2 mode không nạp.
        CHECK(r.ok && r.endStates[0].fuel == 5, "refuel di ngang: patrol khong duoc nap");
    }
    // Refuel WAIT 1 step ở ô 2 rồi đi tiếp: PRESENT_AT_STEP nạp (1 đủ),
    // BOTH_IDLE cũng nạp (cả hai không move trong step đó).
    {
        RuleVariant rv = env.rules; rv.refill = RefillMode::PRESENT_AT_STEP;
        std::vector<AgentState> st = {{2, 5, AgentType::PATROL}, {0, 0, AgentType::REFUEL}};
        DayPlan p;
        p.perAgent.push_back({{Action::WAIT, 0, 30}});
        p.perAgent.push_back({{Action::MOVE, 1, 0}, {Action::MOVE, 2, 0},
                               {Action::WAIT, 0, 1}, {Action::MOVE, 3, 0}});
        auto r = simulateDay(env.map, env.grid, rv, env.cfg, env.day, st, p);
        CHECK(r.ok && r.endStates[0].fuel == 10, "PRESENT: refuel dung 1 step o patrol => nap");
    }
}

// C13: F_max = 0 — patrol không bao giờ MOVE được (cost fuel >= 1), refuel tự do.
static void testZeroMaxFuel() {
    TestEnv env(1, 4, std::vector<Terrain>(4, Terrain::PLAIN));
    env.cfg.F_max = 0;
    std::vector<AgentState> st = {{0, 0, AgentType::PATROL}, {0, 0, AgentType::REFUEL}};
    DayPlan p;
    p.perAgent.push_back({{Action::MOVE, 1, 0}});
    p.perAgent.push_back({{Action::MOVE, 1, 0}});
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(!r.ok && r.errorCode == SimError::NOT_ENOUGH_FUEL, "F_max=0: patrol move fail");
    CHECK(r.badAgent == 0, "F_max=0: loi thuoc patrol");
    DayPlan pw;
    pw.perAgent.push_back({});
    pw.perAgent.push_back({{Action::MOVE, 1, 0}});
    auto rw = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, pw);
    CHECK(rw.ok && rw.endStates[1].cell == 1, "F_max=0: refuel van di duoc");
}

// C15: hai refuel cùng ô patrol — nạp idempotent (không cộng dồn vượt F_max).
static void testTwoRefuelsIdempotent() {
    TestEnv env(1, 4, std::vector<Terrain>(4, Terrain::PLAIN));
    env.cfg.F_max = 10;
    std::vector<AgentState> st = {{0, 5, AgentType::PATROL},
                                   {0, 0, AgentType::REFUEL},
                                   {0, 0, AgentType::REFUEL}};
    DayPlan p;
    p.perAgent.push_back({{Action::WAIT, 0, 10}});
    p.perAgent.push_back({{Action::WAIT, 0, 10}});
    p.perAgent.push_back({{Action::WAIT, 0, 10}});
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r.ok && r.endStates[0].fuel == 10, "hai refuel: van chi = F_max");
}

// C16: refuel làm nhiệm vụ patrol (đến spot) — KHÔNG thu được udon.
static void testRefuelCannotHarvest() {
    TestEnv env(3, 3, std::vector<Terrain>(9, Terrain::PLAIN));
    env.map.spots = {{4, 0, 1}};
    std::vector<AgentState> st = {{0, 100, AgentType::REFUEL}};
    DayPlan p; p.perAgent.push_back({{Action::MOVE, 4, 0}});
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r.ok && r.portions == 0, "refuel den spot: khong thu");
}

// ================================================================
// NHÓM D — Thu udon / kho
// ================================================================

// D17: kho maxStock > 1 — nhiều xe đến tuần tự lấy hết dần.
static void testMultiStock() {
    TestEnv env(3, 3, std::vector<Terrain>(9, Terrain::PLAIN));
    env.map.spots = {{4, 0, 2}}; // kho 2
    // 3 patrol đến lần lượt t=2, t=4, t=6: hai người đầu thu, người thứ ba không.
    std::vector<AgentState> st = {{0, 100, AgentType::PATROL},
                                   {3, 100, AgentType::PATROL},
                                   {1, 100, AgentType::PATROL}};
    // A: 0→4 mất 2 step (t=2). B: 3→? 3=(1,0), kề 4? even-r (1,0) kề (0,0),(0,1),(1,1)=4?
    // (1,0) lệch trái: kề (2,0),(2,1),(1,1),(0,0). Vậy 3→4 kề: MOVE 2 step => t=2.
    // Muốn tuần tự: B WAIT 2 trước.
    DayPlan p;
    p.perAgent.push_back({{Action::MOVE, 4, 0}});                      // t=2
    p.perAgent.push_back({{Action::WAIT, 0, 2}, {Action::MOVE, 4, 0}});// t=4
    p.perAgent.push_back({{Action::WAIT, 0, 4}, {Action::MOVE, 4, 0}});// t=6
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r.ok && r.portions == 2, "kho 2: dung 2 phan");
    CHECK(r.harvest.size() == 2, "kho 2: 2 harvest entry");
    int totalSteps = 0;
    for (auto& h : r.harvest) totalSteps += h.step;
    CHECK(totalSteps == 2 + 4, "kho 2: steps = 2 + 4");
}

// D18: arrival đúng step cuối ngày — vẫn thu.
static void testArrivalAtLastStep() {
    TestEnv env(1, 2, std::vector<Terrain>(2, Terrain::ROAD)); // Road CLEAR: 1 step
    env.map.spots = {{1, 0, 1}};
    env.day.steps = 1;
    std::vector<AgentState> st = {{0, 100, AgentType::PATROL}};
    DayPlan p; p.perAgent.push_back({{Action::MOVE, 1, 0}}); // kết thúc đúng t=1
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r.ok, "arrival cuoi ngay: move hop le");
    CHECK(r.portions == 1, "arrival cuoi ngay: van thu");
    CHECK(!r.harvest.empty() && r.harvest[0].step == 1, "arrival step = day.steps");
}

// D19: MOVE về lại spot cũ trong ngày — visited chặn dù kho còn.
static void testRevisitSameSpotBlocked() {
    TestEnv env(3, 3, std::vector<Terrain>(9, Terrain::PLAIN));
    env.map.spots = {{4, 0, 3}}; // kho còn nhiều
    std::vector<AgentState> st = {{0, 100, AgentType::PATROL}};
    DayPlan p;
    p.perAgent.push_back({{Action::MOVE, 4, 0}, {Action::MOVE, 3, 0}, {Action::MOVE, 4, 0}});
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r.ok && r.portions == 1, "quay lai spot: chi thu 1 lan trong ngay");
}

// D20: tranh chấp — kho 1: agent nhỏ thắng; kho 2: cả hai thu.
static void testContestedArrivals() {
    TestEnv env(3, 3, std::vector<Terrain>(9, Terrain::PLAIN));
    env.map.spots = {{4, 0, 1}};
    std::vector<AgentState> st = {{0, 100, AgentType::PATROL},
                                  {3, 100, AgentType::PATROL}};
    DayPlan p;
    p.perAgent.push_back({{Action::MOVE, 4, 0}});
    p.perAgent.push_back({{Action::MOVE, 4, 0}});
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r.ok && r.portions == 1, "kho 1: chi 1 phan");
    CHECK(!r.harvest.empty() && r.harvest[0].agent == 0, "kho 1: agent nho thang");

    env.map.spots = {{4, 0, 2}};
    auto r2 = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r2.ok && r2.portions == 2, "kho 2: ca hai thu");
}

// D21: spot trên ô Road / Mountain — thu bình thường.
static void testSpotOnRoadMountain() {
    // Spot trên Road (1,1)=4. Patrol từ (0,0) đến: MOVE 2 step từ Plain,
    // MOVE cuối từ Road... đơn giản: patrol trên Road kề spot Road.
    TestEnv env(2, 2, {Terrain::ROAD, Terrain::ROAD, Terrain::PLAIN, Terrain::ROAD});
    env.map.spots = {{1, 0, 1}};
    env.day.steps = 10;
    std::vector<AgentState> st = {{0, 100, AgentType::PATROL}};
    DayPlan p; p.perAgent.push_back({{Action::MOVE, 1, 0}}); // Road CLEAR 1 step
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r.ok && r.portions == 1, "spot tren Road: van thu");
    // Spot trên Mountain.
    TestEnv env2(2, 2, {Terrain::PLAIN, Terrain::MOUNTAIN, Terrain::PLAIN, Terrain::POND});
    env2.map.spots = {{1, 0, 1}};
    std::vector<AgentState> st2 = {{0, 100, AgentType::PATROL}};
    DayPlan p2; p2.perAgent.push_back({{Action::MOVE, 1, 0}}); // Plain→Mtn kề
    auto r2 = simulateDay(env2.map, env2.grid, env2.rules, env2.cfg, env2.day, st2, p2);
    CHECK(r2.ok && r2.portions == 1, "spot tren Mountain: van thu");
}

// D22: chain trùng — portions tính từng suất, dayChains tính bit.
static void testChainDedup() {
    TestEnv env(1, 10, std::vector<Terrain>(10, Terrain::PLAIN));
    env.map.spots = {{2, 0, 1}, {5, 0, 1}}; // cùng chain 0
    env.day.steps = 100;
    std::vector<AgentState> st = {{0, 100, AgentType::PATROL}};
    DayPlan p;
    p.perAgent.push_back({{Action::MOVE, 1, 0}, {Action::MOVE, 2, 0},
                          {Action::MOVE, 3, 0}, {Action::MOVE, 4, 0},
                          {Action::MOVE, 5, 0}});
    auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(r.ok && r.portions == 2, "chain trung: portions = 2");
    CHECK(r.dayChains.count() == 1, "chain trung: dayChains = 1 bit");
    ScoreTracker tr;
    tr.addDay(r, 1);
    CHECK(tr.score().distinctChainsTotal == 1, "chain trung: distinct = 1");
    CHECK(tr.score().sumDailyDistinct == 1, "chain trung: daily = 1");
    CHECK(tr.score().totalPortions == 2, "chain trung: total portions = 2");
}

// D23: collectAtDayStart + 2 patrol cùng đứng trên spot.
static void testCollectAtStartTwoPatrols() {
    TestEnv env(3, 3, std::vector<Terrain>(9, Terrain::PLAIN));
    env.map.spots = {{4, 0, 1}};
    RuleVariant rv = env.rules; rv.collectAtDayStart = true;
    std::vector<AgentState> st = {{4, 100, AgentType::PATROL},
                                  {4, 100, AgentType::PATROL}};
    DayPlan p; p.perAgent.resize(2);
    auto r = simulateDay(env.map, env.grid, rv, env.cfg, env.day, st, p);
    CHECK(r.ok && r.portions == 1, "collectAtStart 2 patrol: kho 1 chi 1 phan");
    CHECK(!r.harvest.empty() && r.harvest[0].agent == 0, "collectAtStart: agent nho thang");
    env.map.spots = {{4, 0, 2}};
    auto r2 = simulateDay(env.map, env.grid, rv, env.cfg, env.day, st, p);
    CHECK(r2.ok && r2.portions == 2, "collectAtStart 2 patrol: kho 2 = 2 phan");
}

// ================================================================
// NHÓM E — Traffic / road state
// ================================================================

// E24: ranh giới ngưỡng — đúng bằng, ±1.
static void testThresholdBoundaries() {
    std::vector<int> empty;
    // numTeams=3, crowded=4 (=> 12), jammed=5 (=> 15).
    std::vector<int> prev(1);
    prev[0] = 11;
    CHECK(computeRoadStates(prev, empty, 3, 4, 5, 1)[0] == RoadState::CLEAR, "nguong: 11 < 12");
    prev[0] = 12;
    CHECK(computeRoadStates(prev, empty, 3, 4, 5, 1)[0] == RoadState::CROWDED, "nguong: 12 = 12");
    prev[0] = 14;
    CHECK(computeRoadStates(prev, empty, 3, 4, 5, 1)[0] == RoadState::CROWDED, "nguong: 14 < 15");
    prev[0] = 15;
    CHECK(computeRoadStates(prev, empty, 3, 4, 5, 1)[0] == RoadState::JAMMED, "nguong: 15 = 15");
}

// E25+E26: roadState ảnh hưởng cost NGAY trong ngày.
static void testRoadStateSameDay() {
    TestEnv env(2, 2, {Terrain::ROAD, Terrain::PLAIN, Terrain::PLAIN, Terrain::PLAIN});
    env.day.steps = 5;
    std::vector<AgentState> st = {{0, 100, AgentType::PATROL}};
    DayPlan p; p.perAgent.push_back({{Action::MOVE, 1, 0}});
    // CLEAR: 1 step. CROWDED: 2. JAMMED: 4.
    for (int s = 0; s < 3; ++s) {
        env.day.roadState.assign(4, (RoadState)s);
        auto r = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
        int expT1[] = {1, 2, 4};
        CHECK(r.ok && r.timelines[0][0].t1 == expT1[s], "road state anh huong ngay trong ngay");
    }
    // JAMMED + steps=3: MOVE cần 4 > 3 => fail.
    env.day.steps = 3;
    env.day.roadState.assign(4, RoadState::JAMMED);
    auto rf = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(!rf.ok && rf.errorCode == SimError::NOT_ENOUGH_STEPS, "JAMMED vuot ngay: fail");
    // steps=4: vừa khít.
    env.day.steps = 4;
    auto rok = simulateDay(env.map, env.grid, env.rules, env.cfg, env.day, st, p);
    CHECK(rok.ok, "JAMMED vua khit: ok");
}

// E27: biên numTeams=0 và vector prev sai kích thước.
static void testRoadStateEdgeInputs() {
    std::vector<int> empty;
    // numTeams=0: bị clamp thành 1 trong roadStateFromTraffic => traffic 0
    // so với ngưỡng nhân 1: 0 < 4 => CLEAR.
    {
        std::vector<int> prev(3, 0);
        auto rs = computeRoadStates(prev, empty, 0, 4, 5, 3);
        CHECK(rs[0] == RoadState::CLEAR, "numTeams=0 clamp 1: traffic 0 => CLEAR");
        prev[0] = 7; // 7 >= 5*1 => JAMMED
        rs = computeRoadStates(prev, empty, 0, 4, 5, 3);
        CHECK(rs[0] == RoadState::JAMMED, "numTeams=0 clamp 1: traffic lon => JAMMED");
    }
    // Vector prev SAI kích thước (không numCells) => bị bỏ qua như rỗng.
    {
        std::vector<int> wrongSize(5, 50); // numCells=3
        auto rs2 = computeRoadStates(wrongSize, empty, 2, 1, 100, 3);
        CHECK(rs2[0] == RoadState::CLEAR, "prev sai kich thuoc: bo qua => CLEAR");
    }
    // prev1 sai kích thước, prev2 đúng: chỉ prev2 được dùng.
    {
        std::vector<int> shortVec(1, 100), longVec(3, 100);
        auto rs3 = computeRoadStates(shortVec, longVec, 2, 1, 1000, 3);
        // sum = 100 (chỉ prev2). numTeams=2: crowded = 1*2 = 2, jammed = 1000*2 = 2000.
        // 100 >= 2 (CROWDED) nhưng 100 < 2000 (không JAMMED) => CROWDED.
        CHECK(rs3[1] == RoadState::CROWDED, "chi prev2 hop le: CROWDED (100 < 2000)");
        CHECK(rs3[1] != RoadState::CLEAR, "prev2 duoc dung that su");
        // Tăng prev2 vượt jammed: 2000 >= 2000 => JAMMED.
        std::fill(longVec.begin(), longVec.end(), 2000);
        auto rs4 = computeRoadStates(shortVec, longVec, 2, 1, 1000, 3);
        CHECK(rs4[1] == RoadState::JAMMED, "prev2 vuot jammed: JAMMED");
    }
}

// ================================================================
// NHÓM F — Fuzz nâng cao
// ================================================================

// Bộ so sánh dùng chung giữa impl và ref (giống stage 2 nhưng gọn).
static bool sameResults(const SimResult& r1, const SimResultRef& r2, int A, int N) {
    if (r1.ok != r2.ok) return false;
    if (!r1.ok) {
        return r1.errorCode == r2.errorCode && r1.badAgent == r2.badAgent
            && r1.badActionIdx == r2.badActionIdx;
    }
    for (int a = 0; a < A; ++a)
        if (r1.endStates[a].cell != r2.endStates[a].cell
            || r1.endStates[a].fuel != r2.endStates[a].fuel) return false;
    if (r1.portions != r2.portions || r1.dayChains != r2.dayChains) return false;
    auto h1 = r1.harvest, h2 = r2.harvest;
    auto cmp = [](const HarvestEntry& x, const HarvestEntry& y) {
        return std::tie(x.step, x.agent, x.spot) < std::tie(y.step, y.agent, y.spot);
    };
    std::sort(h1.begin(), h1.end(), cmp);
    std::sort(h2.begin(), h2.end(), cmp);
    if (h1 != h2) return false;
    for (int c = 0; c < N; ++c)
        if (r1.stops[c] != r2.stops[c]) return false;
    return true;
}

// Kiểm tra bất biến nội tại của kết quả hợp lệ.
static bool checkInvariants(const SimResult& r, const GameMap& m, int A, int steps) {
    // stops <= A * steps.
    long long tot = 0;
    for (int c = 0; c < m.N; ++c) {
        if (r.stops[c] < 0) return false;
        tot += r.stops[c];
    }
    if (tot > (long long)A * steps) return false;
    // portions <= tổng stock.
    int stock = 0;
    for (auto& s : m.spots) stock += s.maxStock;
    if (r.portions > stock || r.portions != (int)r.harvest.size()) return false;
    // Mỗi (agent, spot) xuất hiện tối đa 1 lần.
    for (size_t i = 0; i < r.harvest.size(); ++i)
        for (size_t j = i + 1; j < r.harvest.size(); ++j)
            if (r.harvest[i].agent == r.harvest[j].agent
                && r.harvest[i].spot == r.harvest[j].spot) return false;
    return true;
}

// Sinh 1 ca fuzz: trả về (map params, states, plans) qua tham số.
struct FuzzCase {
    GameMap map;
    HexGrid grid;
    Config cfg;
    DayInfo day;
    std::vector<AgentState> st;
    DayPlan plan;
    int totalStock;
};

static void genPlanActions(Rng& rng, const HexGrid& grid, const GameMap& m,
                           int startCell, int nActs, int maxK,
                           std::vector<Action>& out) {
    int cell = startCell;
    for (int k = 0; k < nActs; ++k) {
        if (rng.nextUint(3) == 0) {
            out.push_back({Action::WAIT, 0, (int)rng.nextUint(maxK)});
        } else {
            int target;
            if (rng.nextUint(4) == 0) target = rng.nextUint(m.N);
            else {
                std::vector<int> opts;
                for (int d = 0; d < 6; ++d) {
                    int nb = grid.neighbor(cell, d);
                    if (nb >= 0) opts.push_back(nb);
                }
                target = opts.empty() ? cell : opts[rng.nextUint(opts.size())];
            }
            out.push_back({Action::MOVE, target, 0});
            if (target >= 0 && target < m.N && m.passable(target)) {
                bool adj = false;
                for (int d = 0; d < 6; ++d) if (grid.neighbor(cell, d) == target) adj = true;
                if (adj) cell = target;
            }
        }
    }
}

// F28+F29+F30+F31+F32: fuzz tổng hợp: plan dài/ngày ngắn, refuel thông minh,
// maxStock đa dạng, ca biên mapgen, bất biến.
static void testFuzzAdvanced() {
    Rng rng(987654321);
    int checked = 0, mismatches = 0, invViol = 0;
    const int ITER = 60000;
    for (int it = 0; it < ITER; ++it) {
        // Ca bien mapgen xen ke.
        GenParams gp;
        gp.seed = rng.next();
        gp.H = rng.range(3, 13);
        gp.W = rng.range(3, 13);
        gp.numAgents = rng.range(2, 7);
        gp.numSpots = rng.range(1, 14);
        int mode = it % 6;
        gp.numChains = (mode == 0) ? 1 : rng.range(1, gp.numSpots);
        if (mode == 1) gp.numChains = gp.numSpots;           // moi spot mot chain
        gp.roadRatio = (mode == 2) ? 90 : rng.range(0, 40);   // gan toan Road
        gp.mountainRatio = (mode == 3) ? 60 : rng.range(0, 35);
        gp.pondRatio = (mode == 4) ? rng.range(0, 45) : rng.range(0, 20);
        GameMap m = generateMap(gp);
        if (m.agentStartCells.empty()) continue;
        HexLayout lys[2] = {HexLayout::EVEN_R, HexLayout::ODD_R};
        HexGrid grid(m, lys[it % 2]);

        Config cfg;
        cfg.F_max = (it % 17 == 0) ? 0 : rng.range(1, 15);

        for (int mask = 0; mask < 16; ++mask) {
            RuleVariant rv;
            rv.refill = (mask & 1) ? RefillMode::PRESENT_AT_STEP : RefillMode::BOTH_IDLE;
            rv.trafficCountsMove = mask & 2;
            rv.forcedWaitIsStop = mask & 4;
            rv.collectAtDayStart = mask & 8;

            DayInfo day;
            day.steps = (it % 3 == 0) ? rng.range(5, 15) : rng.range(16, 60);
            day.roadState.assign(m.N, RoadState::CLEAR);
            for (auto& rs : day.roadState)
                if (rng.nextUint(3) == 0) rs = (RoadState)rng.nextUint(3);

            int A = std::min((int)m.agentStartCells.size(), gp.numAgents);
            std::vector<AgentState> st(A);
            for (int a = 0; a < A; ++a) {
                st[a].cell = m.agentStartCells[rng.nextUint(m.agentStartCells.size())];
                st[a].type = (rng.nextUint(3) == 0) ? AgentType::REFUEL : AgentType::PATROL;
                st[a].fuel = rng.nextUint(cfg.F_max + 1);
            }
            DayPlan plan; plan.perAgent.resize(A);
            int smartPair = -1; // refuel theo patrol
            if (A >= 2 && rng.nextUint(2) == 0) {
                smartPair = rng.nextUint(A - 1);
                if (st[smartPair].type == AgentType::PATROL && st[smartPair + 1].type == AgentType::REFUEL)
                    st[smartPair + 1].cell = st[smartPair].cell; // cung o xuat phat
            }
            for (int a = 0; a < A; ++a) {
                int nActs = (it % 3 == 0) ? rng.range(8, 30) : rng.range(0, 8);
                int maxK = std::max(1, day.steps / 3);
                genPlanActions(rng, grid, m, st[a].cell, nActs, maxK, plan.perAgent[a]);
            }
            // Refuel "thong minh": copy plan patrol (neu cung o xuat phat).
            if (smartPair >= 0 && st[smartPair].type == AgentType::PATROL
                && st[smartPair + 1].type == AgentType::REFUEL
                && st[smartPair].cell == st[smartPair + 1].cell) {
                plan.perAgent[smartPair + 1] = plan.perAgent[smartPair];
            }

            auto r1 = simulateDay(m, grid, rv, cfg, day, st, plan);
            auto r2 = simulateDayRef(m, grid, rv, cfg, day, st, plan);
            ++checked;
            if (!sameResults(r1, r2, A, m.N)) {
                if (++mismatches <= 3)
                    printf("MISMATCH adv iter=%d mask=%d err=%d/%d bad=(%d,%d)/(%d,%d)\n",
                           it, mask, (int)r1.errorCode, (int)r2.errorCode,
                           r1.badAgent, r1.badActionIdx, r2.badAgent, r2.badActionIdx);
            }
            if (r1.ok && !checkInvariants(r1, m, A, day.steps)) {
                if (++invViol <= 3)
                    printf("INVARIANT VIOLATION iter=%d mask=%d portions=%d stops-sum>?\n",
                           it, mask, r1.portions);
            }
        }
    }
    printf("FUZZ-ADV: checked=%d mismatches=%d invariant-violations=%d\n",
           checked, mismatches, invViol);
    CHECK(mismatches == 0, "fuzz nang cao: impl khop ref");
    CHECK(invViol == 0, "fuzz nang cao: bat bien giu");
}

// ================================================================
// NHÓM G — Determinism & performance
// ================================================================

// G33: mapgen & simulateDay tái lập đúng — 2 lần chạy giống hệt.
static void testDeterminism() {
    Rng rng(555);
    // Mapgen: cùng seed => cùng map.
    {
        GenParams gp; gp.seed = 42; gp.H = 12; gp.W = 12;
        gp.numAgents = 5; gp.numSpots = 10; gp.numChains = 4;
        auto m1 = generateMap(gp);
        auto m2 = generateMap(gp);
        CHECK(m1.terrain == m2.terrain, "mapgen deterministic: terrain");
        CHECK(m1.spots.size() == m2.spots.size(), "mapgen deterministic: so spot");
        bool same = true;
        for (size_t i = 0; i < m1.spots.size(); ++i)
            same &= m1.spots[i].cell == m2.spots[i].cell
                 && m1.spots[i].chain == m2.spots[i].chain
                 && m1.spots[i].maxStock == m2.spots[i].maxStock;
        CHECK(same, "mapgen deterministic: noi dung spot");
        CHECK(m1.agentStartCells == m2.agentStartCells, "mapgen deterministic: agent start");
    }
    // Chuỗi sinh plan của fuzz: cùng seed => cùng chuỗi action.
    {
        GameMap m; m.H = 8; m.W = 8; m.N = 64; m.terrain.assign(64, Terrain::PLAIN);
        HexGrid g(m, HexLayout::EVEN_R);
        std::vector<Action> s1, s2;
        Rng r1(777), r2(777);
        genPlanActions(r1, g, m, 0, 50, 10, s1);
        genPlanActions(r2, g, m, 0, 50, 10, s2);
        CHECK(s1.size() == s2.size(), "plan gen deterministic: do dai");
        bool same = s1.size() == s2.size();
        for (size_t i = 0; i < s1.size(); ++i)
            same &= s1[i].kind == s2[i].kind && s1[i].target == s2[i].target && s1[i].k == s2[i].k;
        CHECK(same, "plan gen deterministic: noi dung");
    }
}

// G34: benchmark impl vs ref (thông tin, không fail).
static void testBenchmark() {
    // Sinh 20 map, moi map 1 plan hop le (safePlan) cho 10 agent.
    std::vector<GameMap> maps;
    std::vector<HexGrid> grids;
    std::vector<std::vector<AgentState>> sts;
    std::vector<DayPlan> plans;
    Rng rng(31337);
    Config cfg;
    for (int mi = 0; mi < 20; ++mi) {
        GenParams gp; gp.seed = 500 + mi;
        gp.H = 20; gp.W = 20; gp.numAgents = 10; gp.numSpots = 25; gp.numChains = 8;
        GameMap m = generateMap(gp);
        maps.push_back(m);
        grids.emplace_back(m, HexLayout::EVEN_R);
        std::vector<AgentState> st;
        DayPlan pl;
        for (int a = 0; a < 10 && a < (int)m.agentStartCells.size(); ++a) {
            st.push_back({m.agentStartCells[a], cfg.F_max,
                          (a % 4 == 3) ? AgentType::REFUEL : AgentType::PATROL});
        }
        plans.push_back(safePlan((int)st.size()));
        sts.push_back(st);
    }
    RuleVariant rv; Config c2 = cfg;
    const int REPS = 40;
    auto run = [&](bool useRef) {
        auto t0 = std::chrono::steady_clock::now();
        long long acc = 0;
        for (int rep = 0; rep < REPS; ++rep)
            for (size_t i = 0; i < maps.size(); ++i) {
                DayInfo day; day.steps = 100;
                day.roadState.assign(maps[i].N, RoadState::CLEAR);
                if (useRef) {
                    auto r = simulateDayRef(maps[i], grids[i], rv, c2, day, sts[i], plans[i]);
                    acc += r.portions;
                } else {
                    auto r = simulateDay(maps[i], grids[i], rv, c2, day, sts[i], plans[i]);
                    acc += r.portions;
                }
            }
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        printf("BENCH %s: %.1f ms (%d reps x %zu maps, acc=%lld)\n",
               useRef ? "ref " : "impl", ms, REPS, maps.size(), acc);
        return ms;
    };
    double implMs = run(false);
    double refMs = run(true);
    printf("BENCH speedup impl/ref = %.2fx\n", refMs / implMs);
    CHECK(refMs / implMs > 1.0, "bench: impl khong cham hon ref");
}

int main() {
    testTinyMaps();               // A
    testAllPondExceptStart();
    testSingleStepDay();
    testVeryLongDay();
    testAdjacencySymmetry();      // B
    testDiagonalColumns();
    testCostTable();
    testRefillAtStepZero();       // C
    testRefillBoundary();
    testRefillChain();
    testMovingRefuelNoRefill();
    testZeroMaxFuel();
    testTwoRefuelsIdempotent();
    testRefuelCannotHarvest();
    testMultiStock();            // D
    testArrivalAtLastStep();
    testRevisitSameSpotBlocked();
    testContestedArrivals();
    testSpotOnRoadMountain();
    testChainDedup();
    testCollectAtStartTwoPatrols();
    testThresholdBoundaries();    // E
    testRoadStateSameDay();
    testRoadStateEdgeInputs();
    testFuzzAdvanced();           // F
    testDeterminism();            // G
    testBenchmark();
    if (failures == 0) printf("=== TAT CA TEST SIM-EXTRA DAT ===\n");
    else printf("=== %d TEST THAT BAI ===\n", failures);
    return failures ? 1 : 0;
}
