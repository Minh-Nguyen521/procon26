// hex_graph.hpp — Precomputed hex graph + Dial's APSP tables.
// Zero heap allocation in search loops: all tables are flat cache-aligned arrays.
#pragma once
#include "../core/hexgrid.hpp"
#include "../core/types.hpp"
#include <array>
#include <span>
#include <cstring>
#include <algorithm>

namespace hexudon {

// Grid capacity: spec max board is 32x32 = 1024 cells (min 8x8). Earlier a
// generated OUT-OF-SPEC 40x40 map segfaulted here; the fix belongs in the
// map GENERATOR (clamped to 8..32), not in these buffers — 2048^2 tables
// would cost 25MB for boards that cannot legally occur.
constexpr int MAX_CELLS = 1024;

// BitBoard word count follows (spots/chains bitsets live WELL below 1024,
// but keep the two in sync so a future bump doesn't half-work).
constexpr int BB_WORDS = 16; // 1024 bits

// Flat bitboard: 1024 bits = 16 x uint64_t words (BB_WORDS).
struct BitBoard {
    std::array<uint64_t, BB_WORDS> w{};
    inline void set(int i) noexcept      { w[i >> 6] |= (1ull << (i & 63)); }
    inline void reset(int i) noexcept    { w[i >> 6] &= ~(1ull << (i & 63)); }
    inline bool test(int i) const noexcept { return (w[i >> 6] >> (i & 63)) & 1; }
    inline bool any() const noexcept {
        for (auto x : w) if (x) return true;
        return false;
    }
    inline int count() const noexcept {
        int c = 0;
        for (auto x : w) c += std::popcount(x);
        return c;
    }
    inline void orWith(const BitBoard& o) noexcept {
        for (int i = 0; i < BB_WORDS; ++i) w[i] |= o.w[i];
    }
    inline void clear() noexcept { w.fill(0); }
    inline int first() const noexcept {
        for (int i = 0; i < BB_WORDS; ++i)
            if (w[i]) return (i << 6) + std::countr_zero(w[i]);
        return -1;
    }
    inline int next(int i) const noexcept {
        int wI = (i + 1) >> 6;
        if (wI < BB_WORDS) {
            uint64_t m = w[wI] & (~0ull << ((i + 1) & 63));
            if (m) return (wI << 6) + std::countr_zero(m);
        }
        for (int j = wI + 1; j < BB_WORDS; ++j)
            if (w[j]) return (j << 6) + std::countr_zero(w[j]);
        return -1;
    }
};

// All-pairs precomputation for one day (fixed road state per cell).
// Step weights are integers in {1,2,3,4} => Dial's bucket queue.
struct alignas(64) ApspTables {
    int N = 0;
    // min_steps[u*N+v], min_fuel[u*N+v]: -1 if unreachable.
    alignas(64) std::array<int16_t, MAX_CELLS * MAX_CELLS> min_steps{};
    alignas(64) std::array<int16_t, MAX_CELLS * MAX_CELLS> min_fuel{};
    // next_hop[u*N+v]: first neighbor on a min-steps path u->v, -1 if none/u==v.
    alignas(64) std::array<int16_t, MAX_CELLS * MAX_CELLS> next_hop{};

    inline int steps(int u, int v) const noexcept { return min_steps[(size_t)u * N + v]; }
    inline int fuel(int u, int v) const noexcept   { return min_fuel[(size_t)u * N + v]; }
    inline int hop(int u, int v) const noexcept    { return next_hop[(size_t)u * N + v]; }

    void compute(const HexGrid& grid, const DayInfo& day);

    // Destination-rooted sparse precompute: runs ONE Dial search per
    // destination of interest on the REVERSED edge set. Fills steps/fuel/hop
    // columns for those destinations for ALL origins. Costs belong to the
    // ORIGIN cell of each forward edge, i.e. to the HEAD of each reverse
    // edge (the neighbor we relax FROM), so reverse relaxation charges
    // grid.cost(neighbor). ~#dests searches instead of N -> <1 ms typically.
    // `dests`: list of destination cells. Other (u,v) queries return -1.
    void computeDestinations(const HexGrid& grid, const DayInfo& day,
                             std::span<const int> dests);
};

// Dial's algorithm per source; steps weight belongs to ORIGIN cell.
// Buckets indexed by distance (bounded by N * maxweight), reused per source.
inline void apspDial(const HexGrid& grid, const DayInfo& day, int N,
                     int16_t* __restrict stepsOut,
                     int16_t* __restrict fuelOut,
                     int16_t* __restrict hopOut) {
    constexpr int INF = 0x7fff;
    static thread_local std::array<int16_t, MAX_CELLS> dist;
    static thread_local std::array<int16_t, MAX_CELLS> fuel;
    static thread_local std::array<int16_t, MAX_CELLS> hop;
    static thread_local std::array<int16_t, 4 * MAX_CELLS + 4> bucketHead;
    static thread_local std::array<int16_t, MAX_CELLS> nextB;   // intrusive next
    static thread_local std::array<int16_t, MAX_CELLS> prevB;   // intrusive prev (-1 = head)
    static thread_local std::array<int16_t, MAX_CELLS> inBucketOf; // bucket index or -1
    static thread_local std::array<uint8_t, MAX_CELLS> finalized;

    const int maxDist = 4 * N + 1;
    for (int src = 0; src < N; ++src) {
        if (!grid.map().passable(src)) {
            for (int v = 0; v < N; ++v) {
                stepsOut[(size_t)src * N + v] = -1;
                fuelOut[(size_t)src * N + v]  = -1;
                hopOut[(size_t)src * N + v]   = -1;
            }
            stepsOut[(size_t)src * N + src] = 0;
            fuelOut[(size_t)src * N + src]  = 0;
            continue;
        }
        for (int v = 0; v < N; ++v) {
            dist[v] = INF; fuel[v] = INF; hop[v] = -1;
            finalized[v] = 0; inBucketOf[v] = -1;
        }
        // Reset buckets: a bucket may empty and refill several times per pass,
        // so watermark lists would overflow; plain reset is only ~8KB.
        std::memset(bucketHead.data(), 0xff, sizeof(int16_t) * (maxDist + 1));

        // Doubly-linked buckets: a node lives in AT MOST one bucket at a time,
        // so a re-insertion with an improved distance unlinks the old entry
        // first (O(1) decrease-key). No stale entries, no severed chains.
        auto unlinkNode = [&](int v) {
            int b = inBucketOf[v];
            if (b < 0) return;
            int nx = nextB[v], pv = prevB[v];
            if (pv >= 0) nextB[pv] = nx; else bucketHead[b] = nx;
            if (nx >= 0) prevB[nx] = pv;
            inBucketOf[v] = -1;
        };
        auto push = [&](int v, int d) {
            if (finalized[v]) return;
            if (inBucketOf[v] >= 0) unlinkNode(v);
            nextB[v] = bucketHead[d];
            prevB[v] = -1;
            if (bucketHead[d] >= 0) prevB[bucketHead[d]] = (int16_t)v;
            bucketHead[d] = (int16_t)v;
            inBucketOf[v] = (int16_t)d;
        };
        dist[src] = 0; fuel[src] = 0;
        push(src, 0);

        for (int d = 0; d <= maxDist; ++d) {
            while (bucketHead[d] >= 0) {
                int v = bucketHead[d];
                bucketHead[d] = nextB[v];
                if (bucketHead[d] >= 0) prevB[bucketHead[d]] = -1;
                inBucketOf[v] = -1;
                if (finalized[v] || dist[v] != d) continue;
                finalized[v] = 1;
                for (int k = 0; k < HexGrid::NUM_DIRS; ++k) {
                    int u = grid.neighbor(v, k);
                    if (u < 0) continue;
                    auto [cs, cf] = grid.cost(v, day.roadState[v]);
                    int nd = d + cs, nf = fuel[v] + cf;
                    if (nd < dist[u] || (nd == dist[u] && nf < fuel[u])) {
                        dist[u] = (int16_t)nd;
                        fuel[u] = (int16_t)nf;
                        hop[u] = (v == src) ? (int16_t)u : hop[v];
                        push(u, nd);
                    }
                }
            }
        }
        for (int v = 0; v < N; ++v) {
            size_t idx = (size_t)src * N + v;
            stepsOut[idx] = (dist[v] == INF) ? -1 : dist[v];
            fuelOut[idx]  = (fuel[v] == INF) ? -1 : fuel[v];
            hopOut[idx]   = (v == src) ? (int16_t)-1
                          : (dist[v] == INF) ? (int16_t)-1 : hop[v];
        }
    }
}

inline void ApspTables::compute(const HexGrid& grid, const DayInfo& day) {
    N = grid.map().N;
    apspDial(grid, day, N, min_steps.data(), min_fuel.data(), next_hop.data());
}

inline void ApspTables::computeDestinations(const HexGrid& grid, const DayInfo& day,
                                            std::span<const int> dests) {
    N = grid.map().N;
    // Whole table "unknown" (-1) initially: cells queried for non-precomputed
    // destinations legitimately return -1 (callers fall back / truncate).
    std::memset(min_steps.data(), 0xff, sizeof(int16_t) * (size_t)N * N);
    std::memset(min_fuel.data(), 0xff, sizeof(int16_t) * (size_t)N * N);
    std::memset(next_hop.data(), 0xff, sizeof(int16_t) * (size_t)N * N);

    constexpr int INF = 0x7fff;
    static thread_local std::array<int16_t, MAX_CELLS> dist;
    static thread_local std::array<int16_t, MAX_CELLS> fuel;
    static thread_local std::array<int16_t, MAX_CELLS> hop;   // predecessor toward dest
    static thread_local std::array<int16_t, 4 * MAX_CELLS + 4> bucketHead;
    static thread_local std::array<int16_t, MAX_CELLS> nextB, prevB, inBucketOf;
    static thread_local std::array<uint8_t, MAX_CELLS> finalized;
    static thread_local std::array<int16_t, 6 * MAX_CELLS> revAdjStart; // CSR offsets
    static thread_local std::array<int16_t, 6 * MAX_CELLS> revAdj;      // reverse edges (6N max)

    const int maxDist = 4 * N + 1;

    // Build reverse adjacency ONCE (CSR): for forward edge (u -> v) present,
    // reverse edge (v -> u) exists; relaxing reverse edge FROM u toward-root
    // charges cost of the forward-edge ORIGIN u.
    // revAdj lists, for each node x, the neighbors u with forward edge (u->x).
    {
        int cnt = 0;
        for (int v = 0; v < N; ++v) {
            revAdjStart[v] = (int16_t)cnt;
            if (!grid.map().passable(v)) continue;
            for (int d = 0; d < 6; ++d) {
                int u = grid.neighbor(v, d);
                if (u < 0) continue; // symmetric: u->v exists iff v->u exists
                revAdj[cnt++] = (int16_t)u;
            }
        }
        revAdjStart[N] = (int16_t)cnt;
    }

    for (int dst : dests) {
        if (dst < 0 || dst >= N || !grid.map().passable(dst)) continue;
        for (int v = 0; v < N; ++v) {
            dist[v] = INF; fuel[v] = INF; hop[v] = -1;
            finalized[v] = 0; inBucketOf[v] = -1;
        }
        std::memset(bucketHead.data(), 0xff, sizeof(int16_t) * (maxDist + 1));

        auto unlinkNode = [&](int v) {
            int b = inBucketOf[v];
            if (b < 0) return;
            int nx = nextB[v], pv = prevB[v];
            if (pv >= 0) nextB[pv] = nx; else bucketHead[b] = nx;
            if (nx >= 0) prevB[nx] = pv;
            inBucketOf[v] = -1;
        };
        auto push = [&](int v, int d) {
            if (finalized[v]) return;
            if (inBucketOf[v] >= 0) unlinkNode(v);
            nextB[v] = bucketHead[d];
            prevB[v] = -1;
            if (bucketHead[d] >= 0) prevB[bucketHead[d]] = (int16_t)v;
            bucketHead[d] = (int16_t)v;
            inBucketOf[v] = (int16_t)d;
        };
        dist[dst] = 0; fuel[dst] = 0;
        push(dst, 0);

        for (int d = 0; d <= maxDist; ++d) {
            while (bucketHead[d] >= 0) {
                int v = bucketHead[d];
                bucketHead[d] = nextB[v];
                if (bucketHead[d] >= 0) prevB[bucketHead[d]] = -1;
                inBucketOf[v] = -1;
                if (finalized[v] || dist[v] != d) continue;
                finalized[v] = 1;
                // Relax reverse edges x -> v (forward edge v_orig=x is (x -> v_root)):
                // traveling forward from x toward dst uses x's own cost.
                for (int e = revAdjStart[v]; e < revAdjStart[v + 1]; ++e) {
                    int x = revAdj[e];
                    auto [cs, cf] = grid.cost(x, day.roadState[x]);
                    int nd = d + cs, nf = fuel[v] + cf;
                    if (nd < dist[x] || (nd == dist[x] && nf < fuel[x])) {
                        dist[x] = (int16_t)nd;
                        fuel[x] = (int16_t)nf;
                        hop[x] = (int16_t)v;  // forward: from x, move to v
                        push(x, nd);
                    }
                }
            }
        }
        for (int u = 0; u < N; ++u) {
            size_t idx = (size_t)u * N + dst;
            min_steps[idx] = (dist[u] == INF) ? -1 : dist[u];
            min_fuel[idx]  = (fuel[u] == INF) ? -1 : fuel[u];
            next_hop[idx]  = (u == dst) ? (int16_t)-1
                            : (dist[u] == INF) ? (int16_t)-1 : hop[u];
        }
    }
}

} // namespace hexudon
