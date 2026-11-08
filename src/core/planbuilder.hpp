#pragma once
#include "simulator.hpp"
#include "dijkstra.hpp"

namespace hexudon {

// Helper: dựng Action từ đường đi (danh sách cell liên tiếp).
inline std::vector<Action> actionsFromPath(const std::vector<int>& path,
                                           const std::vector<Action>* suffix = nullptr) {
    std::vector<Action> out;
    for (size_t i = 1; i < path.size(); ++i)
        out.push_back({Action::MOVE, path[i], 0});
    if (suffix) out.insert(out.end(), suffix->begin(), suffix->end());
    return out;
}

// Helper: kế hoạch an toàn — mọi agent WAIT trọn ngày (hoặc không action gì, forced wait).
inline DayPlan safePlan(int numAgents) {
    DayPlan p;
    p.perAgent.resize(numAgents);
    return p;
}

} // namespace hexudon
