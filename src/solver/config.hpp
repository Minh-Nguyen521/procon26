// config.hpp (solver) — SolverTuning + SolverConfig loaded from config.json.
#pragma once
#include "solvers.hpp"
#include "../core/config.hpp"
#include "../core/rules.hpp"

namespace hexudon {

struct SolverConfig {
    // Terrain / unknown-rule knobs mirror core Config; solver-specific knobs here.
    long long dailyBudgetMs = 2000;
    long long roleAssignmentLimitMs = 500;
    long long safetyBufferMs = 150;
    HexLayout offsetType = HexLayout::EVEN_R;
    enum class IoMode : uint8_t { STDIO = 0, REST_HTTP = 1 };
    IoMode ioMode = IoMode::STDIO;

    // Pipeline fractions (% of remaining budget).
    int greedyFractionPct = 2;
    int beamFractionPct = 30;

    // Beam search.
    int beamWidth = 64;
    int beamBranch = 6;

    // Simulated annealing.
    double saStartTemp = 800.0;
    double saEndTemp = 5.0;

    // Energy weights (lexicographic objective proxies).
    long long wChain = 1'000'000;
    long long wDailyChain = 100'000;
    long long wUdon = 1'000;
    long long wRoadStops = 10;

    // Refueling heuristic.
    int fuelReserveMargin = 4;

    // Multi-day energy shaping (relative to wChain = lexicographic scale).
    // fuelPenalty: measured on 7 official 本選 problems (F_max=40, 5 days):
    // FP=200 gave best portions AND dailyTypes (e.g. 34/31 vs 26/19 at FP=10
    // on 1回戦_第1). With tight F_max the tanks rarely refill between days, so
    // conserving fuel keeps late days alive; FP=500+ starts trading portions
    // away. Keep 200 while F_max is small; revisit for F_max >= 100.
    long long fuelPenalty = 200;
    long long positionBonus = 0;   // reward ending near stocked spots
    long long wRoadJamRisk = 200;  // self-jam escalation penalty per threshold band
    int busyThresholdHint = 3;      // server busyThreshold (corrected at runtime from board)
    int saRestartCount = 3;         // portfolio multi-restart for stage 3 (SA)
    EnergyWeights energyWeights() const {
        return {wChain, wDailyChain, wUdon, wRoadStops, wRoadJamRisk, busyThresholdHint};
    }
    SolverTuning tuning() const {
        SolverTuning t;
        t.dailyBudgetMs = dailyBudgetMs;
        t.roleAssignmentLimitMs = roleAssignmentLimitMs;
        t.safetyBufferMs = safetyBufferMs;
        t.greedyFractionPct = greedyFractionPct;
        t.beamFractionPct = beamFractionPct;
        t.beamWidth = beamWidth;
        t.beamBranch = beamBranch;
        t.saStartTemp = saStartTemp;
        t.saEndTemp = saEndTemp;
        t.fuelReserveMargin = fuelReserveMargin;
        return t;
    }
};

// Minimal hand-rolled JSON reader (no external deps): flat key/value lookup.
// Sufficient for the flat config.json schema.
class JsonView {
public:
    explicit JsonView(std::string text) : text_(std::move(text)) {}
    bool get(const std::string& key, long long& out) const {
        size_t p = text_.find("\"" + key + "\"");
        if (p == std::string::npos) return false;
        p = text_.find(':', p);
        if (p == std::string::npos) return false;
        ++p;
        while (p < text_.size() && isspace((unsigned char)text_[p])) ++p;
        out = strtoll(text_.c_str() + p, nullptr, 10);
        return true;
    }
    bool get(const std::string& key, double& out) const {
        size_t p = text_.find("\"" + key + "\"");
        if (p == std::string::npos) return false;
        p = text_.find(':', p);
        if (p == std::string::npos) return false;
        ++p;
        while (p < text_.size() && isspace((unsigned char)text_[p])) ++p;
        out = strtod(text_.c_str() + p, nullptr);
        return true;
    }
    bool getStr(const std::string& key, std::string& out) const {
        size_t p = text_.find("\"" + key + "\"");
        if (p == std::string::npos) return false;
        p = text_.find(':', p);
        if (p == std::string::npos) return false;
        p = text_.find('"', p);
        if (p == std::string::npos) return false;
        size_t q = text_.find('"', p + 1);
        if (q == std::string::npos) return false;
        out = text_.substr(p + 1, q - p - 1);
        return true;
    }
private:
    std::string text_;
};

inline SolverConfig loadSolverConfig(const std::string& jsonText) {
    SolverConfig c;
    JsonView j(jsonText);
    long long ll = 0; double dd = 0; std::string s;
    if (j.get("daily_budget_ms", ll)) c.dailyBudgetMs = ll;
    if (j.get("role_assignment_limit_ms", ll)) c.roleAssignmentLimitMs = ll;
    if (j.get("safety_buffer_ms", ll)) c.safetyBufferMs = ll;
    if (j.get("greedy_fraction_pct", ll)) c.greedyFractionPct = (int)ll;
    if (j.get("beam_fraction_pct", ll)) c.beamFractionPct = (int)ll;
    if (j.get("beam_width", ll)) c.beamWidth = (int)ll;
    if (j.get("beam_branch", ll)) c.beamBranch = (int)ll;
    if (j.get("sa_start_temp", dd)) c.saStartTemp = dd;
    if (j.get("sa_end_temp", dd)) c.saEndTemp = dd;
    if (j.get("w_chain", ll)) c.wChain = ll;
    if (j.get("w_daily_chain", ll)) c.wDailyChain = ll;
    if (j.get("w_udon", ll)) c.wUdon = ll;
    if (j.get("w_road_stops", ll)) c.wRoadStops = ll;
    if (j.get("fuel_reserve_margin", ll)) c.fuelReserveMargin = (int)ll;
    if (j.get("fuel_penalty", ll)) c.fuelPenalty = ll;
    if (j.get("position_bonus", ll)) c.positionBonus = ll;
    if (j.get("w_road_jam_risk", ll)) c.wRoadJamRisk = ll;
    if (j.get("sa_restarts", ll)) c.saRestartCount = (int)ll;
    if (j.getStr("offset_type", s)) c.offsetType = (s == "ODD_R") ? HexLayout::ODD_R : HexLayout::EVEN_R;
    if (j.getStr("io_mode", s)) c.ioMode = (s == "REST_HTTP") ? SolverConfig::IoMode::REST_HTTP : SolverConfig::IoMode::STDIO;
    // env overrides (bench/sweep ergonomics): W_UDON, W_DAILY_CHAIN, W_CHAIN,
    // POSITION_BONUS, SA_RESTARTS, SEEN_GAIN — highest precedence.
    if (const char* e = getenv("W_UDON")) c.wUdon = atoll(e);
    if (const char* e = getenv("W_DAILY_CHAIN")) c.wDailyChain = atoll(e);
    if (const char* e = getenv("W_CHAIN")) c.wChain = atoll(e);
    if (const char* e = getenv("POSITION_BONUS")) c.positionBonus = atoll(e);
    if (const char* e = getenv("SA_RESTARTS")) c.saRestartCount = atoi(e);
    // Phase-1 (R9-P2): live config.json carries fuel_penalty=50, stale from
    // the F40-era default of 200 (never A/B'd on F=468 live boards). Expose
    // FUEL_PENALTY env so paired_ab.py can sweep 50/200/400 live-format.
    if (const char* e = getenv("FUEL_PENALTY")) c.fuelPenalty = atoll(e);
    return c;
}

} // namespace hexudon
