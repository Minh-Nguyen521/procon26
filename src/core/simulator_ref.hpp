// Bản tham chiếu NGÂY THƠ của simulateDay: mô phỏng từng step, từng agent.
// Không dùng timeline — dùng để kiểm tra chéo với simulateDay trong fuzz test.
//
// Semantics một step t (khớp mô hình timeline):
//   a) Xử lý arrival hoãn từ step t-1 (patrol hoàn tất MOVE ở step t): thu udon.
//   b) Bắt đầu action mới cho agent rảnh (validate; patrol trừ nhiên liệu NGAY).
//      Agent đang thực hiện MOVE coi như "ở" ô xuất phát trong suốt các step này.
//   c) Nạp nhiên liệu (patrol & refuel thỏa điều kiện, tại ô hiện tại).
//   d) Tính stops (traffic).
//   e) Tick cuối step: rem--; hoàn tất MOVE thì đặt ô mới, hoãn arrival sang step t+1.
// Sau vòng lặp: xử lý arrival cuối (move kết thúc đúng ở step S).
#pragma once
#include "simulator.hpp"
#include "hexgrid.hpp"
#include <vector>
#include <algorithm>
#include <cstdlib>

namespace hexudon {

struct SimResultRef {
    bool ok = false;
    SimError errorCode = SimError::OK;
    int badAgent = -1, badActionIdx = -1;
    std::vector<AgentState> endStates;
    std::vector<HarvestEntry> harvest;
    std::vector<int> stops;
    int portions = 0;
    std::bitset<1024> dayChains;
};

inline SimResultRef simulateDayRef(const GameMap& map, const HexGrid& grid,
                                    const RuleVariant& rules, const Config& cfg,
                                    const DayInfo& day,
                                    const std::vector<AgentState>& start,
                                    const DayPlan& plan) {
    SimResultRef res;
    res.ok = false;
    res.stops.assign(map.N, 0);
    if ((int)plan.perAgent.size() != (int)start.size()) {
        res.errorCode = SimError::BAD_ACTION_COUNT;
        return res;
    }
    int A = (int)start.size();
    std::vector<int> fuel(A), cell(A);
    std::vector<int> ai(A, 0), rem(A, 0), mv(A, -1);
    std::vector<int> moveSpan(A, 0); // full step count of the in-flight move
    std::vector<char> arrivedPending(A, 0); // MOVE hoàn tất ở cuối step trước

    for (int a = 0; a < A; ++a) { fuel[a] = start[a].fuel; cell[a] = start[a].cell; }

    // REGENERATION MODEL — same as simulator_impl.cpp (h2h 087d9b9a: server
    // regenerates spot stock after a time cooldown; static maxStock caps and
    // per-agent dedup were both wrong).
    const int REGEN_STEPS = []() {
        const char* e = getenv("REGEN_STEPS");
        return e ? std::max(1, atoi(e)) : 60;
    }();
    const bool STACK_HARVEST = []() {
        const char* e = getenv("STACK_HARVEST");
        return e && atoi(e) == 1;
    }();
    std::vector<int> spotLastTaken(map.spots.size(), -REGEN_STEPS * 4);
    std::vector<int> spotStock(map.spots.size());
    std::vector<int> spotDrainStep(map.spots.size(), -(1 << 28));
    for (int i = 0; i < (int)map.spots.size(); ++i) spotStock[i] = map.spots[i].maxStock;
    std::vector<int> spotAtCell(map.N, -1);
    for (int i = 0; i < (int)map.spots.size(); ++i) spotAtCell[map.spots[i].cell] = i;

    auto stockTake = [&](int si, int step) {
        if (STACK_HARVEST) {
            int cap = map.spots[si].maxStock;
            int period = std::max(1, REGEN_STEPS / std::max(1, cap));
            spotStock[si] = std::min(cap, spotStock[si] + (step - spotDrainStep[si]) / period);
            spotDrainStep[si] = step;
            if (spotStock[si] <= 0) return false;
            spotStock[si]--;
            return true;
        }
        if (step - spotLastTaken[si] < REGEN_STEPS) return false;
        spotLastTaken[si] = step;
        return true;
    };

    auto isPatrol = [&](int a) { return start[a].type == AgentType::PATROL; };
    auto isMoving = [&](int a) { return rem[a] > 0 && mv[a] >= 0; };

    // Xử lý arrival của patrol ở step t (theo thứ tự agent).
    auto processArrivals = [&](int t) {
        for (int a = 0; a < A; ++a) {
            if (!arrivedPending[a]) continue;
            arrivedPending[a] = 0;
            if (!isPatrol(a)) continue;
            int si = spotAtCell[cell[a]];
            if (si < 0 || !stockTake(si, t)) continue;
            res.harvest.push_back({a, si, t});
            res.dayChains.set(map.spots[si].chain);
            res.portions++;
        }
    };

    if (rules.collectAtDayStart) {
        for (int a = 0; a < A; ++a) {
            if (!isPatrol(a)) continue;
            int si = spotAtCell[cell[a]];
            if (si >= 0 && stockTake(si, 0)) {
                res.harvest.push_back({a, si, 0});
                res.dayChains.set(map.spots[si].chain);
                res.portions++;
            }
        }
    }

    for (int t = 0; t < day.steps; ++t) {
        // a) Arrival hoãn từ step t-1.
        processArrivals(t);
        // b) Bắt đầu action mới (validate + trừ nhiên liệu).
        for (int a = 0; a < A; ++a) {
            if (rem[a] != 0) continue;
            if (ai[a] >= (int)plan.perAgent[a].size()) continue;
            const auto& act = plan.perAgent[a][ai[a]];
            if (act.kind == Action::WAIT) {
                if (act.k < 1) { res.errorCode = SimError::ZERO_WAIT; res.badAgent = a; res.badActionIdx = ai[a]; return res; }
                if (t + act.k > day.steps) { res.errorCode = SimError::NOT_ENOUGH_STEPS; res.badAgent = a; res.badActionIdx = ai[a]; return res; }
                rem[a] = act.k; mv[a] = -1;
            } else {
                int v = act.target;
                if (v < 0 || v >= map.N || !map.passable(v)) { res.errorCode = SimError::BAD_TARGET_POND; res.badAgent = a; res.badActionIdx = ai[a]; return res; }
                bool adj = false;
                for (int d = 0; d < HexGrid::NUM_DIRS; ++d) if (grid.neighbor(cell[a], d) == v) adj = true;
                if (!adj) { res.errorCode = SimError::BAD_TARGET_ADJ; res.badAgent = a; res.badActionIdx = ai[a]; return res; }
                auto [cs, cf] = grid.cost(cell[a], day.roadState[cell[a]]);
                if (t + cs > day.steps) { res.errorCode = SimError::NOT_ENOUGH_STEPS; res.badAgent = a; res.badActionIdx = ai[a]; return res; }
                if (isPatrol(a) && fuel[a] < cf) { res.errorCode = SimError::NOT_ENOUGH_FUEL; res.badAgent = a; res.badActionIdx = ai[a]; return res; }
                if (isPatrol(a)) fuel[a] -= cf;
                rem[a] = cs; mv[a] = v; moveSpan[a] = cs;
            }
        }
        // c) Nạp nhiên liệu.
        for (int a = 0; a < A; ++a) {
            if (!isPatrol(a)) continue;
            for (int r = 0; r < A; ++r) {
                if (start[r].type != AgentType::REFUEL) continue;
                if (cell[a] != cell[r]) continue;
                if (rules.refill == RefillMode::BOTH_IDLE) {
                    if (!isMoving(a) && !isMoving(r)) { fuel[a] = cfg.F_max; break; }
                } else if (rules.refill == RefillMode::PATROL_IDLE) {
                    // refill probe 2026-11-25: standing patrol receives;
                    // moving tanker may serve. A moving patrol gets NOTHING
                    // mid-move — EXCEPT the DEPARTURE step of its move
                    // (cfg_24 chain-forensics 2026-11-27): the patrol still
                    // occupies the departure cell the step the move begins,
                    // and the server grants that refill BEFORE the move's
                    // fuel is charged. (b) already charged the cost, so
                    // reimburse it: fuel = F_max + cost_in_flight keeps the
                    // same post-charge state the server reaches.
                    bool justDeparted = isMoving(a) && rem[a] == moveSpan[a];
                    if (!isMoving(a) || justDeparted) {
                        int bonus = 0;
                        if (justDeparted)
                            bonus = grid.cost(cell[a], day.roadState[cell[a]]).second;
                        fuel[a] = cfg.F_max + bonus; break;
                    }
                } else {
                    fuel[a] = cfg.F_max; break;
                }
            }
        }
        // d) Stops (chỉ ô Road).
        for (int a = 0; a < A; ++a) {
            if (map.terrain[cell[a]] != Terrain::ROAD) continue;
            if (isMoving(a)) {
                if (rules.trafficCountsMove) res.stops[cell[a]]++;
            } else if (rem[a] > 0) {
                res.stops[cell[a]]++; // đang WAIT chủ động
            } else if (ai[a] >= (int)plan.perAgent[a].size()) {
                if (rules.forcedWaitIsStop) res.stops[cell[a]]++; // forced wait
            }
            // rem==0 && còn action: không thể xảy ra (bước b đã bắt đầu).
        }
        // e) Tick cuối step.
        for (int a = 0; a < A; ++a) {
            if (rem[a] <= 0) continue;
            rem[a]--;
            if (rem[a] == 0) {
                if (mv[a] >= 0) { cell[a] = mv[a]; arrivedPending[a] = 1; }
                ai[a]++;
                mv[a] = -1;
            }
        }
    }
    // Arrival cuối: MOVE kết thúc đúng ở step S.
    processArrivals(day.steps);

    res.endStates.resize(A);
    for (int a = 0; a < A; ++a) res.endStates[a] = {cell[a], fuel[a], start[a].type};
    res.ok = true;
    return res;
}

} // namespace hexudon
