#pragma once
#include "../core/types.hpp"
#include "../core/rng.hpp"
#include "../core/hexgrid.hpp"
#include "../core/rules.hpp"
#include <vector>
#include <random>
#include <algorithm>
#include <utility>

namespace hexudon {

// Sinh bản đồ ngẫu nhiên hợp lệ: mọi ô đi được liên thông, spot trên Plain,
// agent start trên Plain không trùng spot.
struct GenParams {
    int H = 16, W = 16;
    int numAgents = 5;       // 3..8
    int numSpots = 20;       // số spot mong muốn
    int numChains = 6;       // 1..numSpots
    int pondRatio = 15;      // % ô là Ao
    int mountainRatio = 15;  // % ô là Núi
    int roadRatio = 15;      // % ô là Đường
    uint64_t seed = 1;

    // Ca biên:
    // numChains = 1: mọi spot cùng một chuỗi.
    // numChains >= numSpots: mỗi spot một chuỗi (một chuỗi cho mỗi điểm).
    // roadRatio cao (ví dụ 80): map gần như toàn Đường.
    // mountainRatio cao (ví dụ 60): rất nhiều Núi.
    // pondRatio = 0 hoặc cao (ví dụ 40): thay đổi tỉ lệ Ao.
};

inline GameMap generateMap(const GenParams& p) {
    Rng rng(p.seed);
    GameMap m;
    m.H = p.H; m.W = p.W; m.N = p.H * p.W;
    m.terrain.assign(m.N, Terrain::PLAIN);

    // Gán địa hình theo tỉ lệ.
    for (int i = 0; i < m.N; ++i) {
        int x = rng.range(0, 99);
        if (x < p.pondRatio) m.terrain[i] = Terrain::POND;
        else if (x < p.pondRatio + p.mountainRatio) m.terrain[i] = Terrain::MOUNTAIN;
        else if (x < p.pondRatio + p.mountainRatio + p.roadRatio) m.terrain[i] = Terrain::ROAD;
    }

    // Đảm bảo liên thông: giữ thành phần liên thông lớn nhất, phần còn lại đổi thành Plain.
    // (Union-Find)
    std::vector<int> par(m.N);
    for (int i = 0; i < m.N; ++i) par[i] = i;
    auto find = [&](int x) { while (par[x] != x) x = par[x] = par[par[x]]; return x; };
    auto unite = [&](int a, int b) { a = find(a); b = find(b); if (a != b) par[a] = b; };
    // Dùng HexGrid (even-r) để tìm hàng xóm liên thông.
    HexGrid tmpG(m, HexLayout::EVEN_R);
    for (int cell = 0; cell < m.N; ++cell)
        if (m.terrain[cell] != Terrain::POND)
            for (int d = 0; d < 6; ++d) {
                int nb = tmpG.neighbor(cell, d);
                if (nb >= 0) unite(cell, nb);
            }

    // Tìm root của thành phần lớn nhất.
    std::vector<int> cnt(m.N, 0);
    for (int cell = 0; cell < m.N; ++cell)
        if (m.terrain[cell] != Terrain::POND) cnt[find(cell)]++;
    int bestRoot = -1;
    for (int i = 0; i < m.N; ++i)
        if (cnt[i] > 0 && (bestRoot < 0 || cnt[i] > cnt[bestRoot])) bestRoot = i;
    // Các ô không thuộc thành phần lớn nhất => Ao (đảo bị bao quanh bởi Ao,
    // đổi thành Plain không giúp liên thông).
    if (bestRoot >= 0) {
        for (int cell = 0; cell < m.N; ++cell)
            if (m.terrain[cell] != Terrain::POND && find(cell) != bestRoot)
                m.terrain[cell] = Terrain::POND;
    }

    // Danh sách ô Plain có thể đặt spot / agent.
    std::vector<int> plainCells;
    for (int i = 0; i < m.N; ++i)
        if (m.terrain[i] == Terrain::PLAIN) plainCells.push_back(i);

    // Trộn ngẫu nhiên.
    for (size_t i = plainCells.size(); i > 1; --i)
        std::swap(plainCells[i - 1], plainCells[rng.nextUint(i)]);

    // Đặt agent trước (không trùng nhau — đề không cấm nhưng để đơn giản).
    m.agentStartCells.clear();
    size_t idx = 0;
    for (int a = 0; a < p.numAgents && idx < plainCells.size(); ++a, ++idx)
        m.agentStartCells.push_back(plainCells[idx]);

    // Đặt spot (không trùng agent start, không trùng nhau).
    m.spots.clear();
    std::vector<bool> used(m.N, false);
    for (int c : m.agentStartCells) used[c] = true;
    int placed = 0;
    for (; idx < plainCells.size() && placed < p.numSpots; ++idx) {
        int cell = plainCells[idx];
        if (used[cell]) continue;
        Spot s;
        s.cell = cell;
        s.chain = rng.range(0, p.numChains - 1);
        s.maxStock = rng.range(1, p.numAgents);
        m.spots.push_back(s);
        used[cell] = true;
        ++placed;
    }
    m.numChains = 0;
    for (const auto& s : m.spots) m.numChains = std::max(m.numChains, s.chain + 1);
    return m;
}

} // namespace hexudon
