#pragma once
#include "types.hpp"
#include "rules.hpp"

namespace hexudon {

// ===== Các quy tắc chưa rõ trong đề =====
// TODO: điền khi có hướng dẫn cuối cùng. Simulator/Validator/Solver chỉ đọc từ đây.
// Xem RULES_ASSUMPTIONS.md để biết căn cứ và trạng thái xác nhận của từng cờ.

enum class RefillMode : uint8_t {
    BOTH_IDLE,        // patrol và refuel cùng WAIT trên cùng ô >= 1 step => nạp đầy (tức thì)
    PRESENT_AT_STEP   // cùng "ở trên" ô đó ở bất kỳ step nào (kể cả đang MOVE qua)
};

struct RuleVariant {
    // Layout lục giác: Hình 1 của đề cho thấy hàng chẵn lệch phải (even-r). Chưa xác nhận.
    HexLayout layout = HexLayout::EVEN_R;

    bool waitCostsFuel = false;               // WAIT có tốn nhiên liệu không? Đề chỉ nói tiêu hao khi di chuyển.
    // PRESENT_AT_STEP: independent spec readings agree — asahikawa's README:
    // "補給は補給車と同じセルに同じステップで居合わせることで満タン" (same cell
    // SAME STEP, moving or not) and their engine (game_sim.cpp 補給 block)
    // refuels every step of co-location. This is also why their fleets run
    // A-1 patrol reliably: drive-by refuel sweeps suffice, no idle
    // rendezvous needed. Previously BOTH_IDLE — live never falsified it
    // because our solver conservatively schedules idle meets anyway.
    RefillMode refill = RefillMode::PRESENT_AT_STEP;
    bool collectAtDayStart = true;            // VERIFIED vs live server (practice replay 2026-11-08): patrols standing on a spot at step 0 harvest immediately — 10/10 days matched exactly with dawn-collection enabled (previous false caused 1-3 missing servings/day and invalidated the park-ADJACENT EOD heuristic)
    bool trafficCountsMove = false;           // traffic tính cả step đang di chuyển trên ô đường?
    bool forcedWaitIsStop = true;             // step bị ép đợi có tính là "dừng" cho traffic không?

    // TODO: bổ sung các flag chưa rõ khác
};

} // namespace hexudon
