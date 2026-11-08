#pragma once
#include "types.hpp"
#include "rules.hpp"
#include <vector>
#include <utility>
#include <cassert>

namespace hexudon {

// Lưới lục giác: bảng kề 6 hướng tính sẵn, neighbor(cell,d) = id ô kề hoặc -1.
// Layout odd-r: hàng lẻ dịch phải nửa ô. Layout even-r: hàng chẵn dịch phải nửa ô.
// Thứ tự 6 hướng: NE=0, E=1, SE=2, SW=3, W=4, NW=5.
class HexGrid {
public:
    static constexpr int NUM_DIRS = 6;

    HexGrid(const GameMap& map, HexLayout layout)
        : map_(&map), layout_(layout), N_(map.N) {
        nbr_.assign((size_t)N_ * NUM_DIRS, -1);
        for (int cell = 0; cell < N_; ++cell) {
            if (!map_->passable(cell)) continue;
            int r = map_->row(cell), c = map_->col(cell);
            for (int d = 0; d < NUM_DIRS; ++d) {
                auto [dr, dc] = dirOffset(r, d);
                int nr = r + dr, nc = c + dc;
                if (map_->inBounds(nr, nc)) {
                    int ncell = nr * map_->W + nc;
                    if (map_->passable(ncell)) nbr_[(size_t)cell * NUM_DIRS + d] = ncell;
                }
            }
        }
    }

    // Ô kề theo hướng d (0..5); -1 nếu ngoài biên hoặc là Ao.
    inline int neighbor(int cell, int d) const {
        assert(cell >= 0 && cell < N_);
        assert(d >= 0 && d < NUM_DIRS);
        return nbr_[(size_t)cell * NUM_DIRS + d];
    }

    // Chi phí đi TỪ ô u: (steps, fuel) theo địa hình và trạng thái đường của ngày.
    inline std::pair<int,int> cost(int u, RoadState rs) const {
        switch (map_->terrain[u]) {
            case Terrain::PLAIN:    return {TERRAIN_STEPS[0], TERRAIN_FUEL[0]};
            case Terrain::MOUNTAIN: return {TERRAIN_STEPS[1], TERRAIN_FUEL[1]};
            case Terrain::ROAD:     return {ROAD_STEPS[(int)rs], ROAD_FUEL};
            case Terrain::POND:     assert(false); return {0, 0};
        }
        return {0, 0};
    }

    inline const GameMap& map() const { return *map_; }

private:
    // Với layout lệch hàng ngang, hàng "lệch trái" so với hàng kia là:
    //   odd-r  : hàng lẻ lệch phải => khi đi lên/xuống, shift = 0 hoặc -1
    //   even-r : hàng chẵn lệch phải
    // shiftCol: cột của ô kề trên hàng khác so với cột hiện tại (cho hướng tây-bắc),
    // hai hướng còn lại trên hàng đó là shift và shift+1.
    inline std::pair<int,int> dirOffset(int r, int d) const {
        // r%2==1 với odd-r, r%2==0 với even-r => hàng lệch phải
        bool shiftedRight = (layout_ == HexLayout::ODD_R) ? (r & 1) : !(r & 1);
        // Hàng lệch phải (tâm ô ở x = c + 0.5): ô kề trên hàng khác ở cột c và c+1.
        // Hàng không lệch (tâm ở x = c): ô kề ở cột c-1 và c.
        int west = shiftedRight ? 0 : -1;
        switch (d) {
            case 0: return {-1, west + 1}; // NE
            case 1: return { 0, 1};        // E
            case 2: return { 1, west + 1}; // SE
            case 3: return { 1, west};     // SW
            case 4: return { 0, -1};       // W
            case 5: return {-1, west};     // NW
            default: assert(false); return {0, 0};
        }
    }

    const GameMap* map_;
    HexLayout layout_;
    int N_ = 0;
    std::vector<int32_t> nbr_; // flat [N * 6]
};

} // namespace hexudon
