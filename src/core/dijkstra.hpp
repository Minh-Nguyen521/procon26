#pragma once
#include "hexgrid.hpp"
#include "rng.hpp"
#include <vector>
#include <queue>
#include <algorithm>
#include <limits>

namespace hexudon {

// ===== Dijkstra theo trọng số steps =====
// Kết quả: dist (số steps) và prev (để dựng lại đường đi). Trả về false nếu
// trọng số kết hợp được dùng (bản này chỉ dùng steps).
struct DijkstraResult {
    std::vector<int> dist;
    std::vector<int> prev;
};

// Bản tham chiếu dùng STL priority_queue.
inline DijkstraResult dijkstraRef(const HexGrid& grid, int src, RoadState rs) {
    int N = grid.map().N;
    DijkstraResult res;
    res.dist.assign(N, -1);
    res.prev.assign(N, -1);
    using Node = std::pair<int,int>; // (dist, node)
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
    res.dist[src] = 0;
    pq.push({0, src});
    while (!pq.empty()) {
        auto [d, u] = pq.top(); pq.pop();
        if (d != res.dist[u]) continue;
        for (int k = 0; k < HexGrid::NUM_DIRS; ++k) {
            int v = grid.neighbor(u, k);
            if (v < 0) continue;
            int nd = d + grid.cost(u, rs).first;
            if (res.dist[v] < 0 || nd < res.dist[v]) {
                res.dist[v] = nd;
                res.prev[v] = u;
                pq.push({nd, v});
            }
        }
    }
    return res;
}

// Bản tổng quát: RoadState cho ngày, tham số cấu hình.
inline DijkstraResult dijkstraSteps(const HexGrid& grid, int src, RoadState rs) {
    int N = grid.map().N;
    DijkstraResult res;
    res.dist.assign(N, -1);
    res.prev.assign(N, -1);
    using Node = std::pair<int,int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
    res.dist[src] = 0;
    pq.push({0, src});
    while (!pq.empty()) {
        auto [d, u] = pq.top(); pq.pop();
        if (d != res.dist[u]) continue;
        for (int k = 0; k < HexGrid::NUM_DIRS; ++k) {
            int v = grid.neighbor(u, k);
            if (v < 0) continue;
            int nd = d + grid.cost(u, rs).first;
            if (res.dist[v] < 0 || nd < res.dist[v]) {
                res.dist[v] = nd;
                res.prev[v] = u;
                pq.push({nd, v});
            }
        }
    }
    return res;
}

// ===== Dijkstra với trọng số kết hợp steps + lambda * fuel =====
inline DijkstraResult dijkstraWeighted(const HexGrid& grid, int src, RoadState rs, int lambda) {
    int N = grid.map().N;
    DijkstraResult res;
    res.dist.assign(N, -1);
    res.prev.assign(N, -1);
    auto w = [&](int u) { auto [s, f] = grid.cost(u, rs); return s + lambda * f; };
    using Node = std::pair<int,int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
    res.dist[src] = 0;
    pq.push({0, src});
    while (!pq.empty()) {
        auto [d, u] = pq.top(); pq.pop();
        if (d != res.dist[u]) continue;
        for (int k = 0; k < HexGrid::NUM_DIRS; ++k) {
            int v = grid.neighbor(u, k);
            if (v < 0) continue;
            int nd = d + w(u);
            if (res.dist[v] < 0 || nd < res.dist[v]) {
                res.dist[v] = nd;
                res.prev[v] = u;
                pq.push({nd, v});
            }
        }
    }
    return res;
}

// Dựng lại đường đi từ prev.
inline std::vector<int> reconstructPath(const DijkstraResult& res, int dst) {
    std::vector<int> path;
    if (res.dist[dst] < 0) return path;
    for (int v = dst; v != -1; v = res.prev[v]) path.push_back(v);
    std::reverse(path.begin(), path.end());
    return path;
}

// ===== Bảng khoảng cách giữa mọi spot + vị trí xuất phát =====
// Ma trận phẳng dist[M*S + j], M = số node quan tâm (spots + agent starts), S = N.
// Rất rẻ: tối đa 1024 ô × (1024 spots) — thực tế chỉ cần M nguồn Dijkstra.
struct DistanceTable {
    // nodes: danh sách cell (spot cells và agent start cells)
    std::vector<int> nodes;      // cell của từng node
    std::vector<std::vector<int>> dist; // [nodeIndex][cell] = steps (-1 nếu không tới)
    std::vector<std::vector<int>> prev;  // để dựng lại đường đi

    int nodeIndexAtCell(int cell) const {
        for (size_t i = 0; i < nodes.size(); ++i)
            if (nodes[i] == cell) return (int)i;
        return -1;
    }
};

inline DistanceTable buildDistanceTable(const HexGrid& grid,
                                         const std::vector<int>& cellsOfInterest,
                                         RoadState rs) {
    DistanceTable table;
    table.nodes = cellsOfInterest;
    table.dist.resize(cellsOfInterest.size());
    table.prev.resize(cellsOfInterest.size());
    for (size_t i = 0; i < cellsOfInterest.size(); ++i) {
        auto res = dijkstraSteps(grid, cellsOfInterest[i], rs);
        table.dist[i] = std::move(res.dist);
        table.prev[i] = std::move(res.prev);
    }
    return table;
}

} // namespace hexudon
