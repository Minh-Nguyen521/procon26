#pragma once
#include <cstdint>
#include <vector>

namespace hexudon {

enum class Terrain : uint8_t { PLAIN = 0, MOUNTAIN = 1, POND = 2, ROAD = 3 };

enum class RoadState : uint8_t {
    CLEAR = 0,    // Thông thoáng: 1 step
    CROWDED = 1, // Đông đúc:    2 step
    JAMMED = 2,  // Ùn tắc:      4 step
};

enum class AgentType : uint8_t { PATROL = 0, REFUEL = 1 };

// Nguồn DUY NHẤT về layout lục giác (odd-r / even-r). RuleVariant::layout dùng enum này.
enum class HexLayout : uint8_t { ODD_R = 0, EVEN_R = 1 };

// Bảng chi phí đi TỪ ô có địa hình t, theo (step, fuel).
// Chi phí gắn với ô xuất phát => đồ thị có hướng.
constexpr int TERRAIN_STEPS[4]  = {2, 3, 0, 0}; // Plain, Mountain, Pond(n/a), Road(tùy state)
constexpr int TERRAIN_FUEL[4]   = {1, 2, 0, 0};
constexpr int ROAD_STEPS[3]     = {1, 2, 4};    // theo RoadState
constexpr int ROAD_FUEL         = 2;

struct Spot {
    int cell;
    int chain;     // id chuỗi nhượng quyền (0-based)
    int maxStock;  // trong [1, số agent]
};

struct AgentStart {
    int cell;
    // type được chọn sau; đây chỉ là vị trí ban đầu.
};

struct GameMap {
    int H = 0, W = 0, N = 0;              // N = H*W
    std::vector<Terrain> terrain;         // [N]
    std::vector<Spot> spots;              // danh sách spot
    int numChains = 0;                    // số chuỗi nhượng quyền
    std::vector<int> agentStartCells;     // vị trí ban đầu
    // OPTIONAL carried fuels per agent (H2H bug #6): the stdio bridge sends
    // real overnight fuel (official format does NOT reset). Empty = assume
    // F_max (solo live / bench behavior unchanged).
    std::vector<int> agentStartFuels;
    // OPTIONAL match fuelLimit from stdin (audit D2): parsed right after the
    // FUELS line. -1 = absent (back-compat: caller keeps Config default).
    int fuelLimit = -1;

    int row(int cell) const { return cell / W; }
    int col(int cell) const { return cell % W; }
    bool inBounds(int r, int c) const { return r >= 0 && r < H && c >= 0 && c < W; }
    bool passable(int cell) const { return terrain[cell] != Terrain::POND; }
};

struct AgentState {
    int cell;
    int fuel;       // patrol: [0, F_max]; refuel: không dùng
    AgentType type;
};

// ===== Hành động trong một ngày =====
struct Action {
    enum Kind : uint8_t { MOVE = 0, WAIT = 1 };
    Kind kind;
    int target;   // MOVE: ô đích (phải kề ô hiện tại, không phải Ao)
    int k;        // WAIT: số step (>= 1). MOVE: bỏ qua (k = cost steps khi thực hiện)
};

struct DayPlan {
    std::vector<std::vector<Action>> perAgent;
};

// Thông tin một ngày: số step và trạng thái đường (server cung cấp đầu ngày).
struct DayInfo {
    int steps = 0;                  // S_d
    std::vector<RoadState> roadState; // [N]
    // Opponent road-idle forecast for THIS day (replay of finished days):
    // expected #idle steps opponents stand on each road cell. Routing layers
    // (greedy gain, emitPath) fold these into virtual costs so routes dodge
    // cells predicted to flip CROWDED/JAMMED today.
    const int* forecastOppIdle = nullptr;
    int jamThresholdForecast = 2;
    // Cross-day context (set by rest_main; -1/0 = unknown). Greedy last-day
    // MEET policy: on the final day a MEET not followed by more work is
    // pure waste — the patrol stands waiting for a refill it never spends.
    int dayIndex = -1;
    int numDays = 0;
};

// ===== Timeline của một tác nhân trong ngày =====
// Segment: tác nhân "ở" ô cell trong khoảng step [t0, t1) (t1 không gồm).
// Move bắt đầu tại t0: tác nhân vẫn ở ô xuất phát suốt [t0, t0+c), ở ô đích từ t0+c.
struct Seg {
    int t0, t1;   // [t0, t1)
    int cell;
    bool moving;   // true: đang thực hiện MOVE (tác nhân coi như ở ô xuất phát)
    bool waiting;  // true: đứng yên do WAIT chủ động
    bool forced;   // true: đợi bị buộc (hết bước cuối ngày)
    int dstCell;   // ô đích nếu moving, ngược lại -1
    int actIdx;    // index action gốc trong plan (để báo lỗi nhiên liệu)
};

struct HarvestEntry {
    int agent;  // index tác nhân patrol
    int spot;   // index spot trong map.spots
    int step;   // step hoàn tất MOVE vào ô spot
    bool operator==(const HarvestEntry& o) const { return agent == o.agent && spot == o.spot && step == o.step; }
};

} // namespace hexudon

