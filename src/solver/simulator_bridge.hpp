// simulator_bridge.hpp — Zero-overhead adapter binding the solver to the
// existing hexudon simulator. No virtual dispatch: compile-time concept + CRTP.
#pragma once
#include "../core/simulator.hpp"
#include "../core/hexgrid.hpp"
#include <vector>
#include <concepts>

namespace hexudon {

// Any type that can play the role of the underlying simulator.
template<typename T>
concept SimulatorLike = requires(
    const T& c, T& m,
    const GameMap& map, const HexGrid& grid, const RuleVariant& rules,
    const Config& cfg, const DayInfo& day,
    const std::vector<AgentState>& start, const DayPlan& plan) {
    { m.simulate(map, grid, rules, cfg, day, start, plan) } -> std::same_as<SimResult>;
};

// Reference implementation of the concept: wraps simulateDay() directly.
struct CoreSimulator {
    inline SimResult simulate(const GameMap& map, const HexGrid& grid,
                              const RuleVariant& rules, const Config& cfg,
                              const DayInfo& day,
                              const std::vector<AgentState>& start,
                              const DayPlan& plan) const {
        return simulateDay(map, grid, rules, cfg, day, start, plan);
    }
};
static_assert(SimulatorLike<CoreSimulator>);

// Evaluation result consumed by the solvers (flattened view of SimResult).
struct EvalResult {
    bool valid = false;
    SimError error = SimError::OK;
    int portions = 0;
    long long roadStopPenalty = 0;   // sum of stops[] (weighted by config later)
    std::bitset<1024> dayChains{};
    std::vector<AgentState> endStates;
    std::vector<HarvestEntry> harvest;
    std::vector<int> stops;
};

// Static polymorphic adapter. T = concrete simulator implementing SimulatorLike.
template<SimulatorLike T = CoreSimulator>
struct SimulatorAdapter {
    const GameMap* map = nullptr;
    const HexGrid* grid = nullptr;
    const RuleVariant* rules = nullptr;
    const Config* cfg = nullptr;
    T sim{};

    void bind(const GameMap& m, const HexGrid& g, const RuleVariant& r, const Config& c) {
        map = &m; grid = &g; rules = &r; cfg = &c;
    }

    // Full-day evaluation hook.
    [[gnu::always_inline]] inline EvalResult evaluate(const DayInfo& day,
                                                      const std::vector<AgentState>& start,
                                                      const DayPlan& plan) const {
        EvalResult ev;
        SimResult r = sim.simulate(*map, *grid, *rules, *cfg, day, start, plan);
        ev.valid = r.ok;
        ev.error = r.errorCode;
        if (!r.ok) return ev;
        ev.portions = r.portions;
        ev.dayChains = r.dayChains;
        ev.endStates = std::move(r.endStates);
        ev.harvest = std::move(r.harvest);
        ev.stops = std::move(r.stops);
        for (int s : ev.stops) ev.roadStopPenalty += s;
        return ev;
    }

    // ---- Read-only state queries over a plan prefix (cheap, non-simulating) ----
    inline int getRemainingSteps(const DayInfo& day, int usedSteps) const {
        return day.steps - usedSteps;
    }
};

} // namespace hexudon
