#pragma once
#include "types.hpp"
#include "config.hpp"
#include "hexgrid.hpp"
#include <vector>
#include <array>
#include <bitset>
#include <string>

namespace hexudon {

// ===== Kết quả mô phỏng một ngày =====
enum class SimError : uint8_t {
    OK = 0,
    BAD_ACTION_COUNT,   // plan.perAgent.size() != start.size()
    BAD_TARGET_POND,    // MOVE vào Ao
    BAD_TARGET_ADJ,     // MOVE tới ô không kề
    NOT_ENOUGH_STEPS,   // MOVE/WAIT vượt quá số step còn lại của ngày
    NOT_ENOUGH_FUEL,    // patrol không đủ nhiên liệu cho MOVE
    ZERO_WAIT,          // WAIT(k) với k < 1
    REFUEL_HAS_FUEL,    // refuel bị trừ nhiên liệu (lỗi nội bộ)
    DEAD_STUCK          // patrol hết nhiên liệu và vẫn được lệnh MOVE
};

const char* describeError(SimError e);

struct SimResult {
    bool ok = false;
    SimError errorCode = SimError::OK;
    int badAgent = -1;        // agent gây lỗi (nếu có)
    int badActionIdx = -1;    // action index gây lỗi (nếu có)

    std::vector<AgentState> endStates;       // trạng thái cuối ngày
    std::vector<HarvestEntry> harvest;       // các lần thu (agent, spot, step)
    std::vector<std::vector<Seg>> timelines; // timeline từng tác nhân (để đánh giá tăng dần)
    std::vector<int> stops;                  // stops[cell] của đội này, chỉ ô Road có giá trị > 0
    int portions = 0;                        // tổng phần udon trong ngày

    std::bitset<1024> dayChains;             // tập chuỗi thu được trong ngày (index chain)
};

// Mô phỏng một ngày.
// Mô hình thời gian: Action nối tiếp từ step 0. MOVE(target) tốn c = steps(ô xuất phát)
// theo roadState của ngày: tác nhân "ở" ô xuất phát trong [t, t+c), ở ô target từ t+c.
// Patrol bị trừ fuel NGAY lúc bắt đầu action (trước khi xét nạp nhiên liệu).
// Forced wait: phần step còn lại sau action cuối.
SimResult simulateDay(const GameMap& map, const HexGrid& grid, const RuleVariant& rules,
                       const Config& cfg, const DayInfo& day,
                       const std::vector<AgentState>& start, const DayPlan& plan);

// ===== Traffic =====
// stops[cell]: số step dừng của đội trên mỗi ô Road (chỉ những ô có giá trị).
// Road state cho NGÀY SAU: từ stops của 2 ngày trước (ngày 2: chỉ dùng prev1).
// Dùng số nguyên: tổng >= thr * numTeams (tránh chia số thực).
inline RoadState roadStateFromTraffic(long long sumStops, int numTeams, int thrCrowded, int thrJam) {
    if (numTeams <= 0) numTeams = 1;
    if (sumStops >= (long long)thrJam * numTeams) return RoadState::JAMMED;
    if (sumStops >= (long long)thrCrowded * numTeams) return RoadState::CROWDED;
    return RoadState::CLEAR;
}

// Tính roadState cho từng ô, từ stops của tối đa 2 ngày trước.
// prev2 có thể rỗng (ngày 2: chỉ dùng prev1). Cả hai rỗng => toàn CLEAR (ngày 1).
inline std::vector<RoadState> computeRoadStates(const std::vector<int>& prev1,
                                                const std::vector<int>& prev2,
                                                int numTeams, int thrCrowded, int thrJam,
                                                int numCells) {
    std::vector<RoadState> rs(numCells, RoadState::CLEAR);
    for (int c = 0; c < numCells; ++c) {
        long long sum = 0;
        if ((int)prev1.size() == numCells) sum += prev1[c];
        if ((int)prev2.size() == numCells) sum += prev2[c];
        if (prev1.empty() && prev2.empty()) { rs[c] = RoadState::CLEAR; continue; }
        rs[c] = roadStateFromTraffic(sum, numTeams, thrCrowded, thrJam);
    }
    return rs;
}

// ===== Điểm số =====
struct Score {
    int distinctChainsTotal = 0; // tiêu chí 1
    int sumDailyDistinct = 0;    // tiêu chí 2
    long long totalPortions = 0; // tiêu chí 3

    // So sánh theo thứ tự từ điển (tiêu chí 1, 2, 3).
    bool operator<(const Score& o) const {
        if (distinctChainsTotal != o.distinctChainsTotal) return distinctChainsTotal < o.distinctChainsTotal;
        if (sumDailyDistinct != o.sumDailyDistinct) return sumDailyDistinct < o.sumDailyDistinct;
        return totalPortions < o.totalPortions;
    }
    bool operator==(const Score& o) const {
        return distinctChainsTotal == o.distinctChainsTotal
            && sumDailyDistinct == o.sumDailyDistinct
            && totalPortions == o.totalPortions;
    }
    bool betterThan(const Score& o) const { return o < *this; }
};

// Cộng dồn qua các ngày.
class ScoreTracker {
public:
    void addDay(const SimResult& res, int numChains) {
        for (int c = 0; c < numChains; ++c)
            if (res.dayChains[c]) {
                if (!matchChains_[c]) { score_.distinctChainsTotal++; matchChains_.set(c); }
                score_.sumDailyDistinct++;
            }
        score_.totalPortions += res.portions;
    }
    Score score() const { return score_; }
private:
    std::bitset<1024> matchChains_;
    Score score_;
};

} // namespace hexudon
