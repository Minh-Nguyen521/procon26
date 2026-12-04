#include "simulator.hpp"
#include <algorithm>
#include <cstdio>
#include <climits>
#include <cstdlib>

namespace hexudon {

const char* describeError(SimError e) {
    switch (e) {
        case SimError::OK: return "OK";
        case SimError::BAD_ACTION_COUNT: return "BAD_ACTION_COUNT";
        case SimError::BAD_TARGET_POND: return "BAD_TARGET_POND";
        case SimError::BAD_TARGET_ADJ: return "BAD_TARGET_ADJ";
        case SimError::NOT_ENOUGH_STEPS: return "NOT_ENOUGH_STEPS";
        case SimError::NOT_ENOUGH_FUEL: return "NOT_ENOUGH_FUEL";
        case SimError::ZERO_WAIT: return "ZERO_WAIT";
        case SimError::REFUEL_HAS_FUEL: return "REFUEL_HAS_FUEL";
        case SimError::DEAD_STUCK: return "DEAD_STUCK";
    }
    return "UNKNOWN";
}

// Thứ tự xử lý trong một ngày:
//   1. Xây timeline từng agent + validate cú pháp (kề, Ao, đủ step, WAIT >= 1).
//      Patrol CHƯA trừ nhiên liệu ở bước này.
//   2. Tính các thời điểm nạp nhiên liệu của patrol (dựa vào timeline của refuel).
//   3. Mô phỏng nhiên liệu patrol theo thứ tự thời gian: tại mỗi MOVE bắt đầu ở
//      thời điểm t, nếu có lần nạp nào TRƯỚC t thì nhiên liệu = F_max trước khi
//      trừ chi phí của lệnh (trừ nhiên liệu NGAY lúc nhận lệnh, rồi mới nạp).
//      Validate NOT_ENOUGH_FUEL ở đây.
//   4. Thu udon, tính stops, tổng hợp trạng thái cuối ngày.
SimResult simulateDay(const GameMap& map, const HexGrid& grid, const RuleVariant& rules,
                       const Config& cfg, const DayInfo& day,
                       const std::vector<AgentState>& start, const DayPlan& plan) {
    SimResult res;
    res.ok = false;
    int A = (int)start.size();
    res.endStates.resize(A);
    res.timelines.resize(A);
    res.stops.assign(map.N, 0);

    if ((int)plan.perAgent.size() != A) {
        res.errorCode = SimError::BAD_ACTION_COUNT;
        return res;
    }

    // --- Bước 1: timeline + validate cú pháp ---
    // Thu thập lỗi nhưng không return ngay: chọn lỗi có thời điểm bắt đầu
    // sớm nhất (agent nhỏ hơn thắng khi cùng thời điểm) — khớp thứ tự duyệt
    // step-major của bản tham chiếu.
    int errTime = INT_MAX, errAgent = -1, errIdx = -1;
    SimError errCode = SimError::OK;
    auto reportErr = [&](int t, int a, int idx, SimError code) {
        if (t < errTime || (t == errTime && a < errAgent)) {
            errTime = t; errAgent = a; errIdx = idx; errCode = code;
        }
    };
    for (int a = 0; a < A; ++a) {
        int cur = start[a].cell;
        int t = 0;
        for (size_t ai = 0; ai < plan.perAgent[a].size(); ++ai) {
            // Action chỉ bắt đầu nếu còn thời gian trong ngày; các action sau
            // khi ngày đã hết (t >= steps) bị bỏ qua, không được validate.
            if (t >= day.steps) break;
            const auto& act = plan.perAgent[a][ai];
            if (act.kind == Action::WAIT) {
                if (act.k < 1) { reportErr(t, a, (int)ai, SimError::ZERO_WAIT); break; }
                if (t + act.k > day.steps) { reportErr(t, a, (int)ai, SimError::NOT_ENOUGH_STEPS); break; }
                res.timelines[a].push_back({t, t + act.k, cur, false, true, false, -1, (int)ai});
                t += act.k;
            } else { // MOVE
                int v = act.target;
                if (v < 0 || v >= map.N || !map.passable(v)) { reportErr(t, a, (int)ai, SimError::BAD_TARGET_POND); break; }
                bool adj = false;
                for (int d = 0; d < HexGrid::NUM_DIRS; ++d)
                    if (grid.neighbor(cur, d) == v) adj = true;
                if (!adj) { reportErr(t, a, (int)ai, SimError::BAD_TARGET_ADJ); break; }
                auto [csteps, cfuel] = grid.cost(cur, day.roadState[cur]);
                if (t + csteps > day.steps) { reportErr(t, a, (int)ai, SimError::NOT_ENOUGH_STEPS); break; }
                res.timelines[a].push_back({t, t + csteps, cur, true, false, false, v, (int)ai});
                t += csteps;
                cur = v;
            }
        }
        if (t < day.steps)
            res.timelines[a].push_back({t, day.steps, cur, false, false, true, -1, (int)plan.perAgent[a].size()});
        res.endStates[a] = {cur, start[a].fuel, start[a].type};
    }

    // --- Bước 2: tính thời điểm nạp nhiên liệu cho từng patrol ---
    // Nạp xảy ra ở thời điểm BẮT ĐẦU của đoạn giao giữa patrol và refuel trên cùng ô.
    // BOTH_IDLE: cả hai không đang MOVE. PRESENT_AT_STEP: bất kỳ giao nào.
    std::vector<std::vector<int>> refillTimes(A); // các thời điểm nạp, tăng dần
    for (int a = 0; a < A; ++a) {
        if (start[a].type != AgentType::PATROL) continue;
        for (const auto& seg : res.timelines[a]) {
            for (int r = 0; r < A; ++r) {
                if (start[r].type != AgentType::REFUEL) continue;
                for (const auto& rs : res.timelines[r]) {
                    if (rs.cell != seg.cell) continue;
                    if (rules.refill == RefillMode::BOTH_IDLE && (seg.moving || rs.moving)) continue;
                    // PATROL_IDLE (refill probe 2026-11-25): only a STANDING
                    // patrol receives; the tanker may be moving through.
                    // cfg_24 chain-forensics 2026-11-27 (10/10-day dawn-fuel
                    // sync vs the local server): a patrol's MOVE DEPARTURE
                    // step still grants a refill — the patrol occupies the
                    // departure cell at step seg.t0 (empirical: day5 a5 was
                    // refilled exactly at its departure step 17; every other
                    // model missed the server's dawn fuel). Move-INTERIOR
                    // steps (t0, t1) grant nothing.
                    if (rules.refill == RefillMode::PATROL_IDLE && seg.moving) {
                        if (rs.t0 <= seg.t0 && rs.t1 > seg.t0)
                            refillTimes[a].push_back(-(seg.t0 + 1));
                        continue;
                    }
                    int t0 = std::max(seg.t0, rs.t0);
                    int t1 = std::min(seg.t1, rs.t1);
                    if (t1 <= t0) continue;
                    refillTimes[a].push_back(t0);
                }
            }
        }
        // Sort by DECODED step: negative entries encode PRE-CHARGE departure
        // refills (time = -(x+1)); a raw sort would place them before smaller
        // positive times and strand later refill applications (edgecases
        // stress caught this as spurious NOT_ENOUGH_FUEL).
        std::sort(refillTimes[a].begin(), refillTimes[a].end(),
                  [](int x, int y) {
                      int tx = x < 0 ? -(x + 1) : x;
                      int ty = y < 0 ? -(y + 1) : y;
                      if (tx != ty) return tx < ty;
                      return x < y;
                  });
    }

    // --- Bước 3: mô phỏng nhiên liệu patrol theo thời gian ---
    // Tại mỗi MOVE bắt đầu ở t: nếu lần nạp gần nhất trước t tồn tại => fuel = F_max,
    // rồi trừ chi phí lệnh (trừ lúc nhận lệnh, rồi mới nạp lần sau).
    for (int a = 0; a < A; ++a) {
        if (start[a].type != AgentType::PATROL) continue;
        int fuel = start[a].fuel;
        size_t ri = 0; // con trỏ trong refillTimes[a]
        const auto& rt = refillTimes[a];
        for (const auto& seg : res.timelines[a]) {
            // Áp các lần nạp TRƯỚC thời điểm bắt đầu segment. Nạp xảy ra ở
            // step t được áp dụng sau khi trừ nhiên liệu của lệnh bắt đầu
            // ở step t (nạp 'thường'). Riêng nạp DEPARTURE-STEP của chính
            // segment MOVE này (mã hóa âm trong refillTimes) áp TRƯỚC khi
            // trừ chi phí — đúng ngữ nghĩa server (cfg_24 forensics:
            // patrol đứng ở ô xuất phát đúng step khởi hành, được nạp trước
            // khi trừ fuel của chính lệnh đó).
            while (ri < rt.size()) {
                int x = rt[ri];
                bool preCharge = x < 0;
                int tx = preCharge ? -(x + 1) : x;
                if (tx > seg.t0) break;
                if (tx == seg.t0 && !preCharge && seg.moving) break;
                fuel = cfg.F_max; ++ri;
            }
            if (!seg.moving) continue;
            int cfuel = grid.cost(seg.cell, day.roadState[seg.cell]).second;
            if (fuel < cfuel) {
                reportErr(seg.t0, a, seg.actIdx, SimError::NOT_ENOUGH_FUEL);
                break;
            }
            fuel -= cfuel;
        }
    }
    if (errCode != SimError::OK) {
        if (getenv("SIM_DEBUG") && errCode == SimError::NOT_ENOUGH_FUEL) {
            int ea = errAgent;
            fprintf(stderr, "[SIM_DEBUG] NOT_ENOUGH_FUEL agent=%d at t=%d actIdx=%d\n", ea, res.timelines[ea][0].t0, errIdx);
            fprintf(stderr, "  patrol %d timeline:", ea);
            for (auto& s : res.timelines[ea])
                fprintf(stderr, " [%d,%d)c%d%s", s.t0, s.t1, s.cell, s.moving ? "M" : (s.waiting ? "I" : "W"));
            fprintf(stderr, "\n  refills:");
            for (int x : refillTimes[ea]) fprintf(stderr, " %d", x);
            fprintf(stderr, "\n");
            for (int r = 0; r < A; ++r) {
                if (start[r].type != AgentType::REFUEL) continue;
                fprintf(stderr, "  refueler %d (start c%d) timeline:", r, start[r].cell);
                for (auto& s : res.timelines[r])
                    fprintf(stderr, " [%d,%d)c%d%s", s.t0, s.t1, s.cell, s.moving ? "M" : (s.waiting ? "I" : "W"));
                fprintf(stderr, "\n");
            }
        }
        res.errorCode = errCode; res.badAgent = errAgent; res.badActionIdx = errIdx;
        return res;
    }
    // Ghi lại fuel cuối ngày (chỉ khi không có lỗi).
    for (int a = 0; a < A; ++a) {
        if (start[a].type != AgentType::PATROL) continue;
        int fuel = start[a].fuel;
        size_t ri = 0;
        const auto& rt = refillTimes[a];
        for (const auto& seg : res.timelines[a]) {
            while (ri < rt.size()) {
                int x = rt[ri];
                bool preCharge = x < 0;
                int tx = preCharge ? -(x + 1) : x;
                if (tx > seg.t0) break;
                if (tx == seg.t0 && !preCharge && seg.moving) break;
                fuel = cfg.F_max; ++ri;
            }
            if (!seg.moving) continue;
            fuel -= grid.cost(seg.cell, day.roadState[seg.cell]).second;
        }
        while (ri < rt.size()) { fuel = cfg.F_max; ++ri; }
        res.endStates[a].fuel = fuel;
    }

    // --- Bước 4: thu udon ---
    // REGENERATION MODEL (h2h 087d9b9a forensics, 3-agent deep research):
    // the server does NOT keep a static 30x4=120 pool per day — combined
    // ours+P37 servings hit 137/128 > 120, and revisit-yield data shows a
    // TIME COOLDOWN: revisit <=50 steps after last pickup yields only
    // ~33-38%, >=100 steps yields ~80%, first visit ~84%. Model: each spot
    // dispenses 1 unit then regenerates after REGEN_STEPS — a 222-step day
    // then affords ~4.4 units/spot ≈ the observed 137/120 overshoot.
    // The old maxStock-cap (both static-cap and yesterday's ungated
    // re-harvest) is replaced by this cooldown accounting.
    const int REGEN_STEPS = []() {
        // REGEN_STEPS env: paired-A/B knob for the cooldown length. Replay
        // mining (de0d6219) suggests the true server cooldown is well under
        // 60 steps; sweep offline before lowering the default.
        const char* e = getenv("REGEN_STEPS");
        return e ? std::max(1, atoi(e)) : 60;
    }();
    // STACK_HARVEST (de0d6219 replay forensics): the server CREDITS multiple
    // agents picking the same spot at the same step (day7 step1: 5 agents on
    // spot 638 -> 5 servings), and a drained spot is FULL again at the next
    // day boundary. Both contradict the binary 1-unit cooldown model. The
    // stock-counter model: stock starts at maxStock, each pickup drains 1,
    // stock regrows linearly at rate maxStock/(REGEN_STEPS) slots until cap
    // — but rather than a smooth rate, grant +1 slot every
    // REGEN_STEPS/maxStock steps (discrete quantum, matches short-gap
    // re-availabilities observed at 1-3 steps on cap-5 spots).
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
    // STACK_HARVEST model: stock counter per spot; drains 1 per pickup (any
    // number of agents per step, unlike the binary cooldown); regrows +1
    // slot every period = REGEN_STEPS/maxStock steps elapsed since the last
    // drain, capped at maxStock.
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

    // collectAtDayStart: patrol đứng sẵn trên spot ở step 0 => thu.
    if (rules.collectAtDayStart) {
        for (int a = 0; a < A; ++a) {
            if (start[a].type != AgentType::PATROL) continue;
            int si = spotAtCell[start[a].cell];
            if (si >= 0) {
                if (!stockTake(si, 0)) continue;
                res.harvest.push_back({a, si, 0});
                res.dayChains.set(map.spots[si].chain);
                res.portions++;
            }
        }
    }

    // Patrol thu khi hoàn tất MOVE vào ô có spot. Gom arrivals, sắp (step, agent).
    struct Arrival { int step, agent, spot; };
    std::vector<Arrival> arrivals;
    for (int a = 0; a < A; ++a) {
        if (start[a].type != AgentType::PATROL) continue;
        for (const auto& seg : res.timelines[a]) {
            if (!seg.moving) continue;
            int si = spotAtCell[seg.dstCell];
            if (si < 0) continue; // không phải spot
            // re-harvest governed by the per-spot REGEN cooldown below, not
            // by a per-agent once-per-day gate (server allows same patrol to
            // re-collect a spot once it has regenerated).
            arrivals.push_back({seg.t1, a, si});
        }
    }
    std::sort(arrivals.begin(), arrivals.end(), [](const Arrival& x, const Arrival& y) {
        if (x.step != y.step) return x.step < y.step;
        return x.agent < y.agent;
    });
    for (const auto& arv : arrivals) {
        if (!stockTake(arv.spot, arv.step)) continue; // chưa hồi/hết stock
        res.harvest.push_back({arv.agent, arv.spot, arv.step});
        res.dayChains.set(map.spots[arv.spot].chain);
        res.portions++;
    }

    // --- Bước 5: tính stops (chỉ ô Road) ---
    for (int a = 0; a < A; ++a) {
        for (const auto& seg : res.timelines[a]) {
            if (map.terrain[seg.cell] != Terrain::ROAD) continue;
            if (seg.moving) {
                if (rules.trafficCountsMove) res.stops[seg.cell] += (seg.t1 - seg.t0);
            } else if (seg.waiting) {
                res.stops[seg.cell] += (seg.t1 - seg.t0);
            } else if (seg.forced && rules.forcedWaitIsStop) {
                res.stops[seg.cell] += (seg.t1 - seg.t0);
            }
        }
    }

    res.ok = true;
    return res;
}

} // namespace hexudon
