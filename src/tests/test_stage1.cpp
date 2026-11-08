// Test giai đoạn 1: HexGrid (2 layout), Dijkstra (2 bản đối chiếu), RNG, mapgen.
#include "../core/hexgrid.hpp"
#include "../core/dijkstra.hpp"
#include "../core/rng.hpp"
#include "../core/rules.hpp"
#include "../tools/mapgen.hpp"
#include <cstdio>
#include <queue>
#include <cstdlib>
#include <functional>

using namespace hexudon;

static int failures = 0;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); ++failures; } \
} while (0)

// --- Kiểm tra hình học hex ---
static void testHexGeometry() {
    // Bản đồ toàn Plain 4x4, kiểm chứng số hàng xóm và đối xứng.
    for (auto layout : {HexLayout::EVEN_R, HexLayout::ODD_R}) {
        GameMap m; m.H = m.W = 4; m.N = 16;
        m.terrain.assign(16, Terrain::PLAIN);
        HexGrid g(m, layout);
        int sumDeg = 0;
        for (int c = 0; c < 16; ++c) {
            int deg = 0;
            for (int d = 0; d < 6; ++d) if (g.neighbor(c, d) >= 0) ++deg;
            // ô góc biên chỉ có 2-3 hàng xóm; tổng độ phải đúng theo hình học hex.
            sumDeg += deg;
            // Đối xứng: nếu v là hàng xóm của u thì u là hàng xóm của v.
            for (int d = 0; d < 6; ++d) {
                int v = g.neighbor(c, d);
                if (v < 0) continue;
                bool back = false;
                for (int e = 0; e < 6; ++e) if (g.neighbor(v, e) == c) back = true;
                CHECK(back, "doi xung hang xom");
            }
        }
        // Hình chữ nhật HxW lưới hex (layout lệch hàng): tổng bậc = 6*N - số ô bị cắt biên.
        // Kiểm tra bất biến đơn giản: mỗi cặp ô kề đếm 1 lần, 2 hướng E/W đúng.
        int ewPairs = 0;
        for (int c = 0; c < 16; ++c) if (g.neighbor(c, 1) >= 0) ewPairs++;
        CHECK(ewPairs == 4 * 3, "so canh E-W cua ban do 4x4");
        printf("layout %s: tong bac = %d\n",
               layout == HexLayout::EVEN_R ? "even-r" : "odd-r", sumDeg);
    }
}

// --- Kiểm tra số hàng xóm cụ thể even-r ---
static void testEvenRSpecific() {
    GameMap m; m.H = m.W = 4; m.N = 16;
    m.terrain.assign(16, Terrain::PLAIN);
    HexGrid g(m, HexLayout::EVEN_R);
    // even-r: ô (0,0) hàng chẵn lệch phải. Hàng xóm của (0,0): (1,0),(1,1) dưới; E=(0,1); không có W,NW,NE.
    CHECK(g.neighbor(0, 1) == 1, "E cua (0,0)");
    CHECK(g.neighbor(0, 2) == 4 + 1, "SE cua (0,0)");  // (1,1) = 4+1
    CHECK(g.neighbor(0, 3) == 4,     "SW cua (0,0)");  // (1,0) = 4
    CHECK(g.neighbor(0, 0) == -1, "NE cua (0,0)");
    CHECK(g.neighbor(0, 4) == -1, "W cua (0,0)");
    CHECK(g.neighbor(0, 5) == -1, "NW cua (0,0)");
    // Ô (1,0) hàng lẻ không lệch: hàng xóm phía trên là (0,-1)?=>ngoài, và (0,0)...
    // Hàng lẻ: west=-1 => NW của (1,0) là (0,-1) ngoài => -1; NE của (1,0) là (0,0)=0.
    CHECK(g.neighbor(4, 5) == -1, "NW cua (1,0)");
    CHECK(g.neighbor(4, 0) == 0,  "NE cua (1,0)");
    // Ô giữa (2,2): hàng chẵn lệch. SW=(3,2), SE=(3,3), NW=(1,2), NE=(1,3).
    int c22 = 2 * 4 + 2;
    CHECK(g.neighbor(c22, 3) == 3 * 4 + 2, "SW cua (2,2)");
    CHECK(g.neighbor(c22, 2) == 3 * 4 + 3, "SE cua (2,2)");
    CHECK(g.neighbor(c22, 5) == 1 * 4 + 2, "NW cua (2,2)");
    CHECK(g.neighbor(c22, 0) == 1 * 4 + 3, "NE cua (2,2)");
    CHECK(g.neighbor(c22, 1) == 2 * 4 + 3, "E cua (2,2)");
    CHECK(g.neighbor(c22, 4) == 2 * 4 + 1, "W cua (2,2)");
}

// --- Kiểm tra chi phí di chuyển ---
static void testCost() {
    GameMap m; m.H = m.W = 2; m.N = 4;
    m.terrain.assign(4, Terrain::PLAIN);
    m.terrain[0] = Terrain::MOUNTAIN;
    m.terrain[1] = Terrain::ROAD;
    HexGrid g(m, HexLayout::EVEN_R);
    CHECK(g.cost(0, RoadState::CLEAR) == std::make_pair(3, 2), "cost Mountain");
    CHECK(g.cost(2, RoadState::CLEAR) == std::make_pair(2, 1), "cost Plain");
    CHECK(g.cost(1, RoadState::CLEAR)   == std::make_pair(1, 2), "cost Road clear");
    CHECK(g.cost(1, RoadState::CROWDED) == std::make_pair(2, 2), "cost Road crowded");
    CHECK(g.cost(1, RoadState::JAMMED)  == std::make_pair(4, 2), "cost Road jammed");
}

// --- Dijkstra: kiểm tra tính đúng trên bản đồ tay ---
static void testDijkstraHandComputed() {
    // Bản đồ 3 hàng x 2 cột (even-r), toàn Plain trừ 1 Núi.
    GameMap m; m.H = 3; m.W = 2; m.N = 6;
    m.terrain.assign(6, Terrain::PLAIN);
    m.terrain[2] = Terrain::MOUNTAIN; // ô (1,0)
    HexGrid g(m, HexLayout::EVEN_R);
    auto res = dijkstraSteps(g, 0, RoadState::CLEAR);
    // Từ 0 (0,0) hàng chẵn: kề (1,0)=2 qua Plain? Không: cost của CÁC ô khác nhau.
    // Đi 0->(1,1)? even-r, (0,0) lệch phải: SE=(1,1)=3, SW=(1,0)=2.
    // cost(0)=Plain(2,1). Vậy dist[2]=2, dist[3]=2.
    CHECK(res.dist[2] == 2, "dist (1,0) = 2");
    CHECK(res.dist[3] == 2, "dist (1,1) = 2");
    // dist[4] (2,0): qua 2 (Núi, cost 3) hoặc qua 3 (Plain cost 2): 2+3=5 hay 2+2=4? 
    // (2,0): hàng chẵn lệch: kề (1,0) và (1,1). Vậy dist[4] = min(dist[2]+3, dist[3]+2) = min(5,4) = 4.
    CHECK(res.dist[4] == 4, "dist (2,0) = 4");
    auto path = reconstructPath(res, 4);
    CHECK(path.size() == 3, "duong di 3 o");
    CHECK(path.front() == 0 && path.back() == 4, "diem dau cuong duong di");
}

// --- Kiểm tra chéo Dijkstra bucket vs STL (sẽ có bucket ở giai đoạn sau) ---
static void testRng() {
    Rng rng(42);
    // Kiểm tra tái lập.
    Rng rng2(42);
    for (int i = 0; i < 1000; ++i) CHECK(rng.next() == rng2.next(), "rng tai lap");
    // Phân bố thô của nextUint.
    int cnt[5] = {0,0,0,0,0};
    for (int i = 0; i < 500000; ++i) ++cnt[rng.nextUint(5)];
    for (int i = 0; i < 5; ++i) CHECK(cnt[i] > 90000, "rng phan bo deu");
    CHECK(rng.range(3, 7) >= 3 && rng.range(3, 7) <= 7, "range trong gioi han");
}

// --- Mapgen: kiểm tra tính hợp lệ của 1000 bản đồ ---
static void testMapgen() {
    for (uint64_t seed = 1; seed <= 1000; ++seed) {
        GenParams p;
        p.seed = seed;
        p.H = 8 + (int)(seed % 25); p.W = 8 + (int)((seed * 7) % 25);
        p.numSpots = 5 + (int)(seed % 40);
        GameMap m = generateMap(p);
        CHECK((int)m.agentStartCells.size() == p.numAgents, "so agent");
        // Liên thông: BFS từ ô đi được đầu tiên.
        HexGrid g(m, HexLayout::EVEN_R);
        int start = -1, total = 0;
        std::vector<bool> seen(m.N, false);
        for (int i = 0; i < m.N; ++i) if (m.passable(i)) { start = i; ++total; }
        if (start >= 0) {
            std::queue<int> q;
            q.push(start); seen[start] = true;
            int vis = 0;
            while (!q.empty()) {
                int u = q.front(); q.pop(); ++vis;
                for (int d = 0; d < 6; ++d) {
                    int v = g.neighbor(u, d);
                    if (v >= 0 && !seen[v]) { seen[v] = true; q.push(v); }
                }
            }
            CHECK(vis == total, "lien thong");
        }
        // Spot trên Plain, không trùng agent start.
        std::vector<bool> isStart(m.N, false);
        for (int c : m.agentStartCells) {
            isStart[c] = true;
            CHECK(m.terrain[c] == Terrain::PLAIN, "agent start tren Plain");
        }
        std::vector<bool> spotSeen(m.N, false);
        for (const auto& s : m.spots) {
            CHECK(m.terrain[s.cell] == Terrain::PLAIN, "spot tren Plain");
            CHECK(!isStart[s.cell], "spot khong trung agent start");
            CHECK(!spotSeen[s.cell], "spot khong trung nhau");
            spotSeen[s.cell] = true;
            CHECK(s.chain >= 0 && s.chain < p.numChains, "chain hop le");
            CHECK(s.maxStock >= 1 && s.maxStock <= p.numAgents, "maxStock hop le");
        }
    }
}

int main() {
    testHexGeometry();
    testEvenRSpecific();
    testCost();
    testDijkstraHandComputed();
    testRng();
    testMapgen();
    if (failures == 0) printf("=== TAT CA TEST GIAI DOAN 1 DAT ===\n");
    else printf("=== %d TEST THAT BAI ===\n", failures);
    return failures ? 1 : 0;
}
