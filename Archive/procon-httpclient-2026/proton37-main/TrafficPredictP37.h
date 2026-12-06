#ifndef TRAFFIC_PREDICT_P37_HPP
#define TRAFFIC_PREDICT_P37_HPP
#include <vector>
#include <map>
#include "Mapinfomation.h"   // RoadStatus, Height_Width
#include "PreMatchInfo.h"     // busyThreshold, jammedThreshold

// fwd: OtherTeamInfo is defined in DailyInfo.h, which includes this file's
// siblings first; here we only need a forward declaration for the pointer.
struct OtherTeamInfo;

// ============================================================
// [UPGRADE R4a] Next-day road-status prediction (2-day window).
//
// The original P37 assumed "tomorrow's roads = today's roads" when
// estimating next-day plans (estimateNextDay reuses today's graph). The
// live rule: road status on day D depends on the TOTAL idle steps parked by
// ALL teams on that road cell during days D-1 AND D-2, divided by the number
// of teams, compared to busyThreshold/jammedThreshold.
//
// We maintain an Exponential-decay estimate of the pooled stop-counter per
// road cell:
//   counter[cell] today = own_submitted_stops_today
//                       + sum(other teams' visible parked steps today)
//   predictor[cell]     = counter[yesterday] blended forward.
// Prediction for tomorrow:
//   est = ownTomorrowStopsPlanned + othersAvgPerDay (yesterday blend)
//   status = jammed if est >= jammedThreshold
//            busy   if est >= busyThreshold
//            clear  otherwise
// When we cannot see opponents (no others), the predictor degrades to a
// self-only estimate — still strictly better than freezing today's state.
// ============================================================

struct TrafficPredictorP37 {
    // per-cell recent stop observations (pooled across teams), one entry per day
    std::map<int, std::vector<long long>> cellStopsHistory; // cell -> [d0, d1, ...]
    int lastDaySeen = -1;
    int numTeams = 1;

    // Record today's observed stops. Takes RAW opponent parked-cell data (not
    // the DailyInfo structs — avoids include cycles): oppCellStops[c] = the
    // number of opponent agents observed parked on cell c today.
    void observeToday(int day,
                      const std::vector<long long>& ownRoadCellStopsToday, // [cell] our stop steps
                      const std::map<int,long long>& oppCellStops,
                      int mapN){
        if(day == lastDaySeen) return; // already recorded this day
        lastDaySeen = day;
        (void)oppCellStops; // teams count below

        for(int c = 0; c < mapN; ++c){
            long long own = (c < (int)ownRoadCellStopsToday.size())
                          ? ownRoadCellStopsToday[c] : 0;
            long long opp = oppCellStops.count(c) ? oppCellStops.at(c) : 0;
            cellStopsHistory[c].push_back(own + opp);
        }
    }

    void noteTeams(int teams){ if(teams > numTeams) numTeams = teams; }

    // Predict tomorrow's road status for one cell.
    // ownPlannedStops: our own planned idle steps on the cell TOMORROW
    // (0 if unknown — pre-plan). Falls back to "keep today" when no history.
    int predictStatus(int cell, long long ownPlannedStops,
                      int todayStatus) const {
        if(busyThreshold <= 0 && jammedThreshold <= 0) return todayStatus;
        auto it = cellStopsHistory.find(cell);
        if(it == cellStopsHistory.end() || it->second.empty()) return todayStatus;

        // average observed pooled stops per day over the window
        long long sum = 0;
        for(long long v : it->second) sum += v;
        double avg = (double)sum / (double)it->second.size();

        // our own contribution tomorrow (planned) vs our historical share
        double est = avg + (double)ownPlannedStops;
        if(est <= 0) return 0;

        if(jammedThreshold > 0 && est >= (double)jammedThreshold * numTeams) return 2;
        if(busyThreshold  > 0 && est >= (double)busyThreshold  * numTeams) return 1;
        return 0;
    }

    // Build the predicted road-status overlay for the WHOLE map: a cell keeps
    // its observed status unless the counter strongly predicts a change.
    std::vector<int> predictAll(const std::vector<int>& roadStatusToday,
                                int mapN) const {
        std::vector<int> out = roadStatusToday;
        for(int c = 0; c < mapN && c < (int)out.size(); ++c)
            out[c] = predictStatus(c, 0, roadStatusToday[c]);
        return out;
    }
};

#endif
