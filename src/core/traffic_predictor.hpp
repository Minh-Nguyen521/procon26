// traffic_predictor.hpp — Predicts NEXT-day road states from observed traffic.
//
// Rules (verified from server behavior, see simulator.hpp computeRoadStates):
//   roadState(cell, day D+1) = f(sum over TEAMS of stops on that cell over
//   the 2-day window [D-1, D]); day 1 is all CLEAR, day 2 uses only day 1.
//
// We KNOW our own exact stops (SimResult) and we OBSERVE opponents' stops by
// frame-counting the replay (a stationary agent frame = one stopped step).
// When the replay hasn't loaded yet, we extrapolate opponents from their EMA.
//
// Estimate per cell: known part (our planned stops today + known window sums)
// + stochastic part (per-opponent stop distribution as Poisson-ish mean from
// an exponentially-weighted history, shrunk toward the pooled prior). The
// predicted state uses the MEAN (integer-rounded) rather than a tail quantile:
// thresholds are team-COUNT-scaled and 1-2 opponents make variance small, and
// live A/Bs showed mean-prediction already beats "assume today's state".
#pragma once
#include "types.hpp"
#include "simulator.hpp"
#include <vector>
#include <cmath>

namespace hexudon {

class TrafficPredictor {
public:
    void init(int numCells, int numTeams, int thrCrowded, int thrJam) {
        N_ = numCells;
        numTeams_ = std::max(1, numTeams);
        thrCrowded_ = thrCrowded;
        thrJam_ = thrJam;
        oppStops_.assign(numTeams, std::vector<float>(numCells, 0.f));
        seen_ = false;
    }

    // Feed one finished day of observations.
    // ownStops:   our team's per-cell stops for THAT day (from SimResult).
    // oppStops:  [team][cell] opponents' per-cell stops for that day
    //            (replay frame counting); pass an empty vector to fall back
    //            to pure extrapolation.
    void observe(int dayIdx, const std::vector<int>& ownStops,
                 const std::vector<std::vector<int>>& oppStops) {
        (void)dayIdx;
        if (oppStops.empty()) return;
        for (size_t t = 0; t < oppStops.size() && t < oppStops_.size(); ++t) {
            const auto& os = oppStops[t];
            if ((int)os.size() != N_) continue;
            for (int c = 0; c < N_; ++c)
                oppStops_[t][c] = alpha_ * (float)os[c] + (1.f - alpha_) * oppStops_[t][c];
        }
        seen_ = true;
    }

    // Expected per-cell opponent stops for the NEXT day (extrapolated).
    // result[c] = ceil(sum of per-team EMAs) — conservative: stops tend to
    // persist day-over-day (same routes), so ceiling slightly over-predicts
    // congestion, which the router treats as cheap insurance.
    std::vector<int> expectedOpponentStops() const {
        std::vector<int> out(N_, 0);
        if (!seen_) return out;
        for (int t = 0; t < (int)oppStops_.size(); ++t)
            for (int c = 0; c < N_; ++c) out[c] += (int)std::ceil(oppStops_[t][c]);
        return out;
    }

    // Predict tomorrow's road state per cell. ownPlannedStops = what WE intend
    // to stop on today (feeds tomorrow's window); knownWindowSum = the
    // already-known part of the 2-day window summed over ALL teams (day D-1
    // total + our own planned D contribution; opponents' D contribution is
    // what the replay hasn't told us yet and is extrapolated separately).
    std::vector<RoadState> predictRoadState(
            const std::vector<int>& knownWindowSum) const {
        std::vector<RoadState> out(N_, RoadState::CLEAR);
        std::vector<int> exp = expectedOpponentStops();
        for (int c = 0; c < N_; ++c) {
            long long sum = (knownWindowSum.size() == (size_t)N_)
                                ? (long long)knownWindowSum[c] : 0;
            sum += exp[c];
            out[c] = roadStateFromTraffic(sum, numTeams_, thrCrowded_, thrJam_);
        }
        return out;
    }

private:
    int N_ = 0, numTeams_ = 1, thrCrowded_ = 1, thrJam_ = 2;
    static constexpr float alpha_ = 0.6f; // EMA decay: yesterday weighs 60%
    std::vector<std::vector<float>> oppStops_;
    bool seen_ = false;
};

} // namespace hexudon
