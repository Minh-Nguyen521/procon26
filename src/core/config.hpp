#pragma once
#include "types.hpp"

namespace hexudon {

// ===== Cấu hình các tham số chưa biết =====
// TODO: điền khi có hướng dẫn cuối cùng. Xem RULES_ASSUMPTIONS.md.

struct Config {
    // Nhiên liệu tối đa của mỗi xe tuần tra (patrol), chung cho mọi đội.
    int F_max = 50; // TODO: giá trị thật

    // Ngưỡng traffic của đường: thông thoáng < crowdedThreshold <= đông đúc < jammedThreshold <= ùn tắc.
    int crowdedThreshold = 10; // TODO: giá trị thật
    int jammedThreshold   = 30; // TODO: giá trị thật

    // Số đội trong trận (để tính traffic = tổng stops / numTeams).
    int numTeams = 10; // TODO: giá trị thật

    // Số agent tối thiểu/tối đa (3..8 theo đề).
    int minAgents = 3;
    int maxAgents = 8;

    // Trọng số heuristic (đặt một chỗ để dễ chỉnh).
    int wNewChainMatch   = 1000; // chuỗi mới trong trận
    int wNewChainDay     = 100;  // chuỗi mới trong ngày
    int wUdonPart        = 1;    // số phần thu
    int wPenaltyFuelRisk = 50;   // phạt nguy cơ hết nhiên liệu
    int wPenaltyRoadWait = 5;    // phạt mỗi step dừng trên ô đường
};

} // namespace hexudon

