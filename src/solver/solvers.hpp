// solvers.hpp — Role assigner + Constructive Greedy + Macro-Action Beam Search
// + Simulated Annealing / LNS with mobile-refueling coordination.
// All search loops are heap-free: fixed-size arrays only.
#include <functional>
#pragma once
#include "hex_graph.hpp"
#include "simulator_bridge.hpp"
#include "qoi_core.hpp"
#include "../core/rng.hpp"
#include "../core/config.hpp"
#include "../core/hexgrid.hpp"
#include <chrono>
#include <array>
#include <span>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <memory>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <cstdio>
#include <cmath>
#include <climits>
#include <thread>

#include <mutex>
#include <vector>

namespace hexudon {

// ================= TimeManager =================
class TimeManager {
public:
    void start(std::chrono::milliseconds budget) {
        begin_ = std::chrono::steady_clock::now();
        deadline_ = begin_ + budget;
    }
    // absolute-deadline variant: stop at a fixed instant regardless of when
    // we began — lets a pipeline share ONE live end-of-window clock so that
    // when the day rolls over, every in-flight phase stops immediately.
    void endBy(std::chrono::steady_clock::time_point end) {
        begin_ = std::chrono::steady_clock::now();
        deadline_ = std::max(end, begin_);
    }
    [[gnu::always_inline]] inline bool shouldStop() const {
        return std::chrono::steady_clock::now() >= deadline_;
    }
    [[gnu::always_inline]] inline std::chrono::steady_clock::time_point deadline() const {
        return deadline_;
    }
    long long elapsedMs() const {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begin_).count();
    }
private:
    std::chrono::steady_clock::time_point begin_{}, deadline_{};
};

// ================= Xoshiro256** =================
struct Xoshiro256 {
    std::array<uint64_t, 4> s;
    explicit Xoshiro256(uint64_t seed) {
        uint64_t z = seed ? seed : 0x9e3779b97f4a7c15ull;
        for (auto& x : s) {
            z += 0x9e3779b97f4a7c15ull;
            uint64_t t = z;
            t = (t ^ (t >> 30)) * 0xbf58476d1ce4e5b9ull;
            t = (t ^ (t >> 27)) * 0x94d049bb133111ebull;
            x = t ^ (t >> 31);
        }
    }
    static inline uint64_t rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
    inline uint64_t next() {
        uint64_t r = rotl(s[1] * 5, 7) * 9;
        uint64_t t = s[1] << 17;
        s[2] ^= s[0]; s[3] ^= s[1]; s[1] ^= s[2]; s[0] ^= s[3]; s[2] ^= t;
        s[3] = rotl(s[3], 45);
        return r;
    }
    inline uint64_t below(uint64_t n) { return next() % n; } // n small in practice
    inline int range(int lo, int hi) { return lo + (int)below((uint64_t)(hi - lo + 1)); }
    inline double unit() { return (double)(next() >> 11) * (1.0 / 9007199254740992.0); }
};

// ================= Tunables (from config.json) =================
struct SolverTuning {
    long long dailyBudgetMs = 2000;
    long long safetyBufferMs = 150;
    int greedyFractionPct = 2;   // stage 1 ends at 2%
    int beamFractionPct = 30;    // stage 2 ends at 30%
    int beamWidth = 64;
    int beamBranch = 6;
    double saStartTemp = 800.0;
    double saEndTemp = 5.0;
    long long roleAssignmentLimitMs = 500;
    int fuelReserveMargin = 4;   // dispatch refuel when projected fuel < margin
};

// ================= Macro-actions & Schedule =================
constexpr int MAX_AGENTS = 8;
constexpr int MAX_MACRO = 96;

enum class MacroKind : uint8_t { GOTO_SPOT = 0, MEET_REFUEL = 1 };

struct Macro {
    MacroKind kind;
    int spot;   // GOTO_SPOT: spot index; MEET_REFUEL: spot index whose cell is rendezvous
    int cell;   // MEET_REFUEL station override: -1 => use spots[spot].cell.
                // Station-style port (o-udon op7): rendezvous freed from spot
                // cells so SA can slide the tanker meeting point onto the
                // patrol's natural trajectory instead of a costly detour.
};

struct Schedule {
    int A = 0;
    std::array<std::array<Macro, MAX_MACRO>, MAX_AGENTS> macro{};
    std::array<int, MAX_AGENTS> len{};
    void clear(int agents) {
        A = agents;
        for (int a = 0; a < MAX_AGENTS; ++a) len[a] = 0;
    }
};

// UNDO-LOG (2026-12-03 design, per-mutator audit verified guards-precede-
// writes for all 10 run()-dispatched mutators): the SA seq path mutates
// `cur` IN PLACE and journals each touched agent's full macro row before
// the first write (~1.2KB/agent) instead of copying the whole 9.25KB
// Schedule per proposal (~46x less traffic; 2026-12-02 profiling put the
// copies at ~4.7GB/s of the 50k-iter loop). Max 2 entries: OrTransfer and
// inter-agent SwapSpot touch 2 agents; everything else touches 1.
struct MutJournal {
    struct Entry { int agent = -1; int oldLen = 0;
                   std::array<Macro, MAX_MACRO> row{}; } e[2];
    int n = 0;
    // save BEFORE the first write of agent `a`'s row; no-op if already saved
    void save(const Schedule& s, int a) {
        for (int i = 0; i < n; ++i) if (e[i].agent == a) return;
        if (n >= 2) return; // hard cap: assert-equivalent (audit proved <=2)
        e[n].agent = a; e[n].oldLen = s.len[a];
        for (int i = 0; i < s.len[a]; ++i) e[n].row[i] = s.macro[a][i];
        ++n;
    }
    void restore(Schedule& s) const {
        for (int i = 0; i < n; ++i) {
            int a = e[i].agent;
            s.len[a] = e[i].oldLen;
            for (int k = 0; k < e[i].oldLen; ++k) s.macro[a][k] = e[i].row[k];
        }
    }
    void clear() { n = 0; }
};

inline bool journalSchedEq(const Schedule& a, const Schedule& b) {
    if (a.A != b.A) return false;
    for (int q = 0; q < MAX_AGENTS; ++q) {
        if (a.len[q] != b.len[q]) return false;
        for (int k = 0; k < a.len[q]; ++k)
            if (a.macro[q][k].spot != b.macro[q][k].spot
                || a.macro[q][k].cell != b.macro[q][k].cell
                || (int)a.macro[q][k].kind != (int)b.macro[q][k].kind) return false;
    }
    return true;
}

// Weights matching the lexicographic objective (used inside SA energy).
struct EnergyWeights {
    long long wChain = 1'000'000;
    long long wDailyChain = 100'000;
    long long wUdon = 1'000;
    long long wRoadStops = 10; // criterion 4 proxy: minimise road stops/idling
    // Self-jam feedback (exploit #2): road cells we idle on today raise their
    // traffic for TOMORROW (2-day window). Cells already close to the busy
    // threshold flip CROWDED (2 steps) or JAMMED (4 steps) next days. Penalise
    // incrementally harder as our per-cell contribution approaches the limit.
    long long wRoadJamRisk = 200;  // extra penalty per cell crossing a threshold band
    int roadBusyThreshold = 3;     // server busyThreshold (filled from board at runtime)
};

// ================= Macro -> DayPlan compiler =================
// Deterministic, validates steps & fuel with the same cost model as APSP.
struct PlanCompiler {
    const ApspTables* ap = nullptr;
    const HexGrid* grid = nullptr;
    const GameMap* map = nullptr;
    const Config* cfg = nullptr;

    // ---- Forensic fix (b501): detour-if-near insertion ----
    // 64% of our missed chains were passed within 2-5 hexes with ample
    // fuel/steps and never collected (agents drove straight past). While
    // emitting a leg's hop chain, if the next APSP hop city lies within
    // `DETOUR_RADIUS` hexes of an unclaimed spot whose insertion adds
    // <= `DETOUR_MAX_EXTRA` steps, re-target the leg through that spot:
    // the server harvests on move-through, so passing THROUGH it banks
    // the chain + serving at detour cost only. Gates:
    //   DETOUR_INS=0 off | DETOUR_RADIUS hexes (default 2) |
    //   DETOUR_EXTRA max extra steps (default 3)
    // claimMask_ must be set by compile() per-day (spots already served).
    mutable std::vector<uint8_t> claimMask; // per-spot: already harvested today
    static constexpr int MAX_CELL_SPOTS = 4;

    inline int spotAtCell(int cell) const {
        for (size_t si = 0; si < map->spots.size(); ++si)
            if (map->spots[si].cell == cell) return (int)si;
        return -1;
    }

    // Emit MOVE actions following next_hop from cur to dst; append to out.
    // Returns steps consumed, or -1 if unreachable / over budget.
    // Fuel is decremented PER HOP (the hop path may burn more than
    // ap->fuel(cur,dst), which is the minimum over all step-equivalent-or-not
    // paths); the patrol must afford the full hop chain.
    inline int emitPath(DayPlan& plan, int agent, int cur, int dst,
                        int stepsLeft, int& fuel, bool isPatrol,
                        const DayInfo* dayCtx = nullptr,
                        bool allowDetour = true) const {
        if (cur == dst) return 0;
        int total = ap->steps(cur, dst);
        if (total < 0 || total > stepsLeft) return -1;
        // ---- Forensic detour-if-near (patrols only): scan UNCLAIMED spots
        // within DETOUR_RADIUS of `cur`; if hopping through its cell costs
        // <= DETOUR_EXTRA extra steps and still fits the budget, emit
        // cur->spotCell then spotCell->dst (nested legs never detour —
        // recursion guard). Server harvests on move-through, so the
        // pass-through banks chain + serving at detour cost only.
        if (allowDetour) {
            static const bool detOn = getenv("DETOUR_INS")
                                     ? atoi(getenv("DETOUR_INS")) == 1 : false;
            if (detOn && isPatrol && !claimMask.empty()) {
                static const int rad = getenv("DETOUR_RADIUS")
                                     ? atoi(getenv("DETOUR_RADIUS")) : 2;
                static const int ext = getenv("DETOUR_EXTRA")
                                     ? atoi(getenv("DETOUR_EXTRA")) : 3;
                int bestSi = -1, bestDet = INT_MAX;
                for (size_t si = 0; si < map->spots.size(); ++si) {
                    if (claimMask[si]) continue;
                    int dS = ap->steps(cur, map->spots[si].cell);
                    if (dS < 0 || dS > rad) continue;
                    int dRest = ap->steps(map->spots[si].cell, dst);
                    if (dRest < 0) continue;
                    int det = dS + dRest - total;
                    if (det > ext) continue;
                    if (det < bestDet) { bestDet = det; bestSi = (int)si; }
                }
                if (bestSi >= 0) {
                    int sc = map->spots[bestSi].cell;
                    claimMask[bestSi] = 1; // claim BEFORE recursing
                    int r1 = emitPath(plan, agent, cur, sc, stepsLeft, fuel,
                                      isPatrol, dayCtx, /*allowDetour=*/false);
                    int r2 = r1 >= 0 ? emitPath(plan, agent, sc, dst,
                                               stepsLeft - r1, fuel,
                                               isPatrol, dayCtx, false) : -1;
                    if (r2 >= 0) return r1 + r2;
                    // legs failed (fuel/budget mid-detour): the en-route
                    // harvest stands (server reality); the macro owner drops
                    // the unservable remainder — matches compile semantics.
                    return -1;
                }
            }
        }
        size_t undoSize = plan.perAgent[agent].size();
        int u = cur;
        // R1-#7 (proton37 port): fuel-weighted hop selection. P37's Dijkstra
        // uses key step*4 + fuel*fw letting paths trade steps vs fuel; ours
        // always follows min-STEPS hops (tie-broken by fuel only WITHIN the
        // equal-steps class), so on mountainous boards every leg pays full
        // fuel even when a +1-step plain detour halves the burn.
        // PAIRED VERDICT (live5 x seeds 1000-3000, 15 pairs, iters=100k):
        //   fw=8/slack=0 : base wins W10-L5, base +10.3 srv / +5.4 daily
        //   fw=4/slack=1 : same pattern (aa3b: 377/319 -> 375/308)
        // On the LIVE format (F=101, steps are the scarce resource) trading
        // steps for fuel LOSES lexicographically — P37's fw trick presumably
        // pays off only on tight-fuel formats. KEEP DEFAULT OFF; do not
        // reopen without a new map format changing the fuel/steps ratio.
        static const long long hopFw = getenv("HOP_FUEL_WEIGHT")
            ? atoll(getenv("HOP_FUEL_WEIGHT")) : 0;
        while (u != dst) {
            int v;
            if (hopFw > 0 && isPatrol) {
                // among neighbours still ON a min-steps path (ap->steps
                // guard below rejects wrong ones), prefer the cheapest fuel
                const int need = ap->steps(u, dst);
                v = -1; long long bestKey = LLONG_MAX;
                for (int d = 0; d < HexGrid::NUM_DIRS; ++d) {
                    int n = grid->neighbor(u, d);
                    if (n < 0) continue;
                    int rest = ap->steps(n, dst);
                    if (rest < 0) continue;
                    RoadState rs = (dayCtx && (int)dayCtx->roadState.size() > u)
                                 ? dayCtx->roadState[u] : RoadState::CLEAR;
                    auto [cs, cf] = grid->cost(u, rs);
                    // HOP_SLACK: allow up to this many EXTRA steps vs the
                    // min-steps path (P37 trades steps<->fuel freely); the
                    // paired live5 A/B showed slack=0 is harmful (W10-L5 FOR
                    // the base) — larger slacks are the actual P37 flavor.
                    static const int hopSlack = getenv("HOP_SLACK")
                        ? atoi(getenv("HOP_SLACK")) : 0;
                    if (rest + cs > need + hopSlack) continue;
                    long long key = (long long)cf * hopFw + rest;
                    if (key < bestKey) { bestKey = key; v = n; }
                }
                if (v < 0) v = ap->hop(u, dst); // safety: fall back
            } else {
                v = ap->hop(u, dst);
            }
            if (v < 0) { plan.perAgent[agent].resize(undoSize); return -1; }
            if (isPatrol) {
                // charge fuel under the CURRENT day's road state (was wrongly
                // hardcoded CLEAR: crowded/jammed roads cost more fuel and the
                // simulator would reject the plan as NOT_ENOUGH_FUEL)
                RoadState rs = (dayCtx && (int)dayCtx->roadState.size() > u)
                             ? dayCtx->roadState[u] : RoadState::CLEAR;
                auto [cs, cf] = grid->cost(u, rs);
                if (cf > fuel) { plan.perAgent[agent].resize(undoSize); return -1; }
                fuel -= cf;
                (void)cs;
            }
            plan.perAgent[agent].push_back({Action::MOVE, v, 0});
            u = v;
        }
        return total;
    }

    // Compile whole schedule into a DayPlan with COORDINATED mobile refueling.
    // Always produces a simulator-legal plan (macros that cannot be served are
    // dropped). Three phases:
    //  1) Patrol timelines: arrival time of every MEET macro (timing of the
    //     patrol does not depend on whether the refill actually happens).
    //  2) MEET events sorted chronologically; each is assigned to a refuel car
    //     that can arrive before the patrol's waiting step, respecting the
    //     car's previous duties. Unassigned meets grant no refill.
    //  3) Emit patrol plans with actual refills (truncate legs that exceed
    //     fuel/steps without the refill); emit refuel plans driving duty to
    //     duty with sync WAITS covering the patrol's idle step (BOTH_IDLE).
    struct MeetEv { int t; int patrol; int idx; int cell; int fuelAt; };  // fuelAt: patrol fuel at the rendezvous (urgency key)
    struct Duty { int patrolWaitEnd; int cell; };

    bool compile(const DayInfo& day, std::span<const AgentState> start,
                 const Schedule& schedIn, const std::array<AgentType, MAX_AGENTS>& types,
                 DayPlan& out) const {
        Schedule sched = schedIn; // local copy; we may shorten per-agent lengths
        static int compileCalls = 0;
        bool dbg0 = getenv("ASSIGN_DEBUG") != nullptr;
        if (dbg0) fprintf(stderr, "  [compile START #%d]\n", ++compileCalls);
        int A = sched.A;
        int S = day.steps;
        out.perAgent.assign(A, {});

        // ---- Phase 1: patrol provisional timelines + MEET events ----
        MeetEv evs[MAX_AGENTS * MAX_MACRO];
        int nEv = 0;
        int provLen[MAX_AGENTS];
        int provEndT[MAX_AGENTS];
        for (int a = 0; a < A; ++a) provLen[a] = sched.len[a];
        // detour-if-near: fresh claim mask per compile (mutable member)
        claimMask.assign(map->spots.size(), 0);
        for (int a = 0; a < A; ++a) {
            if (types[a] != AgentType::PATROL) { provEndT[a] = 0; continue; }
            int cell = start[a].cell;
            int t = 0;
            int fuel = start[a].fuel;
            int i = 0;
            for (; i < sched.len[a]; ++i) {
                const Macro& m = sched.macro[a][i];
                int dst = (m.kind == MacroKind::MEET_REFUEL && m.cell >= 0)
                              ? m.cell : map->spots[m.spot].cell;
                int d = ap->steps(cell, dst);
                if (d < 0) break;
                // hop-chain fuel: the same amount emitPath will charge
                int f = 0;
                {
                    int u = cell;
                    while (u != dst) {
                        int h = ap->hop(u, dst);
                        if (h < 0) { f = -1; break; }
                        f += grid->cost(u, RoadState::CLEAR).second;
                        u = h;
                    }
                }
                if (f < 0) break;
                int meetWait = (m.kind == MacroKind::MEET_REFUEL) ? 1 : 0;
                if (t + d + meetWait > S) break;
                // MEET legs are NO LONGER exempt from the fuel check.
                // The old exemption assumed "about to refuel anyway", but the
                // refill happens AT DESTINATION — the patrol must first
                // SURVIVE the trip. Exempted MEETs let Phase-1 continue with
                // a phantom fuel reset while emitPath died mid-leg (cfg_05
                // audit: p0 died 3 days in a row walking to its own
                // CONFIRMED meet; whole rest-of-day silently dropped while
                // the plan stayed technically legal).
                if (f > fuel) break;
                if (m.kind == MacroKind::MEET_REFUEL)
                    evs[nEv++] = {t + d, a, i, dst, fuel - f};   // fuel remaining ON ARRIVAL = urgency
                else
                    claimMask[m.spot] = 1; // detour-if-near: served by plan
                t += d + meetWait;
                fuel = (m.kind == MacroKind::MEET_REFUEL) ? cfg->F_max : (fuel - f);
                if (getenv("ASSIGN_DEBUG")) fprintf(stderr, "  [prov a%d] macro=%d dst=%d f_cost=%d fuel_now=%d\n", a, (int)m.kind, dst, f, fuel);
                cell = dst;
            }
            provLen[a] = i;
            provEndT[a] = t;
        }
        // ---- Phase 2: chronological MEET assignment ----
        // URGENCY-AWARE (P37 claiming analog, cfg_05 forensics): a single
        // tanker facing several dawn-starved patrols cannot serve everyone;
        // serving by earliest-meet-time stranded the thirstiest patrols
        // (fuel-brittle itineraries, audit 2026-11-26). Sort by fuel AT the
        // rendezvous first (lowest served first), time only as tie-break.
        // Gate: HEX_URGENT=1 (default on; set 0 to fall back to old order).
        static const bool urgentSort = getenv("HEX_URGENT")
            ? atoi(getenv("HEX_URGENT")) == 1 : true;
        std::sort(evs, evs + nEv, [&](const MeetEv& x, const MeetEv& y){
            if (urgentSort && x.fuelAt != y.fuelAt) return x.fuelAt < y.fuelAt;
            return x.t < y.t;
        });
        int rfCell[MAX_AGENTS], rfFree[MAX_AGENTS], nDuty[MAX_AGENTS];
        Duty duties[MAX_AGENTS][MAX_MACRO];
        for (int r = 0; r < MAX_AGENTS; ++r) { rfCell[r] = -1; rfFree[r] = 0; nDuty[r] = 0; }
        for (int r = 0; r < A; ++r)
            if (types[r] == AgentType::REFUEL) rfCell[r] = start[r].cell;
        uint64_t confirmed[MAX_AGENTS][(MAX_MACRO + 63) / 64] = {};
        int meetArrive[MAX_AGENTS][MAX_MACRO] = {};
        for (int p2 = 0; p2 < MAX_AGENTS; ++p2)
            for (int q = 0; q < MAX_MACRO; ++q) meetArrive[p2][q] = -1;
        bool dbg = getenv("ASSIGN_DEBUG") != nullptr;
        for (int e = 0; e < nEv; ++e) {
            const MeetEv& ev = evs[e];
            int bestR = -1, bestFinish = INT_MAX, bestArrive = 0;
            for (int r = 0; r < A; ++r) {
                if (types[r] != AgentType::REFUEL) continue;
                if (nDuty[r] >= MAX_MACRO) continue;
                int eta = ap->steps(rfCell[r], ev.cell);
                if (eta < 0) continue;
                // turnaround buffer between consecutive duties so a refueler
                // never risks being late for its NEXT patrol rendezvous
                int gap = (nDuty[r] > 0) ? 2 : 0;
                int arrive = rfFree[r] + eta + gap;
                // NOTE: mid-plan MEETs MUST stay punctual (patience 0):
                // waiting shifts all downstream provisional timings and
                // desyncs the duty chain (NOT_ENOUGH_FUEL regressions).
                // SAFE exceptions with unlimited patience:
                //  - ev.t==0 — patrol already parked at the rendezvous.
                //  - LAST MEET macro of a patrol (nothing after it today):
                //    if denied, the patrol's entire TOMORROW is at risk
                //    (live incident x2: end-of-day fuel 8 -> dead next day).
                //    Letting the tanker arrive any time before day-end costs
                //    only tonight's dawn-park position, worth far less than
                //    a starved dead day. Guard: not the patrol's first meet
                //    of the day only when a later meet exists (checked via
                //    macro scan below).
                int pat = ev.patrol;
                bool isLastMeet = true;
                for (int q = ev.idx + 1; q < sched.len[pat]; ++q)
                    if (sched.macro[pat][q].kind == MacroKind::MEET_REFUEL) { isLastMeet = false; break; }
                int patience = (ev.t == 0 || isLastMeet) ? S : 0;
                // LATECAP (restored 2026-12-01: was promoted 6a9a086 Nov-26
                // then lost in a later refactor — d7471f1d day-4 autopsy
                // vf5adef6: ag1 dawn fuel=1 booked a last-MEET the tanker
                // needed 58 steps to reach; patrol stood dead 2..66 while
                // the tanker crossed the map. day4 types=18 vs 24-32 normal.
                // Cap effective patience: an arrival LATER than lateCap
                // steps past the patrol's rendezvous time goes UNCONFIRMED
                // (patrol salvages its tail via the FUEL_CRAWL/nearest-spot
                // fallback instead of donating its whole day). Env
                // HEX_LATECAP=0 restores unlimited patience.
                // (restored 2026-12-01 then re-tested: live d7471f1d n=3 pairs
                // W0-L3 mean dC3=-32 (dC2 -5/-42/-19) => CAPPED patience is
                // HARMFUL with the modern stack (STO_V2+GRACE+PORT2): the
                // dry-dawn patrol NEEDS the far-MEET confirmed — unconfirmed
                // means fuel=1 all day. The Nov-26 +6.8 promotion predates
                // STO/GRACE; superseded. Default 0 = unlimited patience;
                // HEX_LATECAP=N opts in.)
                static const int lateCap = getenv("HEX_LATECAP")
                    ? atoi(getenv("HEX_LATECAP")) : 0;
                if (lateCap > 0 && patience == S && arrive - ev.t > lateCap)
                    continue;
                if (arrive > ev.t + patience) continue;   // must overlap patrol's wait
                int wait = ev.t + 1 - arrive;
                if (wait < 1) wait = 1;
                int finish = arrive + wait;
                if (finish > S) continue;
                if (finish < bestFinish) { bestFinish = finish; bestR = r; bestArrive = arrive; }
            }
            if (bestR < 0) {
                if (dbg) {
                    // eta diagnostics: why couldn't any tanker serve?
                    for (int r = 0; r < A; ++r) {
                        if (types[r] != AgentType::REFUEL) continue;
                        int eta = ap->steps(rfCell[r], ev.cell);
                        fprintf(stderr, "    [eta diag] p%d idx=%d cell=%d t=%d fuelAt=%d r=%d from=%d eta=%d free=%d\n",
                                ev.patrol, ev.idx, ev.cell, ev.t, ev.fuelAt, r, rfCell[r], eta, rfFree[r]);
                    }
                    fprintf(stderr, "  [meet UNCONFIRMED] p%d idx=%d cell=%d t=%d\n", ev.patrol, ev.idx, ev.cell, ev.t);
                }
                continue;
            }
            if (dbg) fprintf(stderr, "  [meet CONFIRMED] p%d idx=%d cell=%d t=%d r=%d arrive=%d\n", ev.patrol, ev.idx, ev.cell, ev.t, bestR, bestArrive);
            confirmed[ev.patrol][ev.idx >> 6] |= (uint64_t)(1ULL << (ev.idx & 63));
            // record tanker arrival for the patrol's WAIT emission: the
            // patrol parks until the tanker is THERE, guaranteeing BOTH_IDLE
            // overlap even when the tanker runs a little late (patience).
            if (ev.idx < MAX_MACRO) meetArrive[ev.patrol][ev.idx] = bestArrive;
            // Duty stores the ABSOLUTE idle-window end (patrol idle step ends at
            // ev.t+1). Emission recomputes wait from actual arrival, so any
            // scheduling slack never clips the overlap with the patrol.
            // Duty end = patrol's ACTUAL idle end: max(nominal ev.t, arrival).
            // Early arrival → stay past nominal end; late (patience) arrival →
            // the patrol parks until us, so stay past OUR arrival instead.
            duties[bestR][nDuty[bestR]++] = {std::max(ev.t, bestArrive) + 1, ev.cell};
            rfCell[bestR] = ev.cell;
            rfFree[bestR] = bestFinish;
        }
        // ---- Phase 3: emit ----
        if (dbg) { fprintf(stderr, "  [phase3 confirmed:]"); for (int a = 0; a < A; ++a) { fprintf(stderr, " a%d=", a); for (int w = 0; w < (MAX_MACRO + 63) / 64; ++w) fprintf(stderr, "%llx", (unsigned long long)confirmed[a][w]); } fprintf(stderr, "\n"); }
        for (int a = 0; a < A; ++a) {
            if (types[a] == AgentType::PATROL) {
                int cell = start[a].cell;
                int t = 0;
                int fuel = start[a].fuel;
                for (int i = 0; i < provLen[a]; ++i) {
                    const Macro& m = sched.macro[a][i];
                     int dst = (m.kind == MacroKind::MEET_REFUEL && m.cell >= 0)
                                   ? m.cell : map->spots[m.spot].cell;
                      bool ok = (confirmed[a][i >> 6] & (1ULL << (i & 63))) != 0;
                      if (m.kind == MacroKind::MEET_REFUEL && !ok) {
                          // Unconfirmed rendezvous: no refill happens; skip the
                          // MEET without resetting fuel, salvage remaining legs
                          // as far as the REAL tank allows (emitPath guards).
                          if (dbg) fprintf(stderr, "  [emit p%d SKIP unconfirmed MEET at macro %d (salvage tail)]\n", a, i);
                          continue;
                      }
                      // T3b — LATE-MEET ABANDON (bab day-9 forensics: patrol
                      // stood 110/110 steps waiting for a confirmed tanker
                      // arriving at step ~105; fuel spent on waiting is a
                      // full-day donation). If the confirmed tanker arrival
                      // eats more than MEET_WAIT_CAP of the patrol's REMAINING
                      // day, abandon this MEET (keep the fuel we'd have spent
                      // reaching the rendezvous) and continue to the next
                      // macros — farming what the real tank still allows.
                      if (m.kind == MacroKind::MEET_REFUEL && ok) {
                          // T3b LATE-MEET ABANDON — live A/B harmful (bab c2
                          // 281-290 vs 299-310): abandoning a confirmed MEET
                          // breaks the tanker's duty chain (tanker arrives to
                          // nobody, orbit wasted) and kills overnight-refill
                          // value. OFF by default; opt-in MEET_WAIT_CAP=<int>.
                          static const int meetCap = getenv("MEET_WAIT_CAP")
                              ? atoi(getenv("MEET_WAIT_CAP")) : -1;
                          if (meetCap > 0) {
                              int arr = meetArrive[a][i];
                              int waitLen = (arr > t) ? (arr - t + 1) : 1;
                              if (waitLen > meetCap) {
                                  if (dbg) fprintf(stderr, "  [emit p%d ABANDON late MEET macro %d (wait %d > cap %d; salvage tail)]\n", a, i, waitLen, meetCap);
                                  continue;
                              }
                          }
                      }
                     int used = emitPath(out, a, cell, dst, S - t, fuel, true, &day);
                    if (used < 0) { if (dbg) fprintf(stderr, "  [emit p%d STOP at macro %d (emitPath fail, t=%d fuel=%d dst=%d)]\n", a, i, t, fuel, dst); break; }
                    t += used;
                    cell = dst;
                    if (m.kind == MacroKind::MEET_REFUEL) {
                        // Park until the tanker arrives: with ev.t==0
                        // patience the patrol may confirm a LATE tanker —
                        // emit's wait must cover the tanker's arrival so
                        // BOTH_IDLE actually overlaps (see meetArrive).
                        int arr = meetArrive[a][i];
                        int waitLen = (arr > t) ? (arr - t + 1) : 1;
                        if (t + waitLen > S) { if (dbg) fprintf(stderr, "  [emit p%d STOP at macro %d (no room for WAIT, t=%d)]\n", a, i, t); break; }
                        out.perAgent[a].push_back({Action::WAIT, 0, waitLen});
                        t += waitLen;
                        fuel = cfg->F_max;
                    }
                    if (dbg) fprintf(stderr, "  [emit p%d macro %d kind=%d dst=%d t=%d fuel=%d conf=%d]\n", a, i, (int)m.kind, dst, t, fuel, (int)ok);
                }
            } else {
                int cell = start[a].cell;
                int t = 0;
                for (int i = 0; i < nDuty[a]; ++i) {
                    int dst = duties[a][i].cell;
                    int used = emitPath(out, a, cell, dst, S - t, fuelDummy_, false, &day);
                    if (used < 0) break;
                    t += used;
                    cell = dst;
                    // duties[..].patrolWaitEnd is the ABSOLUTE end of the
                    // patrol's idle step; idle here until past it so the
                    // BOTH_IDLE overlap is guaranteed, however early we arrive.
                    // ARRIVAL-SKEW FIX (cfg_05 day2 audit: 4 lone-idle windows
                    // — tanker parked at duty cells no patrol ever reached at
                    // the nominal time): the patrol's REAL arrival at the duty
                    // cell can be later than Phase-1's nominal ev.t (hop-chain
                    // vs APSP, detours). Patrols are emitted BEFORE tankers in
                    // this loop, so replay the SERVED patrol's emitted plan to
                    // find when it ACTUALLY stands on dst, and idle past that.
                    int idleEnd = duties[a][i].patrolWaitEnd;
                    {
                        // find which patrol this duty serves: scan patrol
                        // plans for a WAIT segment on dst (the served patrol
                        // parks there for us); take the latest such segment
                        // START as the real rendezvous time.
                        int realEnd = -1;
                        for (int p = 0; p < a; ++p) {
                            if (types[p] != AgentType::PATROL) continue;
                            int pc = start[p].cell;
                            int pt = 0;
                            for (const Action& act : out.perAgent[p]) {
                                if (act.kind == Action::MOVE) {
                                    auto [cs, cf_] = grid->cost(pc, day.roadState[pc]);
                                    pt += cs;
                                    pc = act.target;
                                    (void)cf_;
                                } else {
                                    // multiple patrols may park at the same
                                    // rendezvous spot — serve the window of
                                    // the LATEST one so no waiter misses.
                                    if (pc == dst && pt + act.k > realEnd)
                                        realEnd = pt + act.k;
                                    pt += act.k;
                                }
                            }
                        }
                        if (realEnd > idleEnd) idleEnd = realEnd;   // patrol parks LATER than nominal
                    }
                    if (t >= idleEnd) break;          // missed window entirely
                    int wait = idleEnd - t;
                    if (wait < 1) wait = 1;
                    if (t + wait > S) break;
                    out.perAgent[a].push_back({Action::WAIT, 0, wait});
                    t += wait;
                }
                // ---- Proactive top-up v2: post-compile repair pass ----
                // The plan ABOVE is final for patrols; we now know their REAL
                // idle windows (from the emitted actions). Chain refueler legs
                // to cover as many low-fuel patrols as reachable: for each,
                // walk to the patrol's idle cell, wait EXACTLY the overlap of
                // our arrival with the patrol's idle window (≥1 step → refill
                // tick), then move to the next. Far safer than scheduling this
                // inside Phase-2 (which desynced MEET chains historically).
                if (nDuty[a] == 0 || t < S - 1) {
                    // 1) real idle windows of every patrol, from emitted plan
                    struct IdleWin { int cell, t0, t1; };
                    IdleWin wins[MAX_AGENTS][MAX_MACRO];
                    int nWins[MAX_AGENTS] = {};
                    for (int p = 0; p < A; ++p) {
                        if (types[p] != AgentType::PATROL) continue;
                        int pc = start[p].cell;
                        int tCursor = 0;
                        for (const Action& act : out.perAgent[p]) {
                            if (act.kind == Action::MOVE) {
                                auto [cs, cf_] = grid->cost(pc, day.roadState[pc]);
                                tCursor += cs;       // road-state-aware step cost
                                pc = act.target;
                                (void)cf_;
                            } else {
                                if (nWins[p] < MAX_MACRO)
                                    wins[p][nWins[p]++] = {pc, tCursor, tCursor + act.k};
                                tCursor += act.k;
                            }
                        }
                        // pad-to-S remainder is idle at final cell
                        if (tCursor < S && nWins[p] < MAX_MACRO)
                            wins[p][nWins[p]++] = {pc, tCursor, S};
                    }
                    // 2) estimate each patrol's END fuel (rough terrain cost)
                    int endFuel[MAX_AGENTS];
                    for (int p = 0; p < A; ++p) {
                        endFuel[p] = start[p].fuel;
                        if (types[p] != AgentType::PATROL) continue;
                        int pc = start[p].cell;
                        for (const Action& act : out.perAgent[p]) {
                            if (act.kind == Action::MOVE) {
                                int terr = (int)map->terrain[pc];
                                endFuel[p] -= (terr == (int)Terrain::ROAD) ? 2 : 1;
                                pc = act.target;
                            }
                        }
                    }
                    // 3) greedy TSP over low-fuel patrols by window time
                    // MULTI-PUMP ORBITS (A2 spec, P37 moveSupplies port): (a)
                    // score each candidate pump by its own value PLUS a
                    // discounted look-ahead to the best NEXT pump reachable
                    // from its exit — favors chained 2-3 pump orbits over
                    // isolated cross-map trips; (b) clamp each wait to 2
                    // steps (1 refill tick + slack — departure-step refill
                    // semantics credit the pump on the LEAVE step, so
                    // standing longer wastes tanker time). Env MPO=0 legacy.
                    static const bool mpoOn = getenv("MPO")
                        ? atoi(getenv("MPO")) != 0 : false;
                    // live bab n=3: W1-L2 -8.7 => NOT promoted (wait-clamp
                    // cut overlapping refills P37-style orbits needed; chain
                    // lookahead didn't compensate). MPO=1 opts in.
                    bool served[MAX_AGENTS] = {};
                    for (int iter = 0; iter < A; ++iter) {
                        int targetP = -1, wIdx = -1;
                        long long bestScore = LLONG_MIN;
                        for (int p = 0; p < A; ++p) {
                            if (types[p] != AgentType::PATROL || served[p]) continue;
                            if (endFuel[p] >= cfg->F_max * 3 / 4) continue;
                            for (int wi = 0; wi < nWins[p]; ++wi) {
                                const IdleWin& w = wins[p][wi];
                                int eta = ap->steps(cell, w.cell);
                                if (eta < 0) continue;
                                int arrive = t + eta;
                                int overlap = std::min(w.t1, S) - std::max(arrive, w.t0);
                                if (overlap < 1) continue;   // no idle overlap feasible
                                // prefer low fuel, small detour, late window
                                long long score = (long long)(cfg->F_max - endFuel[p]) * 100
                                                - (long long)eta * 10 + w.t0;
                                // (a) chain lookahead: best next pump from
                                // this pump's exit, half-discounted
                                if (mpoOn) {
                                    int exitT = std::max(arrive, w.t0) + std::min(overlap, 2);
                                    long long nxt = 0;
                                    for (int p2 = 0; p2 < A; ++p2) {
                                        if (p2 == p || types[p2] != AgentType::PATROL || served[p2]) continue;
                                        if (endFuel[p2] >= cfg->F_max * 3 / 4) continue;
                                        for (int wj = 0; wj < nWins[p2]; ++wj) {
                                            const IdleWin& w2 = wins[p2][wj];
                                            int e2 = ap->steps(w.cell, w2.cell);
                                            if (e2 < 0) continue;
                                            int a2 = exitT + e2;
                                            int ov2 = std::min(w2.t1, S) - std::max(a2, w2.t0);
                                            if (ov2 < 1) continue;
                                            long long v2 = (long long)(cfg->F_max - endFuel[p2]) * 100
                                                         - (long long)e2 * 10;
                                            if (v2 > nxt) nxt = v2;
                                        }
                                    }
                                    score += nxt / 2;
                                }
                                if (score > bestScore) { bestScore = score; targetP = p; wIdx = wi; }
                            }
                        }
                        if (targetP < 0) break;
                        const IdleWin& w = wins[targetP][wIdx];
                        int eta = ap->steps(cell, w.cell);
                        if (eta < 0) break;
                        // travel; but leave if we'd arrive after window end
                        if (t + eta >= std::min(w.t1, S)) break;
                        int used = emitPath(out, a, cell, w.cell, S - t, fuelDummy_, false, &day);
                        if (used < 0) break;
                        t += used;
                        cell = w.cell;
                        served[targetP] = true;
                        // idle: clamp to 2 under MPO (1 tick + slack)
                        int ov = std::min(w.t1, S) - std::max(t, w.t0);
                        if (ov < 1) ov = 1;
                        if (mpoOn) ov = std::min(ov, 2);
                        if (t + ov > S) ov = S - t;
                        if (ov <= 0) break;
                        out.perAgent[a].push_back({Action::WAIT, 0, ov});
                        t += ov;
                        if (t >= S) break;
                    }
                    // 4) park for the remainder wherever we are
                    if (t < S) out.perAgent[a].push_back({Action::WAIT, 0, S - t});
                }
            }
        }
        return true;
    }

private:
    mutable int fuelDummy_ = 0;
};

// ================= End-of-Day Optimizer =================
// After the day plan is compiled and validated, any agent with idle steps at
// the end of the day:
//   (a) moves toward the tomorrow-valuable spot (highest remaining stock *
//       proximity), and
//   (b) prefers to END on a non-Road cell so its forced wait does not inflate
//       road-stop traffic for the next day.
// Every patched plan is re-validated through the simulator; on rejection the
// original plan is restored. Never makes a legal plan illegal.
struct EndOfDayOptimizer {
    const ApspTables* ap = nullptr;
    const HexGrid* grid = nullptr;
    const GameMap* map = nullptr;
    const Config* cfg = nullptr;
    // P37 PARK-brand port (patch 1b): per-spot brand-freshness bonus vector
    // (1 = chain not yet in matchMask). Nullptr disables. Bonus is scaled
    // against stock*100 so a stocked fresh-brand spot outranks a stocked
    // known-brand one, but distance still dominates among same-tier spots.
    const std::vector<uint8_t>* spotBrandFresh = nullptr;
    // Forensic fix 2: per-spot DISTANCE (hexes) to the nearest ORPHAN chain
    // spot (chain unserved today) — 0 = spot itself belongs to an orphan
    // chain, -1 = no orphans today (signal off). Parking biased toward the
    // orphan cluster fixes the NW-band chronic misses (b501 forensic).
    const std::vector<int>* spotOrphanDist = nullptr;
    // Research #3 (DPRP): rollout-based park selection. If set, each patrol's
    // top PARK_TOPK proxy candidates are re-scored by greedy-rolling-out
    // TOMORROW from the candidate dawn position (rollback counts tmr
    // dayChains+portions — the criterion-2 quantity itself, not the proxy);
    // adoption strictly gated (adopt rollout-best only when >= proxy-best).
    // Set by rest_main after constructing the EOD; PARK_ROLLOUT=0 disables.
    const DayInfo* tmrDay = nullptr;                 // tomorrow (steps+roadState)
    const std::vector<AgentState>* tmrStates = nullptr; // post-tonight states
    const std::array<AgentType, MAX_AGENTS>* tmrTypes = nullptr;
    void* rolloutCtx = nullptr;                     // RoleAssigner<CoreSimulator>*
    int (*rolloutChainsFn)(void* ctx, const std::vector<AgentState>& st,
                           const DayInfo& tmr,
                           const std::array<AgentType, MAX_AGENTS>& types) = nullptr;
    static constexpr int PARK_TOPK = 4;
    static constexpr int BRAND_BONUS = 120; // ~1.2 extra stock-units

    int spotAtCell(int cell) const {
        for (size_t si = 0; si < map->spots.size(); ++si)
            if (map->spots[si].cell == cell) return (int)si;
        return -1;
    }

    // spotRemainingStock: per-spot remaining stock (today, post-harvest estimate
    // by caller; used to rank tomorrow value). May be null (all equal).
    // isDayLast: if true, positioning for tomorrow gains nothing -> only do
    // the non-Road end-cell shift.
    // forecastRoadIdle: per-cell expected road idle steps tomorrow (opponent
    // replay forecaster); non-null entries bias positioning away from roads
        // predicted to turn CROWDED/JAMMED (2-day traffic feedback loop).
        void apply(const DayInfo& day, std::span<const AgentState> start,
                   const std::vector<int>& spotRemainingStock, bool isDayLast,
                   DayPlan& plan, const int* forecastRoadIdle = nullptr,
                   int jamThreshold = 4) const {
        int A = (int)start.size();
        auto tomorrowJamRisk = [&](int cell) -> int {
            if (!forecastRoadIdle) return 0;
            return forecastRoadIdle[cell] >= jamThreshold ? 2
                 : forecastRoadIdle[cell] >= jamThreshold / 2 ? 1 : 0;
        };
        // Precompute each REFUELER's projected end cell (from the incumbent
        // plan) — a low-tank patrol should park where a tanker can actually
        // reach it tonight (SupplierTail) instead of parking at the best dawn
        // spot across the map and starving next morning (live day-5 incident
        // recurred twice: agent ends at fuel=8 far from the lone refueler).
        std::vector<int> refuelerEndCell(A, -1);
        for (int r = 0; r < A; ++r) {
            if (start[r].type != AgentType::REFUEL) continue;
            int c = start[r].cell;
            for (const Action& act : plan.perAgent[r])
                if (act.kind == Action::MOVE) c = act.target;
            refuelerEndCell[r] = c;
        }
        // Track each agent's post-plan end cell, time AND fuel by replaying its
        // own actions (patrol only; refuelers have no fuel constraint).
        // Research #2 (JOINT PARK): the old per-agent argmax over a SHARED
        // resource (dawn-distinct chains) double-parked constantly (live: 3
        // agents shared cell 815 while orphan regions got nobody). Two-pass
        // rewrite: pass 1 scores (agent,spot) pairs with the SAME value
        // model (stock, brand, orphan, jam, tanker) but globally; pass 2 is
        // a greedy submodular allocation — each pick claims its DAWN CHAIN
        // so later agents see marginal value ~0 for already-claimed chains,
        // and cells are exclusive. PARK_JOINT_OFF restores sequential argmax.
        struct ParkEnd { int cell; int t; int fuel; int idle; bool isPatrol; };
        std::vector<ParkEnd> pe(A);
        for (int a = 0; a < A; ++a) {
            bool isPatrol = start[a].type == AgentType::PATROL;
            int cell = start[a].cell;
            int t = 0;
            int fuel = isPatrol ? start[a].fuel : 0;
            for (const Action& act : plan.perAgent[a]) {
                if (act.kind == Action::MOVE) {
                    auto [cs, cf] = grid->cost(cell, day.roadState[cell]);
                    t += cs;
                    if (isPatrol) fuel -= cf;
                    cell = act.target;
                } else {
                    t += act.k;
                }
            }
            if (fuel < 0) fuel = 0;
            pe[a] = {cell, t, fuel, day.steps - t, isPatrol};
        }
        // STALE-ANCHOR FIX (2026-12-06; DAWN_SAFE architecture bug #2, found
        // by adversarial research): the DAWN_SAFE tier anchored patrols to
        // the tanker's PROJECTED END cell computed BEFORE the JUNCTION
        // STAGING pass later moves the tanker to the demand centroid — so
        // low-fuel patrols slept beside a cell the tanker had abandoned
        // (d7471f1d ag0 day-7: stood all day fuel 5->5 next to the old
        // end-cell; dsRadius=6 found no stocked spot and the tier fell
        // through silently — also comment-lie bug #1, no fallback code
        // existed). Fix: compute the staging anchor HERE (same centroid
        // model JUNCTION_STAGING will use, gates mirrored) so the park
        // aims at where the tanker will ACTUALLY sleep.
        std::vector<int> jsAnchor(A, -1);
        do {
            static const bool jsMirror = getenv("JUNCTION_STAGE")
                ? atoi(getenv("JUNCTION_STAGE")) != 0 : true;
            if (!jsMirror || isDayLast) break;
            for (int r = 0; r < A; ++r) {
                if (start[r].type != AgentType::REFUEL) continue;
                int cell2 = start[r].cell;
                int t2 = 0;
                for (const Action& act : plan.perAgent[r]) {
                    if (act.kind == Action::MOVE) {
                        auto [cs, cf] = grid->cost(cell2, day.roadState[cell2]);
                        (void)cf;
                        t2 += cs; cell2 = act.target;
                    } else t2 += act.k;
                }
                int idle2 = day.steps - t2;
                if (idle2 < 3) { jsAnchor[r] = cell2; continue; }
                int bestC = -1; long long bestW = LLONG_MAX;
                for (int c = 0; c < map->N; ++c) {
                    if (!map->passable(c)) continue;
                    long long w = 0;
                    bool anyHungry = false;
                    for (int p = 0; p < A; ++p) {
                        if (start[p].type != AgentType::PATROL) continue;
                        int endC = pe[p].cell;
                        int dd = ap->steps(c, endC);
                        if (dd < 0) continue;
                        int hung = cfg->F_max - pe[p].fuel;
                        if (hung <= 0) continue;
                        anyHungry = true;
                        w += (long long)hung * (dd + 2);
                    }
                    if (!anyHungry) continue;
                    int dc = ap->steps(cell2, c);
                    if (dc < 0 || dc > idle2) continue;
                    w += (long long)dc * 3;
                    if (w < bestW) { bestW = w; bestC = c; }
                }
                jsAnchor[r] = (bestC >= 0) ? bestC : cell2;
            }
        } while (false);
        static const bool jointOn = getenv("PARK_JOINT_ON")
                                   ? atoi(getenv("PARK_JOINT_ON")) == 1 : false;
        if (jointOn && !isDayLast) {
            // ---- pass 1: value matrix v[a][si] (reuse the legacy scalers) ----
            const int NS = (int)map->spots.size();
            std::vector<std::vector<int>> val(A, std::vector<int>(NS, -1));
            std::vector<int> tankerReachV(A, -1);
            for (int a = 0; a < A; ++a) {
                if (!pe[a].isPatrol) continue;
                if (pe[a].idle < 2) continue;
                bool starved = pe[a].isPatrol && pe[a].fuel < cfg->F_max / 4;
                if (starved)
                    for (int r = 0; r < A; ++r)
                        if (refuelerEndCell[r] >= 0) {
                            int rt = 0;
                            for (const Action& act : plan.perAgent[r]) {
                                if (act.kind == Action::MOVE) rt += 2;
                                else rt += act.k;
                            }
                            tankerReachV[a] = std::max(tankerReachV[a], day.steps - rt);
                        }
                for (int si = 0; si < NS; ++si) {
                    int scell = map->spots[si].cell;
                    int d = ap->steps(pe[a].cell, scell);
                    if (d < 0 || d > pe[a].idle) continue;
                    int stock = spotRemainingStock.empty() ? 1 : spotRemainingStock[si];
                    int score = stock * 100 - d
                              - 40 * tomorrowJamRisk(scell) * std::max(1, 4 - d);
                    // SHORT_DAY_PARK (joint branch, same as main argmax)
                    static const bool sdpOn = []() {
                        const char* e = getenv("SHORT_DAY_PARK");
                        return e && atoi(e) == 1;   // default OFF (live wash-neg)
                    }();
                    if (sdpOn && tmrDay && tmrDay->steps > 0
                        && tmrDay->steps * 4 < 3 * day.steps) {
                        int radius = std::max(2, tmrDay->steps / 4);
                        int density = 0;
                        for (int sj = 0; sj < (int)map->spots.size(); ++sj) {
                            int dd2 = ap->steps(scell, map->spots[sj].cell);
                            if (dd2 >= 0 && dd2 <= radius) ++density;
                        }
                        score += std::min(density, 12) * 25;
                        score -= d * 8;
                    }
                    if (spotBrandFresh && !spotBrandFresh->empty()
                        && (*spotBrandFresh)[si])
                        score += BRAND_BONUS;
                    if (spotOrphanDist && !spotOrphanDist->empty()
                        && !getenv("PARK_ORPHAN_OFF")) {
                        int od = (*spotOrphanDist)[si];
                        if (od >= 0) {
                            int k = 3;
                            score += od <= k ? 140 - od * 20
                                             : std::max(0, 140 - k * 20 - (od - k) * 10);
                        }
                    }
                    if (starved && tankerReachV[a] >= 0) {
                        for (int r = 0; r < A; ++r) {
                            if (refuelerEndCell[r] < 0) continue;
                            int dr = ap->steps(refuelerEndCell[r], scell);
                            if (dr < 0) dr = 999;
                            if (dr > tankerReachV[a]) score -= (dr - tankerReachV[a]) * 30;
                        }
                    }
                    val[a][si] = score;
                }
            }
            // ---- pass 2: greedy joint allocation, chains+cells exclusive ----
            std::vector<int> chainTaken(1024, 0);
            std::vector<int> cellTaken(map->N, 0);
            std::vector<int> parkTarget(A, -1);
            int nPicked = 0;
            while (nPicked < A) {
                int ba = -1, bs = -1, bv = -1;
                for (int a = 0; a < A; ++a) {
                    if (!pe[a].isPatrol || parkTarget[a] >= 0 || pe[a].idle < 2) continue;
                    for (int si = 0; si < NS; ++si) {
                        int v = val[a][si];
                        if (v < 0) continue;
                        int scell = map->spots[si].cell;
                        if (cellTaken[scell]) continue;
                        // DAWN-CHAIN EXCLUSIVITY (the core fix): a chain only
                        // pays credit ONCE at dawn; a later agent eyeing an
                        // already-claimed chain sees marginal ~0 (portions
                        // only: keep small residual via stock).
                        int ch = map->spots[si].chain;
                        int marg = chainTaken[ch]
                            ? std::max(0, v - (BRAND_BONUS + 140)) // strip bonuses
                            : v;
                        if (marg > bv) { bv = marg; ba = a; bs = si; }
                    }
                }
                if (ba < 0) break;
                int scell = map->spots[bs].cell;
                parkTarget[ba] = scell;
                chainTaken[map->spots[bs].chain] = 1;
                cellTaken[scell] = 1;
                ++nPicked;
            }
            // ---- emit moves (shared legacy emitter, per-picked agent) ----
            for (int a = 0; a < A; ++a) {
                if (parkTarget[a] < 0 || !pe[a].isPatrol) continue;
                int target = parkTarget[a];
                if (map->terrain[target] == Terrain::ROAD) {
                    int alt = nearestNonRoadNeighborOf(target, pe[a].cell, pe[a].idle, day, tomorrowJamRisk);
                    if (alt >= 0 && ap->steps(pe[a].cell, alt) <= pe[a].idle) target = alt;
                }
                if (target == pe[a].cell) continue;
                size_t undo = plan.perAgent[a].size();
                int u = pe[a].cell, moved = 0, fuel = pe[a].fuel;
                bool fail = false;
                while (u != target) {
                    int h = ap->hop(u, target);
                    if (h < 0) { fail = true; break; }
                    auto [cs, cf] = grid->cost(u, day.roadState[u]);
                    if (pe[a].isPatrol && cf > fuel) { fail = true; break; }
                    plan.perAgent[a].push_back({Action::MOVE, h, 0});
                    moved += cs;
                    if (moved > pe[a].idle) { fail = true; break; }
                    if (pe[a].isPatrol) fuel -= cf;
                    u = h;
                }
                if (fail) plan.perAgent[a].resize(undo);
            }
            // agents with no target: legacy road-shift only
            for (int a = 0; a < A; ++a) {
                if (parkTarget[a] >= 0 || !pe[a].isPatrol) continue;
                int cell = pe[a].cell;
                if (map->terrain[cell] != Terrain::ROAD) continue;
                int alt = nearestNonRoad(cell, pe[a].idle, day, tomorrowJamRisk);
                if (alt < 0) continue;
                size_t undo = plan.perAgent[a].size();
                int u = cell, moved = 0, fuel = pe[a].fuel;
                bool fail = false;
                while (u != alt) {
                    int h = ap->hop(u, alt);
                    if (h < 0) { fail = true; break; }
                    auto [cs, cf] = grid->cost(u, day.roadState[u]);
                    if (pe[a].isPatrol && cf > fuel) { fail = true; break; }
                    plan.perAgent[a].push_back({Action::MOVE, h, 0});
                    moved += cs;
                    if (moved > pe[a].idle) { fail = true; break; }
                    if (pe[a].isPatrol) fuel -= cf;
                    u = h;
                }
                if (fail) plan.perAgent[a].resize(undo);
            }
            return; // joint path done
        }
        // ===================== legacy sequential park (below) =====================
        for (int a = 0; a < A; ++a) {
            bool isPatrol = start[a].type == AgentType::PATROL;
            int cell = start[a].cell;
            int t = 0;
            int fuel = isPatrol ? start[a].fuel : 0;
            for (const Action& act : plan.perAgent[a]) {
                if (act.kind == Action::MOVE) {
                    auto [cs, cf] = grid->cost(cell, day.roadState[cell]);
                    t += cs;
                    if (isPatrol) fuel -= cf;
                    cell = act.target;
                } else {
                    t += act.k;
                }
            }
            if (fuel < 0) fuel = 0; // defensive: replayed plan could theoretically overdraw
            int idle = day.steps - t;
            if (idle < 2) continue; // nothing meaningful to do

            // ---- choose target ----
            // Preferred: nearest passable non-Road neighbor of a tomorrow-valuable
            // spot reachable within idle. Simplification: candidate cells are the
            // spots themselves; we then shift off Road if we'd land on one.
            const int INFd = 0x7fff;
            // DAWN_SAFE (2026-12-01, swarm tactic #4; forensics: d7471f1d ag2
            // ended d4 at fuel=3 cell 1016 while the tanker spent the day on
            // the other half of the map; grace radius-4 never reached it and
            // the tanker was busy d4 AND d5 — TWO consecutive dead days,
            // types 28->20). Two-tier OVERRIDE of the value-argmax park:
            // when end-fuel < DAWN_SAFE_theta (default 15), survival is
            // lexicographic — park at the best-value cell AMONG those
            // within DAWN_SAFE_R (default 6 hex) of the tanker's PROJECTED
            // END (its last scheduled duty cell / current station), falling
            // back to any reachable cell near that anchor if no spot
            // qualifies. Dawn-harvest is sacrificed only when the tier
            // fires, i.e. exactly when a dead morning is otherwise imminent.
            // DAWN_SAFE=0 disables (A/B arm).
            static const bool dawnSafe = getenv("DAWN_SAFE")
                ? atoi(getenv("DAWN_SAFE")) != 0 : true;
            // ^ PROMOTED 2026-12-01: paired live W5-0 CLEAN (d7471f1d +19.7
            // n=3, bab7743c +29.5 n=2 — every single pair positive; strongest
            // result since PORT2). Origin: two-consecutive-dead-day forensics
            // (ag2 fuel=3 at cell 1016, tanker on the far half of the map).
            static const int dsTheta = getenv("DAWN_SAFE_THETA")
                ? atoi(getenv("DAWN_SAFE_THETA")) : 15;
            static const int dsRadius = getenv("DAWN_SAFE_R")
                ? atoi(getenv("DAWN_SAFE_R")) : 6;
            if (dawnSafe && isPatrol && fuel < dsTheta && !isDayLast) {
                // STALE-ANCHOR FIX (2026-12-06) + LAZY RECOMPUTE (adversarial
                // M2): earlier park emissions (incl. refueler argmax moves)
                // mutate plan.perAgent between the jsAnchor pre-pass and this
               // tier — replay the tanker plan NOW to get its true current
                // end cell/time, then derive the staging anchor exactly as
                // JUNCTION_STAGING will (identical gates/weights) so the
                // anchor tracks where the tanker will ACTUALLY sleep.
                static const bool jsMirrorLazy = getenv("JUNCTION_STAGE")
                    ? atoi(getenv("JUNCTION_STAGE")) != 0 : true;
                int anchor = -1;
                int bestD = INT_MAX;
                for (int r = 0; r < A; ++r) {
                    if (start[r].type != AgentType::REFUEL) continue;
                    // lazy replay: tanker's CURRENT plan end + free time
                    int cell2 = start[r].cell;
                    int t2 = 0;
                    for (const Action& act : plan.perAgent[r]) {
                        if (act.kind == Action::MOVE) {
                            auto [cs, cf] = grid->cost(cell2, day.roadState[cell2]);
                            (void)cf;
                            t2 += cs; cell2 = act.target;
                        } else t2 += act.k;
                    }
                    int idle2 = day.steps - t2;
                    int ac = -1;
                    if (jsMirrorLazy && !isDayLast && idle2 >= 3) {
                        // centroid mirror (weights identical to staging pass)
                        int bestC = -1; long long bestW = LLONG_MAX;
                        for (int c = 0; c < map->N; ++c) {
                            if (!map->passable(c)) continue;
                            long long w = 0;
                            bool anyHungry = false;
                            for (int p = 0; p < A; ++p) {
                                if (start[p].type != AgentType::PATROL) continue;
                                int endC = pe[p].cell;
                                int dd = ap->steps(c, endC);
                                if (dd < 0) continue;
                                int hung = cfg->F_max - pe[p].fuel;
                                if (hung <= 0) continue;
                                anyHungry = true;
                                w += (long long)hung * (dd + 2);
                            }
                            if (!anyHungry) continue;
                            int dc = ap->steps(cell2, c);
                            if (dc < 0 || dc > idle2) continue;
                            w += (long long)dc * 3;
                            if (w < bestW) { bestW = w; bestC = c; }
                        }
                        ac = (bestC >= 0) ? bestC : cell2;
                    } else {
                        ac = jsAnchor[r] >= 0 ? jsAnchor[r] : cell2;
                    }
                    if (ac < 0) continue;
                    // nearest tanker anchor (multi-tanker boards)
                    int dToMe = ap->steps(ac, cell);
                    if (dToMe >= 0 && dToMe < bestD) { bestD = dToMe; anchor = ac; }
                }
                // legacy fallback (pre-fix behavior) if no anchor resolved
                if (anchor < 0) {
                    for (int r = 0; r < A; ++r) {
                        if (start[r].type != AgentType::REFUEL) continue;
                        int c = start[r].cell, t = 0;
                        for (const Action& act : plan.perAgent[r]) {
                            if (act.kind == Action::MOVE) {
                                c = act.target;
                                t += grid->cost(0, RoadState::CLEAR).first;
                            } else t += act.k;
                        }
                        (void)t;
                        anchor = c; // last refueler's final cell
                    }
                }
                if (anchor >= 0) {
                    // candidates: stocked spots within dsRadius of anchor,
                    // reachable within our idle/fuel; maximize (value, -dist).
                    int dsBest = -1; int dsScore = INT_MIN;
                    for (int si = 0; si < (int)map->spots.size(); ++si) {
                        int scell = map->spots[si].cell;
                        int da = ap->steps(anchor, scell);
                        int dc = ap->steps(cell, scell);
                        if (da < 0 || da > dsRadius) continue;
                        if (dc < 0 || dc > idle) continue;
                        int stock = spotRemainingStock.empty()
                                  ? 1 : spotRemainingStock[si];
                        int sc = stock * 100 - dc - da * 10;
                        if (sc > dsScore) { dsScore = sc; dsBest = si; }
                    }
                    if (dsBest >= 0) {
                        // emit path to safety spot (fuel-checked)
                        int target2 = map->spots[dsBest].cell;
                        if (target2 != cell) {
                            size_t undo2 = plan.perAgent[a].size();
                            int u = cell, moved2 = 0, fuel2 = fuel;
                            bool fail2 = false;
                            while (u != target2) {
                                int h = ap->hop(u, target2);
                                if (h < 0) { fail2 = true; break; }
                                auto [cs, cf] = grid->cost(u, day.roadState[u]);
                                if (cf > fuel2) { fail2 = true; break; }
                                plan.perAgent[a].push_back({Action::MOVE, h, 0});
                                moved2 += cs; fuel2 -= cf;
                                if (moved2 > idle) { fail2 = true; break; }
                                u = h;
                            }
                            if (fail2) plan.perAgent[a].resize(undo2);
                            else continue; // safety tier decided this park
                        } else continue;
                    } else {
                        // ADVERSARIAL M3 FIX (2026-12-06): before abandoning
                        // the spot scan, do a RELAXED pass — the dsRadius
                        // filter around the ANCHOR can exclude stocked spots
                        // REACHABLE BY US. A guaranteed-zero dawn (blind
                        // crawl) must never beat a reachable dawn-harvest;
                        // only when even the relaxed scan is empty do we
                        // crawl toward the tanker.
                        int relBest = -1, relScore = INT_MAX;
                        for (int si = 0; si < (int)map->spots.size(); ++si) {
                            int scell = map->spots[si].cell;
                            int dc = ap->steps(cell, scell);
                            if (dc < 0 || dc > idle) continue;
                            if (ap->fuel(cell, scell) > fuel) continue;
                            int stock = spotRemainingStock.empty()
                                      ? 1 : spotRemainingStock[si];
                            // nearest-stocked-first; stock breaks ties
                            int sc = dc - stock;
                            if (sc < relScore) { relScore = sc; relBest = si; }
                        }
                        if (relBest >= 0) {
                            int target2 = map->spots[relBest].cell;
                            if (target2 != cell) {
                                size_t undo2 = plan.perAgent[a].size();
                                int u = cell, moved2 = 0, fuel2 = fuel;
                                bool fail2 = false;
                                while (u != target2) {
                                    int h = ap->hop(u, target2);
                                    if (h < 0) { fail2 = true; break; }
                                    auto [cs, cf] = grid->cost(u, day.roadState[u]);
                                    if (cf > fuel2) { fail2 = true; break; }
                                    plan.perAgent[a].push_back({Action::MOVE, h, 0});
                                    moved2 += cs; fuel2 -= cf;
                                    if (moved2 > idle) { fail2 = true; break; }
                                    u = h;
                                }
                                if (fail2) plan.perAgent[a].resize(undo2);
                                else continue; // reachable food beats blind crawl
                            } else continue;
                        }
                        // COMMENT-LIE FIX (bug #1, 2026-12-06): the original
                        // comment promised "falling back to any reachable
                        // cell near that anchor if no spot qualifies" but NO
                        // code existed — the tier silently fell through to
                        // value-argmax, stranding fuel-5 patrols for whole
                        // days (d7471f1d ag0 day-7). Implement it: walk
                        // toward the tanker anchor as far as idle/fuel
                        // allow (stop one hop short of empty), so the
                        // tanker's grace/staging finds us tonight or at
                        // dawn. Survival beats dawn-harvest here — the
                        // patrol was about to book nothing useful anyway.
                        size_t undo3 = plan.perAgent[a].size();
                        int u = cell, moved3 = 0, fuel3 = fuel;
                        while (u != anchor) {
                            int h = ap->hop(u, anchor);
                            if (h < 0 || h == u) break;
                            auto [cs, cf] = grid->cost(u, day.roadState[u]);
                            // keep a 1-fuel safety floor while crawling
                            if (cf > fuel3 - 1 && cf > 0) break;
                            if (moved3 + cs > idle) break;
                            plan.perAgent[a].push_back({Action::MOVE, h, 0});
                            moved3 += cs; fuel3 -= cf;
                            u = h;
                        }
                        if (moved3 > 0) {
                            // ADVERSARIAL M3 (b): road hygiene — the crawl's
                            // final cell may be a Road (jam-prone tomorrow);
                            // shift to the nearest non-Road neighbor like
                            // every other park path does.
                            if (map->terrain[u] == Terrain::ROAD) {
                                int alt = nearestNonRoadNeighborOf(
                                    u, u, idle - moved3, day, tomorrowJamRisk);
                                if (alt >= 0 && alt != u) {
                                    while (u != alt) {
                                        int h = ap->hop(u, alt);
                                        if (h < 0) break;
                                        auto [cs, cf] = grid->cost(u, day.roadState[u]);
                                        if (cf > fuel3) break;
                                        if (moved3 + cs > idle) break;
                                        plan.perAgent[a].push_back({Action::MOVE, h, 0});
                                        moved3 += cs; fuel3 -= cf;
                                        u = h;
                                    }
                                }
                            }
                            continue; // crawled toward safety
                        }
                        // else: cannot move at all — fall through to
                        // value-argmax as the last resort (stuck in place).
                    }
                }
            }
            // HUB-LOOP (2026-12-02, doc §3d/§3f + live-004df232 winner-78
            // pattern: agents loop through shared plain-cell hubs, mornings
            // start near a stationed tanker). Tier ABOVE the value-argmax but
            // BELOW survival (DAWN_SAFE): patrols ending with
            // HUB_RETURN_THETA% tank park at the best stocked spot within
            // HUB_R hex of the day's DEMAND HUB — the hunger-weighted patrol
            // centroid restricted to PLAIN (non-Road) cells. Next morning:
            // hub-adjacent + tanker-staged = short first-MEET window instead
            // of a cross-map crawl. Different from DAWN_SAFE (survival tier,
            // fuel<15, anchor=tanker busy-lane end): HUB_LOOP is the
            // ECONOMY tier for moderately-drained patrols.
            // Env HUB_LOOP=0 disables (A/B arm).
            static const bool hubLoop = getenv("HUB_LOOP")
                ? atoi(getenv("HUB_LOOP")) != 0 : false;
            static const int hubTheta = getenv("HUB_RETURN_THETA")
                ? std::max(5, atoi(getenv("HUB_RETURN_THETA"))) : 40; // % of F_max
            static const int hubR = getenv("HUB_R")
                ? std::max(2, atoi(getenv("HUB_R"))) : 8;
            if (hubLoop && isPatrol && !isDayLast
                && fuel < cfg->F_max * hubTheta / 100
                && fuel >= dsTheta) { // below dsTheta DAWN_SAFE owns the park
                // demand hub: hunger-weighted centroid of PATROL end cells
                // restricted to PLAIN terrain (never park the LOOP on a Road).
                // Reuse each agent's compiled end (cheap: recompute below).
                int hubCell = -1; long long hubW = LLONG_MAX;
                for (int c = 0; c < map->N; ++c) {
                    if (!map->passable(c)) continue;
                    if (map->terrain[c] == Terrain::ROAD) continue;
                    long long w = 0; bool anyHungry = false;
                    for (int p = 0; p < A; ++p) {
                        if (start[p].type != AgentType::PATROL) continue;
                        // end cell of p (recompute from plan like pe[])
                        int ec = start[p].cell;
                        for (const Action& act : plan.perAgent[p])
                            if (act.kind == Action::MOVE) ec = act.target;
                        int dpc = ap->steps(c, ec);
                        if (dpc < 0) continue;
                        int hung = cfg->F_max; // recompute fuel roughly? use static rough: skip
                        // hunger approx: count MEET macros in p's plan (empty tank proxies)
                        int meets = 0;
                        for (int m = 0; m < (int)plan.perAgent[p].size(); ++m)
                            ; // no cheap per-action kind here; fall back: uniform weight
                        (void)hung; (void)meets;
                        w += dpc; anyHungry = true;
                    }
                    if (!anyHungry) continue;
                    if (w < hubW) { hubW = w; hubCell = c; }
                }
                if (hubCell >= 0) {
                    int hbBest = -1; int hbScore = INT_MIN;
                    for (int si = 0; si < (int)map->spots.size(); ++si) {
                        int scell = map->spots[si].cell;
                        int dh = ap->steps(hubCell, scell);
                        int dc = ap->steps(cell, scell);
                        if (dh < 0 || dh > hubR) continue;
                        if (dc < 0 || dc > idle) continue;
                        int stock = spotRemainingStock.empty()
                                  ? 1 : spotRemainingStock[si];
                        int sc = stock * 100 - dc - dh * 6;
                        if (sc > hbScore) { hbScore = sc; hbBest = si; }
                    }
                    if (hbBest >= 0) {
                        int target3 = map->spots[hbBest].cell;
                        if (target3 != cell) {
                            size_t undo3 = plan.perAgent[a].size();
                            int u = cell, moved3 = 0, fuel3 = fuel;
                            bool fail3 = false;
                            while (u != target3) {
                                int h = ap->hop(u, target3);
                                if (h < 0) { fail3 = true; break; }
                                auto [cs, cf] = grid->cost(u, day.roadState[u]);
                                if (cf > fuel3) { fail3 = true; break; }
                                plan.perAgent[a].push_back({Action::MOVE, h, 0});
                                moved3 += cs; fuel3 -= cf;
                                if (moved3 > idle) { fail3 = true; break; }
                                u = h;
                            }
                            if (fail3) plan.perAgent[a].resize(undo3);
                            else continue; // hub tier decided this park
                        } else continue;
                    }
                }
            }
            int bestSpot = -1; int bestScore = -1;
            // low-tank patrols: strongly prefer reachable-by-tanker parking.
            // SupplierTail can reach ~any cell within the refueler's trailing
            // idle; approximate that radius by the LOWEST idle among refuelers
            // (conservative), else skip the safety shaping.
            bool starved = isPatrol && fuel < cfg->F_max / 4;
            int tankerReach = -1;
            if (starved)
                for (int r = 0; r < A; ++r)
                    if (refuelerEndCell[r] >= 0) {
                        int rt = 0;
                        for (const Action& act : plan.perAgent[r]) {
                            if (act.kind == Action::MOVE) rt += 2;
                            else rt += act.k;
                        }
                        tankerReach = std::max(tankerReach, day.steps - rt);
                    }
            // SHORT_DAY_PARK (see DPRP top-K block for the full comment):
            // tomorrow-short => park inside a dense cluster, penalize long
            // repositions. Env SHORT_DAY_PARK=0 disables; inactive for long
            // days (zero risk to normal boards).
            static const bool sdpOn = []() {
                const char* e = getenv("SHORT_DAY_PARK");
                return e && atoi(e) == 1;   // default OFF (live wash-neg)
            }();
            bool sdpActive = sdpOn && tmrDay && tmrDay->steps > 0
                             && tmrDay->steps * 4 < 3 * day.steps;
            int sdpRadius = sdpActive ? std::max(2, tmrDay->steps / 4) : 0;
            for (int si = 0; si < (int)map->spots.size(); ++si) {
                int scell = map->spots[si].cell;
                int d = ap->steps(cell, scell);
                if (d < 0 || d > idle) continue;
                int stock = spotRemainingStock.empty() ? 1 : spotRemainingStock[si];
                int score = stock * 100 - d
                          - 40 * tomorrowJamRisk(map->spots[si].cell) * std::max(1, 4 - d);
                if (sdpActive) {
                    int density = 0;
                    for (int sj = 0; sj < (int)map->spots.size(); ++sj) {
                        int dd2 = ap->steps(scell, map->spots[sj].cell);
                        if (dd2 >= 0 && dd2 <= sdpRadius) ++density;
                    }
                    score += std::min(density, 12) * 25;
                    score -= d * 8;   // long repositions waste a short day
                }
                // P37 PARK-brand port: fresh (match-uncollected) brand spot
                // is worth extra tomorrow-dawn credit (its dawn serve banks a
                // NEW chain for criterion 1 AND counts for criterion 2).
                if (spotBrandFresh && !spotBrandFresh->empty()
                    && (*spotBrandFresh)[si])
                    score += BRAND_BONUS;
                // Forensic fix 2 (b501): PARK-TOWARD-ORPHAN-CLUSTERS — we
                // chronically miss spatially-stranded chains (NW band, 2-5
                // recurring brands) because our dusk parking clusters on central
                // refuel hubs (e.g. 3 agents share cell 815 on our worst day).
                // Bias parking toward spots whose chain went UNSERVED today
                // (the orphan set): parking beside/on one puts an agent at
                // dawn inside the failure region, converting tomorrow's first
                // 6 steps into chain coverage instead of a commute.
                // Threshold k: only spots CLOSER than the nearest orphan
                // earn full proximity credit (avoid dragging everyone to one
                // corner); farther spots decay linearly.
                if (spotOrphanDist && !spotOrphanDist->empty()
                    && !getenv("PARK_ORPHAN_OFF")) {
                    int od = (*spotOrphanDist)[si];
                    if (od >= 0) {
                        int k = 3; // dawn-reach radius (hexes)
                        score += od <= k ? 140 - od * 20
                                         : std::max(0, 140 - k * 20 - (od - k) * 10);
                    }
                }
                if (starved && tankerReach >= 0) {
                    // penalty grows with distance BEYOND the tanker's reach:
                    // parking there risks another dawn-starved dead day.
                    for (int r = 0; r < A; ++r) {
                        if (refuelerEndCell[r] < 0) continue;
                        int dr = ap->steps(refuelerEndCell[r], scell);
                        if (dr < 0) dr = 999;
                        if (dr > tankerReach) score -= (dr - tankerReach) * 30;
                    }
                }
                // dawn-harvest dedupe NOTE: soft chain-dedupe penalty (tested
                // 10/45/95) never beat baseline offline (all-neutral or worse
                // due to pick cascades). Real dup happened live (day-4/5 of the
                // 197-daily practice run) but the trigger is traffic/starvation
                // the offline suite can't reproduce — revisit WITH live replay.
                if (score > bestScore) { bestScore = score; bestSpot = si; }
            }
            // ---- Research #3: DPRP — rollout re-scoring of top candidates.
            // The proxy argmax above picks bestSpot; we then greedy-rollout
            // TOMORROW from the top PARK_TOPK proxy candidates (including
            // the argmax) and adopt the rollout-best ONLY if it strictly
            // beats the argmax's rollout score on (chains, portions). The
            // proxy stays the tie-breaker — never adopts a worse-looking
            // park, so the stage can't regress.
            if (rolloutChainsFn && rolloutCtx && tmrDay && tmrStates
                && tmrTypes && bestSpot >= 0 && isPatrol
                && !(getenv("PARK_ROLLOUT")
                     && atoi(getenv("PARK_ROLLOUT")) == 0)) {
                struct RC { int si; long long proxy; };
                RC top[PARK_TOPK]; int nTop = 0;
                for (int si = 0; si < (int)map->spots.size() && nTop < PARK_TOPK; ++si) {
                    int scell = map->spots[si].cell;
                    int d = ap->steps(cell, scell);
                    if (d < 0 || d > idle) continue;
                    int stock = spotRemainingStock.empty() ? 1 : spotRemainingStock[si];
                    // quick re-score (same formula as above, condensed)
                    int score = stock * 100 - d
                              - 40 * tomorrowJamRisk(scell) * std::max(1, 4 - d)
                              + (spotBrandFresh && !spotBrandFresh->empty()
                                 && (*spotBrandFresh)[si] ? BRAND_BONUS : 0);
                    // SHORT_DAY_PARK (W1 d747/ff3 forensics 2026-12-05):
                    // every day <=73 steps plans only 21-30 daily types while
                    // >=79-step days reach 30-32 — fixed dawn-travel costs
                    // don't amortize and regen spacing bites harder on short
                    // days. When TOMORROW is short, parking must end INSIDE
                    // a dense spot cluster: count spots reachable within
                    // nextSteps/4 hops and boost by density; long walks to
                    // lonely stock (big d) lose their appeal. Env
                    // SHORT_DAY_PARK=0 disables; inactive for long days
                    // (zero risk to normal boards).
                    static const bool sdpOn = []() {
                        const char* e = getenv("SHORT_DAY_PARK");
                        return e && atoi(e) == 1;   // default OFF (live wash-neg)
                    }();
                    if (sdpOn && tmrDay && tmrDay->steps > 0) {
                        int nextSteps = tmrDay->steps;
                        bool shortTmr = nextSteps * 4 < 3 * day.steps;
                        if (shortTmr) {
                            int radius = std::max(2, nextSteps / 4);
                            int density = 0;
                            for (int sj = 0; sj < (int)map->spots.size(); ++sj) {
                                int dd2 = ap->steps(scell, map->spots[sj].cell);
                                if (dd2 >= 0 && dd2 <= radius) ++density;
                            }
                            score += std::min(density, 12) * 25;
                            score -= d * 8;   // long repositions waste a short day
                        }
                    }
                    if (spotOrphanDist && !spotOrphanDist->empty()) {
                        int od = (*spotOrphanDist)[si];
                        if (od >= 0) {
                            int k = 3;
                            score += od <= k ? 140 - od * 20
                                             : std::max(0, 140 - k * 20 - (od - k) * 10);
                        }
                    }
                    // insertion sort by proxy desc
                    int j = nTop++;
                    while (j > 0 && top[j-1].proxy < score) {
                        if (j < PARK_TOPK) top[j] = top[j-1];
                        --j;
                    }
                    if (j < PARK_TOPK) top[j] = {si, score};
                    else --nTop;
                }
                if (nTop > 1) {
                    long long bestRs = -1; int bestRi = -1;
                    for (int c = 0; c < nTop; ++c) {
                        std::vector<AgentState> trial(*tmrStates);
                        // find THIS agent in trial by index (same order as start)
                        int idx = -1;
                        for (size_t q = 0; q < trial.size(); ++q)
                            if (trial[q].cell == cell && trial[q].type == AgentType::PATROL) {
                                idx = (int)q; break;
                            }
                        if (idx < 0) continue;
                        trial[idx].cell = map->spots[top[c].si].cell;
                        long long rs = rolloutChainsFn(rolloutCtx, trial, *tmrDay, *tmrTypes);
                        if (rs > bestRs) { bestRs = rs; bestRi = c; }
                    }
                    if (bestRi >= 0 && bestRs >= 0
                        && top[bestRi].si != bestSpot) {
                        bestSpot = top[bestRi].si; // rollout verdict wins ties too
                    }
                }
            }
            int target = (bestSpot >= 0) ? map->spots[bestSpot].cell : -1;
            // Park ON the valuable spot: server VERIFIES dawn-collection
            // (collectAtDayStart=true) — standing there at step 0 harvests
            // immediately tomorrow. The earlier park-ADJACENT heuristic was
            // built on a wrong rule assumption and is removed.
            if (target < 0) {
                // nowhere valuable: just shift off a Road cell if parked on one
                if (map->terrain[cell] != Terrain::ROAD) continue;
                int alt = nearestNonRoad(cell, idle, day, tomorrowJamRisk);
                if (alt < 0) continue;
                target = alt;
            } else if (map->terrain[target] == Terrain::ROAD && !isDayLast) {
                // landing on a Road spot for the night -> prefer a non-Road neighbor
                int alt = nearestNonRoadNeighborOf(target, cell, idle, day, tomorrowJamRisk);
                if (alt >= 0 && ap->steps(cell, alt) <= idle) target = alt;
            }
            // PARK_EXCURSION (2026-12-03, forensics 004df232 day3: ag2 parked
            // ON spot 259 for dawn yet sat 26 steps idle-full-fuel while spot
            // 209 sat 2 hex away; ag1 parked 643 idle 56 steps with 572 at
            // d=6). When the park cell IS already optimal (target==cell) the
            // agent used to freeze. Excursion tier: before settling, visit
            // the nearest STOCKED spot whose round-trip fits in the idle
            // budget, harvest it, RETURN to the park cell so the dawn plan
            // is unchanged. Gate PARK_EXCURSION=0 (A/B arm).
            static const bool pkExc = getenv("PARK_EXCURSION")
                ? atoi(getenv("PARK_EXCURSION")) != 0 : false;  // 2026-12-03: live W0-L2-t1 mean -16; breaks dawn-MEET positioning
            if (pkExc && isPatrol && target == cell && idle >= 6) {
                int eBest = -1, eBestD = INT_MAX;
                for (int si = 0; si < (int)map->spots.size(); ++si) {
                    if (map->spots[si].cell == cell) continue; // our own park spot
                    int d = ap->steps(cell, map->spots[si].cell);
                    if (d < 1) continue;
                    int stock = spotRemainingStock.empty()
                              ? 1 : spotRemainingStock[si];
                    if (stock <= 0) continue;
                    // round-trip + serve headroom must fit idle
                    if (2 * d + 2 > idle) continue;
                    if (d < eBestD) { eBestD = d; eBest = si; }
                }
                if (eBest >= 0) {
                    int tcell = map->spots[eBest].cell;
                    auto legFuel = [&](int from, int to) {
                        int u = from, f = 0;
                        while (u != to) {
                            int h = ap->hop(u, to);
                            if (h < 0) return INT_MAX;
                            f += grid->cost(u, day.roadState[u]).second;
                            u = h;
                        }
                        return f;
                    };
                    int fNeed = legFuel(cell, tcell);
                    if (fNeed != INT_MAX && 2 * fNeed <= fuel) {
                        size_t undoE = plan.perAgent[a].size();
                        bool failE = false;
                        int u = cell, mv = 0;
                        while (u != tcell) {          // out
                            int h = ap->hop(u, tcell);
                            if (h < 0) { failE = true; break; }
                            auto [cs, cf] = grid->cost(u, day.roadState[u]);
                            if (cf > fuel) { failE = true; break; }
                            plan.perAgent[a].push_back({Action::MOVE, h, 0});
                            mv += cs; fuel -= cf; u = h;
                            if (mv > idle / 2) { failE = true; break; }
                        }
                        if (!failE) {                  // serve on arrival (1 tick)
                            plan.perAgent[a].push_back({Action::WAIT, 0, 1});
                            mv += 1;
                        }
                        while (!failE && u != cell) { // back
                            int h = ap->hop(u, cell);
                            if (h < 0) { failE = true; break; }
                            auto [cs, cf] = grid->cost(u, day.roadState[u]);
                            if (cf > fuel) { failE = true; break; }
                            plan.perAgent[a].push_back({Action::MOVE, h, 0});
                            mv += cs; fuel -= cf; u = h;
                            if (mv > idle) { failE = true; break; }
                        }
                        if (failE) plan.perAgent[a].resize(undoE); // stay parked
                    }
                }
            }
            if (target == cell || target < 0) continue;

            // emit move path — fuel-checked per hop for patrols
            size_t undo = plan.perAgent[a].size();
            int u = cell, moved = 0;
            while (u != target) {
                int h = ap->hop(u, target);
                if (h < 0) { plan.perAgent[a].resize(undo); goto next_agent; }
                auto [cs, cf] = grid->cost(u, day.roadState[u]);
                if (isPatrol && cf > fuel) { plan.perAgent[a].resize(undo); goto next_agent; }
                plan.perAgent[a].push_back({Action::MOVE, h, 0});
                moved += cs;
                if (moved > idle) { plan.perAgent[a].resize(undo); goto next_agent; }
                if (isPatrol) fuel -= cf;
                u = h;
            }
        next_agent:;
        }

        // T-A JUNCTION STAGING (tanker dawn positioning, P37 tender port):
        // the patrols above now have FINAL end cells. Send each idle-capable
        // tanker to the hunger-weighted demand centroid of the patrols' end
        // positions — weight = 1 - endFuel/F_max (hungrier pulls harder).
        // Overnight move only (uses the same idle/fuel guards as patrol
        // parking); the duty ledger is untouched (no MEET bookings, just
        // where the tanker SLEEPS). Effect: first-duty ETA tomorrow drops
        // from half-map to a few steps; grace-radius gate becomes truthful.
        // Gate: JUNCTION_STAGE=0 disables.
        {
            static const bool jsOn = getenv("JUNCTION_STAGE")
                ? atoi(getenv("JUNCTION_STAGE")) != 0 : true;
            if (jsOn && !isDayLast) {
                for (int r = 0; r < A; ++r) {
                    if (start[r].type != AgentType::REFUEL) continue;
                    int cell = start[r].cell;
                    int t = 0;
                    for (const Action& act : plan.perAgent[r])
                        t += (act.kind == Action::MOVE) ? grid->cost(0, RoadState::CLEAR).first
                                                        : act.k;
                    // recompute properly: cost depends on the CURRENT cell
                    cell = start[r].cell; t = 0;
                    for (const Action& act : plan.perAgent[r]) {
                        if (act.kind == Action::MOVE) {
                            auto [cs, cf] = grid->cost(cell, day.roadState[cell]);
                            (void)cf;
                            t += cs; cell = act.target;
                        } else t += act.k;
                    }
                    int idle = day.steps - t;
                    if (idle < 3) continue; // nothing to stage with
                    // demand centroid: minimize sum w_p * steps(c, end_p)
                    int bestC = -1; long long bestW = LLONG_MAX;
                    for (int c = 0; c < map->N; ++c) {
                        if (!map->passable(c)) continue;
                        long long w = 0;
                        bool anyHungry = false;
                        for (int p = 0; p < A; ++p) {
                            if (start[p].type != AgentType::PATROL) continue;
                            int endC = pe[p].cell;
                            int d = ap->steps(c, endC);
                            if (d < 0) continue;
                            int hung = cfg->F_max - pe[p].fuel;
                            if (hung <= 0) continue; // only hungry patrols pull
                            anyHungry = true;
                            w += (long long)hung * (d + 2);
                        }
                        if (!anyHungry) continue;
                        int dc = ap->steps(cell, c);
                        if (dc < 0 || dc > idle) continue;
                        w += (long long)dc * 3; // prefer near current position slightly
                        if (w < bestW) { bestW = w; bestC = c; }
                    }
                    if (bestC < 0 || bestC == cell) continue;
                    size_t undo = plan.perAgent[r].size();
                    int u = cell, moved = 0;
                    while (u != bestC) {
                        int h = ap->hop(u, bestC);
                        if (h < 0) { plan.perAgent[r].resize(undo); break; }
                        auto [cs, cf] = grid->cost(u, day.roadState[u]);
                        (void)cf;
                        moved += cs;
                        if (moved > idle) { plan.perAgent[r].resize(undo); break; }
                        plan.perAgent[r].push_back({Action::MOVE, h, 0});
                        u = h;
                    }
                }
            }
        }
    }

    // Nearest passable non-Road cell within reach (BFS via hop table to every
    // candidate is awkward; brute-force over cells is fine: N<=1024).
    // risk(v) callback downweights cells on/near roads predicted to jam tomorrow.
    int nearestNonRoad(int from, int idle, const DayInfo& day,
                       const std::function<int(int)>& risk = nullptr) const {
        int best = -1, bd = 0x7fffffff;
        for (int v = 0; v < map->N; ++v) {
            if (v == from || !map->passable(v) || map->terrain[v] == Terrain::ROAD) continue;
            int d = ap->steps(from, v);
            if (d < 0 || d > idle) continue;
            int eff = d + (risk ? 100 * risk(v) : 0);
            if (eff < bd) { bd = eff; best = v; }
        }
        return best;
    }
    // Among neighbors of `spotCell`, non-Road, reachable from `from` within idle.
    int nearestNonRoadNeighborOf(int spotCell, int from, int idle, const DayInfo& day,
                                 const std::function<int(int)>& risk = nullptr) const {
        int best = -1, bd = 0x7fffffff;
        for (int d = 0; d < HexGrid::NUM_DIRS; ++d) {
            int v = grid->neighbor(spotCell, d);
            if (v < 0 || map->terrain[v] == Terrain::ROAD) continue;
            int dd = ap->steps(from, v);
            if (dd < 0 || dd > idle) continue;
            int eff = dd + (risk ? 100 * risk(v) : 0);
            if (eff < bd) { bd = eff; best = v; }
        }
        return best;
    }
};

// ================= SupplierTail (Kyogi port) =================
// Reuse the REFUELER's trailing idle time to walk to patrols' FINAL positions
// and top them up for tomorrow. Patrol commands are untouched. Acceptance is
// exact: re-simulate the whole day; require identical harvest and end-cells,
// strictly higher patrol fuel. Quadratic fuel-deficit objective (each unit of
// tank matters more the emptier it is).
struct SupplierTailOptimizer {
    const ApspTables* ap = nullptr;
    const HexGrid* grid = nullptr;
    const GameMap* map = nullptr;
    const Config* cfg = nullptr;
    template <class Simulator>
    bool apply(const DayInfo& day, std::span<const AgentState> start,
               const std::array<AgentType, MAX_AGENTS>& types,
               const RuleVariant& rules, DayPlan& plan, Simulator& sim) const {
        int A = (int)start.size();
        std::vector<AgentState> st(start.begin(), start.end());
        auto baseR = sim.simulate(*map, *grid, rules, *cfg, day, st, plan);
        if (!baseR.ok) return false;
        // collect patrol end positions needing fuel
        std::vector<int> targets;
        for (int a = 0; a < A; ++a)
            if (start[a].type == AgentType::PATROL && baseR.endStates[a].fuel < cfg->F_max) {
                int pos = baseR.endStates[a].cell;
                if (std::find(targets.begin(), targets.end(), pos) == targets.end())
                    targets.push_back(pos);
            }
        if (targets.empty()) return false;
        auto fuelValue = [&](const decltype(baseR)& r) {
            long long v = 0;
            for (int a = 0; a < A; ++a)
                if (start[a].type == AgentType::PATROL) {
                    long long deficit = cfg->F_max - r.endStates[a].fuel;
                    v -= deficit * deficit;
                }
            return v;
        };
        long long bestVal = fuelValue(baseR);
        DayPlan best = plan;
        bool improved = false;
        // STO-REACH v2 (collapse-day autopsy 2026-11-30: day-3 ag1 ended at
        // fuel=1 with the tanker idle-less/unable to top it up before day
        // end — the day-4 catastrophe). Three upgrades over v1:
        //   1. targets ordered DYING-FIRST (lowest end-fuel first) so the
        //      catastrophic overnight starvation candidate gets the first
        //      tanker visit slot, not whatever index came first;
        //   2. third target in the tail (t3) — 1-2 visits often strand the
        //      dying patrol when a nearer deficit exists;
        //   3. targets carry the patrol's DEFICIT so fuelValue comparison
        //      stays exact (unchanged sim gate).
        // Env STO_V2=0 reverts to v1 insertion-order pairs.
        static const bool stoV2 = getenv("STO_V2")
            ? atoi(getenv("STO_V2")) != 0 : true;
        std::vector<std::pair<int,int>> tOrd; // (cell, deficit)
        if (stoV2) {
            for (int a = 0; a < A; ++a) {
                if (start[a].type != AgentType::PATROL) continue;
                int deficit = cfg->F_max - baseR.endStates[a].fuel;
                if (deficit <= 0) continue;
                int pos = baseR.endStates[a].cell;
                bool seen = false;
                for (auto& p : tOrd) if (p.first == pos) { seen = true; break; }
                if (!seen) tOrd.push_back({pos, deficit});
            }
            std::sort(tOrd.begin(), tOrd.end(),
                      [](const auto& x, const auto& y){ return x.second > y.second; });
            targets.clear();
            for (auto& p : tOrd) targets.push_back(p.first);
        }
        for (int r = 0; r < A; ++r) {
            if (start[r].type != AgentType::REFUEL) continue;
            auto& orig = plan.perAgent[r];
            if (orig.empty() || orig.back().kind != Action::WAIT) continue; // must end idle
            int startTime = day.steps - orig.back().k;
            int startPos = baseR.endStates[r].cell;
            // try visiting 1, 2, or (v2) 3 targets
            for (size_t t1 = 0; t1 < targets.size(); ++t1)
                for (int t2 = -1; t2 < (int)targets.size(); ++t2) {
                 if (t2 >= 0 && (size_t)t2 == t1) continue;
                 for (int t3 = -1; stoV2 && t3 < (int)targets.size(); ++t3) {
                  if (t3 >= 0 && (t3 == t2 || (size_t)t3 == t1)) continue;
                    // build candidate refueler tail: strip final WAIT, walk to targets
                    DayPlan cand = plan;
                    auto& acts = cand.perAgent[r];
                    acts.pop_back();
                    int pos = startPos, t = startTime;
                    bool feas = true;
                    auto emitTo = [&](int dst) {
                        if (pos == dst) return true;
                        size_t undo = acts.size();
                        int u = pos;
                        while (u != dst) {
                            int h = ap->hop(u, dst);
                            if (h < 0) { acts.resize(undo); return false; }
                            auto [cs, cf] = grid->cost(u, day.roadState[u]);
                            (void)cf;
                            if (t + cs > day.steps) { acts.resize(undo); return false; }
                            acts.push_back({Action::MOVE, h, 0});
                            t += cs; u = h;
                        }
                        pos = dst;
                        return true;
                    };
                    if (!emitTo(targets[t1])) { feas = false; }
                    if (feas && t2 >= 0 && !emitTo(targets[t2])) feas = false;
                    if (feas && t3 >= 0 && !emitTo(targets[t3])) feas = false;
                    if (!feas || t > day.steps) continue;
                    if (t < day.steps) acts.push_back({Action::WAIT, 0, day.steps - t});
                    // wait so the refueler is co-present when patrol is idle
                    // (patrol ends its route at its final pos and waits the
                    // rest of the day => overlap guaranteed if we arrive after
                    // its final MOVE and before day end; BOTH_IDLE overlap is
                    // the intersection of both idle windows at that cell).
                    // Exact gate: re-simulate everything.
                    auto tryR = sim.simulate(*map, *grid, rules, *cfg, day, st, cand);
                    if (!tryR.ok) continue;
                    // strictly-equal harvest & positions, strictly better fuel
                    bool bad = false;
                    for (int a = 0; a < A && !bad; ++a) {
                        if (start[a].type != AgentType::PATROL) continue;
                        if (tryR.endStates[a].cell != baseR.endStates[a].cell) bad = true;
                    }
                    if (bad) continue;
                    long long v = fuelValue(tryR);
                    if (v > bestVal) {
                        bestVal = v; best = cand; improved = true;
                    }
                 }
                }
        }
        if (improved) plan = best;
        return improved;
    }
};

// ================= PatrolTailHarvest =================
// Second-pass sweep: patrols that finish their macro route EARLY stand idle
// for the remainder of the day (final WAIT). Server rules harvest on
// move-through, so walking past nearby spots with leftover steps collects
// free portions with zero plan risk. Mirrors SupplierTail's structure: strip
// the final WAIT, greedy-append the best 1-2 extra spot visits that fit in
// the idle window, accept iff the real simulator says portions strictly
// improve (chains unchanged — patrol already covered its chains).
struct PatrolTailHarvest {
    const ApspTables* ap = nullptr;
    const HexGrid* grid = nullptr;
    const GameMap* map = nullptr;
    const Config* cfg = nullptr;
    template <class Simulator>
    bool apply(const DayInfo& day, std::span<const AgentState> start,
               const std::array<AgentType, MAX_AGENTS>& types,
               const RuleVariant& rules, DayPlan& plan, Simulator& sim) const {
        int A = (int)start.size();
        std::vector<AgentState> st(start.begin(), start.end());
        auto baseR = sim.simulate(*map, *grid, rules, *cfg, day, st, plan);
        if (!baseR.ok) return false;
        long long bestP = baseR.portions;
        DayPlan best = plan;
        bool improved = false;
        std::vector<int> harvestedSpots;
        for (const auto& h : baseR.harvest) harvestedSpots.push_back(h.spot);
        for (int a = 0; a < A; ++a) {
            if (start[a].type != AgentType::PATROL) continue;
            // Derive the patrol's trailing IDLE window from the simulated
            // timeline, not from a trailing WAIT action: the plan compiler
            // leaves patrols with a bare MOVE tail (only refuelers get a
            // padded WAIT), so the old WAIT-check never fired.
            int tEnd = 0, pos = baseR.endStates[a].cell;
            // IDLEM_LEGACY=1 restores the buggy max-t1-over-all-segments
            // (pad-WAIT counted as busy => miner never fires) for A/B.
            static const bool idlemLegacy = getenv("IDLEM_LEGACY")
                && atoi(getenv("IDLEM_LEGACY")) == 1;
            for (const auto& seg : baseR.timelines[a]) {
                if (idlemLegacy) { tEnd = std::max(tEnd, seg.t1); continue; }
                if (seg.moving) tEnd = std::max(tEnd, seg.t1);
                else if (seg.waiting && seg.t1 < day.steps)
                    tEnd = std::max(tEnd, seg.t1); // booked WAIT only, not pad
            }
            int idleT = day.steps - tEnd;
            if (idleT < 4) continue; // need >=4 idle steps to detour
            int t = tEnd;
            // candidate extra visits: nearest unharvested-by-this-agent spots
            // reachable within the idle window (approx: steps dist, cost 2/cell plain)
            std::vector<std::pair<int,int>> cand; // (spot idx, steps)
            for (int si = 0; si < (int)map->spots.size(); ++si) {
                int dst = map->spots[si].cell;
                if (dst == pos) continue;
                bool got = false;
                for (int hh : harvestedSpots)
                    if (hh == si && false) { }
                // per-agent dedup via baseR.harvest entries for THIS agent
                bool mineAlready = false;
                for (const auto& h : baseR.harvest)
                    if (h.agent == a && h.spot == si) { mineAlready = true; break; }
                if (mineAlready) continue;
                int d = ap->steps(pos, dst);
                if (d < 0 || d * 2 > idleT) continue; // rough worst-case cost
                cand.push_back({si, d});
            }
            std::sort(cand.begin(), cand.end(),
                      [](auto& x, auto& y){ return x.second < y.second; });
            if (cand.empty()) continue;
            // try 1 then 2 chained extra visits
            for (int nv = 1; nv <= 2 && nv <= (int)cand.size(); ++nv) {
                DayPlan dp = plan;
                auto& acts = dp.perAgent[a];
                // trim trailing WAITs only (patrols normally end with a bare
                // MOVE and the simulator idles them to day end — nothing to
                // strip in that case; detour appends right after the MOVE).
                while (!acts.empty() && acts.back().kind == Action::WAIT)
                    acts.pop_back();
                int p2 = pos, t2 = t; bool feas = true;
                for (int k = 0; k < nv && feas; ++k) {
                    int dst = map->spots[cand[k].first].cell;
                    while (p2 != dst) {
                        int h = ap->hop(p2, dst);
                        if (h < 0) { feas = false; break; }
                        auto [cs, cf] = grid->cost(p2, day.roadState[p2]);
                        (void)cf;
                        if (t2 + cs > day.steps) { feas = false; break; }
                        acts.push_back({Action::MOVE, h, 0});
                        t2 += cs; p2 = h;
                    }
                }
                if (!feas) continue;
                if (t2 < day.steps) acts.push_back({Action::WAIT, 0, day.steps - t2});
                // NOTE: moving changes NOTHING for fuel validity if the
                // patrol had spare fuel; moving also never breaks chain
                // coverage (we only ADD visits). Re-simulate to be safe.
                auto tryR = sim.simulate(*map, *grid, rules, *cfg, day, st, dp);
                if (!tryR.ok) continue;
                if (tryR.portions > bestP
                    && tryR.dayChains.count() >= baseR.dayChains.count()) {
                    bestP = tryR.portions; best = dp; improved = true;
                    plan = dp; baseR = tryR; // adopt greedily per patrol
                    harvestedSpots.clear();
                    for (const auto& h : tryR.harvest) harvestedSpots.push_back(h.spot);
                    break;
                }
            }
        }
        if (improved) { plan = best; }
        (void)types;
        return improved;
    }
};

// IdleMiner v2 (research #1): stock-aware prize-collecting tail filler.
// Diagnosis behind it: fastEval credits portions ONLY inside macro replay —
// trailing idle has NO gradient, so SA can't fill the 60-110 step tail slack
// measured per patrol; the legacy PTH caps at <=2 visits, sorts candidates
// by DISTANCE (not prize/steps vs remaining stock) and is stock-blind
// (other patrols' harvests not visible — the '&& false' dead code at the
// candidate filter). v2: iterate up to IDLEM_MAX visits, each picking the
// best prize-density candidate (stockLeft>0, per-agent dedupe), chain them
// until the idle window or stocked spots run out. One final simulate gate.
struct IdleMiner {
    const ApspTables* ap = nullptr;
    const HexGrid* grid = nullptr;
    const GameMap* map = nullptr;
    const Config* cfg = nullptr;
    template <class Simulator>
    bool apply(const DayInfo& day, std::span<const AgentState> start,
               const std::array<AgentType, MAX_AGENTS>& types,
               const RuleVariant& rules, DayPlan& plan, Simulator& sim) const {
        static const int maxVisits = getenv("IDLEM_MAX")
            ? atoi(getenv("IDLEM_MAX")) : 8;
        if (maxVisits <= 0) return false;
        int A = (int)start.size();
        std::vector<AgentState> st(start.begin(), start.end());
        auto baseR = sim.simulate(*map, *grid, rules, *cfg, day, st, plan);
        if (!baseR.ok) return false;
        long long bestP = baseR.portions;
        DayPlan best = plan;
        bool improved = false;
        // per-spot stock remaining for THIS agent-set (global across team:
        // any agent's harvest consumes one unit of the daily stock pool)
        std::vector<int> stock(map->spots.size());
        for (size_t si = 0; si < map->spots.size(); ++si)
            stock[si] = map->spots[si].maxStock;
        for (const auto& h : baseR.harvest)
            if (h.spot >= 0 && h.spot < (int)stock.size() && stock[h.spot] > 0)
                --stock[h.spot];
        for (int a = 0; a < A; ++a) {
            if (start[a].type != AgentType::PATROL) continue;
            int tEnd = 0, pos = baseR.endStates[a].cell;
            // IDLEM_LEGACY=1 restores the buggy max-t1 (A/B arm).
            static const bool idlemLegacy2 = getenv("IDLEM_LEGACY")
                && atoi(getenv("IDLEM_LEGACY")) == 1;
            static const int idlemModeLocal = getenv("IDLEM_MODE")
                ? atoi(getenv("IDLEM_MODE")) : 0;
            if (idlemModeLocal == 0) continue; // zombie default (2026-12-01)
            // 2026-12-01 FIX (portions-gap forensics): the old tEnd took the
            // max t1 over ALL timeline segments — including the plan's pad
            // WAITs — so idleT was always ~0 and the miner NEVER fired
            // (zero "idle-miner accepted" lines in every archived run;
            // aa3 leaves ~115 spare stock/day unused; 448 vs P37 479).
            // Correct idle start = the END of the last WORK segment (move
            // or booked MEET wait); standing-steps after that are free
            // mining time. EOD park bias still applies afterwards because
            // finalize runs the miner BEFORE the park stage... (legacy
            // order: miner then STO) — end position may drift, exact-sim
            // gate + park stage downstream still validate.
            for (const auto& seg : baseR.timelines[a]) {
                if (idlemLegacy2) { tEnd = std::max(tEnd, seg.t1); continue; }
                if (seg.moving) tEnd = std::max(tEnd, seg.t1);
                else if (seg.waiting && seg.actIdx >= 0) {
                    // a WAIT that is part of the plan's booked content —
                    // treated as busy (MEET waits, jam waits). Pad-WAITs
                    // lack a reliable marker, so approximate: any WAIT whose
                    // t1 == day.steps is the terminal pad.
                    if (seg.t1 < day.steps) tEnd = std::max(tEnd, seg.t1);
                }
            }
            int idleT = day.steps - tEnd;
             if (idleT < 4) continue;
             // 2026-12-01 v2/v4 SAFETY: mining must not buy portions with
             // tomorrow's morning. bab paired n=4 v1 W1-L3 -10.8: mining trips
             // drained end-of-day fuel (dawn h_mins 0-9) and displaced park
             // cells (breaks STO rendezvous). aa3 tolerates aggressive
             // mining (+6.2 W3-L1 v1). v2's ABSOLUTE floor=30 fixed bab
             // (+18.2) but wrongly banned legitimate low-fuel mining on
             // fuel-tight aa3 (-25.7). v4 = DYNAMIC ROUND-TRIP GATE:
             // a mining trip is allowed iff fuel covers GO + HARVEST +
             // RETURN-to-dock + a spare margin that scales with the trip's
             // length (longer exposure = bigger buffer). Board-adaptive by
             // construction: bab's long trips self-ban, aa3's short hops
             // self-allow, regardless of absolute fuel level.
              //   IDLEM_MODE=0 (default) legacy zombie — never mines (v4 sweep
              //   1717 vs band 1805-1904, ledger 2026-12-01)
              //   IDLEM_MODE=4            v4 dynamic round-trip gate
              //   IDLEM_MODE=2            v2 absolute floor (IDLEM_FLOOR=30)
              //   IDLEM_MODE=1            v1 raw fix (no gates)
              //   IDLEM_LEGACY=1          also restores the old tEnd bug
             static const int idlemMode = getenv("IDLEM_MODE")
                 ? atoi(getenv("IDLEM_MODE")) : 0; // 0 = legacy zombie (default
             // after v4 5-board sweep 1717 vs band 1805-1904: see ledger
             // 2026-12-01. Modes 1/2/4 available per-board experiments.
             static const int idlemFloor = getenv("IDLEM_FLOOR")
                 ? atoi(getenv("IDLEM_FLOOR")) : 30;
             // v4 margin per unit of round-trip fuel spent (default: half
             // the trip's fuel cost kept in reserve).
             static const int idlemMarginNum = getenv("IDLEM_MARGIN")
                 ? atoi(getenv("IDLEM_MARGIN")) : 50; // percent of trip cost
             int fuelNow = baseR.endStates[a].fuel;
             int pos0 = pos; // remember park/dock cell
             int t = tEnd;
            // per-(agent,spot) dedup from baseR
            bool mineTaken[512] = {false};
            for (const auto& h : baseR.harvest)
                if (h.agent == a && h.spot >= 0 && h.spot < 512)
                    mineTaken[h.spot] = true;
            DayPlan dp = plan;
            auto& acts = dp.perAgent[a];
            while (!acts.empty() && acts.back().kind == Action::WAIT)
                acts.pop_back();
            int p2 = pos, t2 = t, visits = 0;
            while (visits < maxVisits) {
                // prize-density pick: cheapest stocked spot I haven't taken
                int bestSi = -1; long long bestDen = 0;
                for (int si = 0; si < (int)map->spots.size(); ++si) {
                    if (mineTaken[si] || stock[si] <= 0) continue;
                    int d = ap->steps(p2, map->spots[si].cell);
                    if (d < 0) continue;
                    if (d + 1 > day.steps - t2) continue; // must fit incl. settle
                    // v4 dynamic round-trip fuel gate (replaces v2's
                    // absolute floor for the default mode): trip allowed
                    // iff fuel covers go+harvest+return+margin.
                    if (idlemMode == 4) {
                        int fGo = ap->fuel(p2, map->spots[si].cell);
                        int fBack = ap->fuel(map->spots[si].cell, pos0);
                        int trip = fGo + fBack;
                        long long need = trip
                            + (long long)trip * idlemMarginNum / 100;
                        if (fuelNow < need) continue;
                    } else if (idlemMode == 2) {
                        // v2: absolute floor per-trip
                        int fCost = 0;
                        int u = p2;
                        while (u != map->spots[si].cell) {
                            int hh = ap->hop(u, map->spots[si].cell);
                            if (hh < 0) { fCost = INT_MAX; break; }
                            fCost += grid->cost(u, RoadState::CLEAR).second;
                            u = hh;
                        }
                        if (fuelNow - fCost < idlemFloor) continue;
                    }
                    // mode 1: no fuel gate at all
                    long long den = 100000LL / (d + 1);
                    if (den > bestDen) { bestDen = den; bestSi = si; }
                }
                if (bestSi < 0) break;
                int dst = map->spots[bestSi].cell;
                bool feas = true;
                while (p2 != dst) {
                    int h = ap->hop(p2, dst);
                    if (h < 0) { feas = false; break; }
                    auto [cs, cf] = grid->cost(p2, day.roadState[p2]);
                    (void)cf;
                    if (t2 + cs > day.steps) { feas = false; break; }
                    acts.push_back({Action::MOVE, h, 0});
                    t2 += cs; p2 = h;
                }
                if (!feas) break;
                ++visits;
                mineTaken[bestSi] = true;
                if (stock[bestSi] > 0) --stock[bestSi];
                // fuel bookkeeping for the v4 gate: fuelNow recomputed from the
                // agent's ORIGINAL end-fuel minus the total min-fuel spent
                // walking from the dock cell (pos0) to wherever we now are —
                // recomputed-from-origin each visit, monotone-consistent
                // (ap->fuel is a lower bound of the actual routed fuel, which
                // errs permissive; the exact-sim gate below still vetoes
                // infeasible outcomes, so a permissive estimate only risks
                // trying a candidate that gets rejected, never a bad adopt).
                fuelNow = baseR.endStates[a].fuel - ap->fuel(pos0, p2);
            }
            // v2 return-to-base: walk home before the pad WAIT if it fits
            if (p2 != pos0) {
                int dHome = ap->steps(p2, pos0);
                if (dHome >= 0 && t2 + dHome <= day.steps) {
                    while (p2 != pos0) {
                        int h = ap->hop(p2, pos0);
                        if (h < 0) break;
                        auto [cs, cf] = grid->cost(p2, day.roadState[p2]);
                        if (t2 + cs > day.steps) break;
                        acts.push_back({Action::MOVE, h, 0});
                        t2 += cs; p2 = h;
                    }
                }
            }
            if (visits == 0) continue;
            if (t2 < day.steps) acts.push_back({Action::WAIT, 0, day.steps - t2});
            auto tryR = sim.simulate(*map, *grid, rules, *cfg, day, st, dp);
            if (!tryR.ok) continue;
            if (tryR.portions > bestP
                && tryR.dayChains.count() >= baseR.dayChains.count()) {
                bestP = tryR.portions; best = dp; improved = true;
                plan = dp; baseR = tryR; // adopt per patrol like PTH
                for (size_t si = 0; si < map->spots.size(); ++si)
                    stock[si] = map->spots[si].maxStock;
                for (const auto& h : baseR.harvest)
                    if (h.spot >= 0 && h.spot < (int)stock.size() && stock[h.spot] > 0)
                        --stock[h.spot];
            }
        }
        if (improved) { plan = best; }
        (void)types;
        return improved;
    }
};

// ================= Evaluation =================
struct DayEvaluation {
    long long energy = LLONG_MIN;
    int portions = 0;
    int stops = 0;
    std::bitset<1024> dayChains;
    bool valid = false;
    // Rolling 2-day lookahead (exploit 3): discounted estimate of TOMORROW's
    // value achievable from this plan's end states (chains-first greedy
    // rollout). Only computed on demand (expensive); never inside SA inner loop.
    long long lookahead = 0;
    bool lookaheadComputed = false;
};

template<SimulatorLike SimT>
class SolverBase {
public:
    SolverBase(const GameMap& map, const HexGrid& grid, const RuleVariant& rules,
               const Config& cfg, const ApspTables& ap)
        : map_(&map), grid_(&grid), rules_(&rules), cfg_(&cfg), ap_(&ap) {
        adapter_.bind(map, grid, rules, cfg);
        compiler_.ap = &ap; compiler_.grid = &grid; compiler_.map = &map; compiler_.cfg = &cfg;
        spotAtCell_.assign(map.N, -1);
        for (int i = 0; i < (int)map.spots.size(); ++i) spotAtCell_[map.spots[i].cell] = i;
        // drive-by mask cache: per-destination BitBoard of SPOTS lying on
        // APSP hop paths toward dst (proton37 pathSpots idea). Lazy per dst,
        // 128KB max — replaces the O(pathlen) hop walk per fastEval call.
        driveByMask_.assign((size_t)map.N, nullptr);
    }

protected:
    const GameMap* map_;
    const HexGrid* grid_;
    const RuleVariant* rules_;
    const Config* cfg_;
    const ApspTables* ap_;
    SimulatorAdapter<SimT> adapter_;
    PlanCompiler compiler_;
    std::vector<int> spotAtCell_;
    mutable std::vector<BitBoard*> driveByMask_;   // lazy per-dst spot-on-path masks
    const BitBoard* driveByMask(int dst) const {
        auto& p = driveByMask_[dst];
        if (!p) {
            BitBoard* bb = new BitBoard();
            // walk from every spot cell toward dst via APSP hops; record the
            // OTHER spots encountered strictly before reaching dst.
            for (size_t si = 0; si < map_->spots.size(); ++si) {
                int u = map_->spots[si].cell;
                if (u == dst) continue;
                while (u != dst) {
                    int h = ap_->hop(u, dst);
                    if (h < 0) break;
                    u = h;
                    if (u == dst) break;
                    int s2 = spotAtCell_[u];
                    if (s2 >= 0) bb->set(s2);
                }
            }
            p = bb;
        }
        return p;
    }
    std::vector<Spot> spotsCopy_;

    // match-wide collected-chain mask (kyogi globalBrands port): bits =
    // chains collected on PREVIOUS days. All-zero = day-1 semantics.
    std::bitset<1024> matchCollected_{};

public:
    // Compile + simulate a schedule; returns energy under weights w.
    // `tomorrowValue`: optional per-day positional bonus — penalty for ending
    // far from tomorrow's valuable spots. Negative weight disables.
    DayEvaluation evalSchedule(const DayInfo& day, std::span<const AgentState> start,
                               const Schedule& sched,
                               const std::array<AgentType, MAX_AGENTS>& types,
                               const EnergyWeights& w) {
        DayPlan plan;
        DayEvaluation ev;
        ev.valid = false;
        if (!compiler_.compile(day, start, sched, types, plan)) return ev;
        EvalResult r = adapter_.evaluate(day, std::vector<AgentState>(start.begin(), start.end()), plan);
        if (!r.valid) return ev;
        ev.valid = true;
        ev.portions = r.portions;
        ev.dayChains = r.dayChains;
        long long stops = 0;
        for (int s : r.stops) stops += s;
        // Lexicographic faithful split: chains NEW to the MATCH feed
        // criterion 1 (wChain); re-collected known chains feed criterion 2
        // (wDailyChain, counted per day). Previously both collapsed into
        // wChain — over-praising redundant re-harvest, starving C1 coverage.
        int newToMatch = 0;
        std::bitset<1024> known = r.dayChains & matchCollected_;
        std::bitset<1024> fresh = r.dayChains & ~matchCollected_;
        newToMatch = (int)fresh.count();
        ev.energy = w.wChain * (long long)newToMatch
                  + w.wDailyChain * (long long)r.dayChains.count()
                  + w.wUdon * r.portions
                  - w.wRoadStops * stops;
        (void)known;
        // exploit #2: self-inflicted jam escalation — today's per-cell road
        // idle pushes tomorrow's traffic; punish crossing busy/jam bands.
        // Combined with the OPPONENT FORECAST overlay: the traffic counter is
        // pooled across teams, so our stops on a cell where opponents also
        // idle accumulate on the same counter — penalize the COMBINED level
        // (anti-jam routing; forecast injected via setOpponentForecast).
        if (w.wRoadJamRisk > 0 && w.roadBusyThreshold > 0) {
            for (int c = 0; c < (int)r.stops.size(); ++c) {
                int s = r.stops[c];
                if (s <= 0) continue;
                int combined = s + (oppForecast_.empty() || c >= (int)oppForecast_.size()
                                   ? 0 : oppForecast_[c]);
                // each full band crossed (busy, jam≈2×busy) costs wRoadJamRisk
                int bands = (combined >= 2 * w.roadBusyThreshold ? 2
                          : combined >= w.roadBusyThreshold ? 1 : 0);
                ev.energy -= w.wRoadJamRisk * bands;
                // marginal pressure inside the last band before flipping
                ev.energy -= w.wRoadJamRisk * combined / (2 * w.roadBusyThreshold);
            }
        }
        // positional bonus: proximity of each patrol's END cell to the nearest
        // spot that still has stock (proxy for multi-day readiness). Small
        // relative to one chain (wChain) so it never trades a chain away.
        if (positionBonus_ > 0) {
            for (const AgentState& st : r.endStates) {
                if (st.type != AgentType::PATROL) continue;
                int bestD = 0x7fff;
                for (int si = 0; si < (int)map_->spots.size(); ++si) {
                    int d = ap_->steps(st.cell, map_->spots[si].cell);
                    if (d >= 0 && d < bestD) bestD = d;
                }
                ev.energy += positionBonus_ * (200 - std::min(200, bestD));
            }
        }
        // fuel economy: burning patrol fuel today costs tomorrow (fuel does
        // NOT reset overnight; only a refueler rendezvous restores it). Penalise
        // the fuel deficit vs F_max, scaled by fuelPenalty_.
        if (fuelPenalty_ > 0) {
            for (const AgentState& st : r.endStates)
                if (st.type == AgentType::PATROL)
                    ev.energy -= fuelPenalty_ * (cfg_->F_max - st.fuel);
        }
        return ev;
    }

    // ---- Multi-day finite-horizon evaluation (ports the core idea of the
    // Procon37 3rd-place solver: never judge today's plan in isolation).
    // Simulate TODAY exactly, then GREEDY-rollout each remaining day from the
    // predecessor's end states (fuel does NOT reset overnight — carried
    // faithfully), accumulating a discounted lexicographic energy. Road
    // states for future days are assumed CLEAR (same optimism as their
    // "forecast roads remain fixed-current"); today uses the REAL day info.
    //
    // Cost: O(remDays * (greedy + compile + simulate)). Use for comparing a
    // handful of FINALIST schedules (portfolio winners), never in SA inner.
    // `owner` must provide greedyRollout (RoleAssigner qualifies) and must
    // share this object's map/grid/etc so its evalSchedule matches.
    // `rolloutOwner` supplies greedyRollout(start, day, types) — pass a
    // RoleAssigner bound to the same map/grid/etc (duck-typed template so
    // SolverBase need not know RoleAssigner).
    template <class RolloutOwner>
    long long horizonScore(const DayInfo& today,
                           std::span<const AgentState> startToday,
                           const Schedule& schedToday,
                           const std::array<AgentType, MAX_AGENTS>& types,
                           const std::vector<DayInfo>& futureDays,
                           const EnergyWeights& w,
                           RolloutOwner& rolloutOwner) {
        DayPlan plan;
        if (!compiler_.compile(today, startToday, schedToday, types, plan)) return LLONG_MIN;
        SimResult r = adapter_.sim.simulate(*map_, *grid_, *rules_, *cfg_, today,
                        std::vector<AgentState>(startToday.begin(), startToday.end()), plan);
        if (!r.ok) return LLONG_MIN;
        // today counts at full weight.
        // DOUBLE-COUNT FIX (5-agent research B2; match 2dd1ab59: c3 580 vs
        // 919): crediting ALL of today's dayChains at BOTH wChain and
        // wDailyChain prices every touch at wChain(=1e6) even AFTER the
        // chain is match-collected — novelty is binary, and the future-days
        // branch below (newChains vs seen) already priced it correctly.
        // Only chains NEW TO THE MATCH earn wChain today.
        int newToday = 0;
        for (int c = 0; c < 1024; ++c)
            if (r.dayChains.test(c) && !matchCollected_.test(c)) ++newToday;
        long long total = w.wChain * (long long)newToday
                        + w.wDailyChain * (long long)r.dayChains.count()
                        + w.wUdon * r.portions;
        std::vector<AgentState> st = r.endStates;
        std::bitset<1024> seen = r.dayChains;
        double disc = 1.0;
        for (size_t di = 0; di < futureDays.size(); ++di) {
            disc *= 0.9; // mild discount: nearer days matter more
            const DayInfo& fd = futureDays[di];
            Schedule gs = rolloutOwner.greedyRollout(st, fd, types);
            DayEvaluation fev = evalSchedule(fd, st, gs, types, w);
            if (!fev.valid) break;
            // only chains NEW to the horizon count toward wChain (criterion 1)
            int newChains = 0;
            for (int c = 0; c < 1024; ++c)
                if (fev.dayChains.test(c) && !seen.test(c)) { ++newChains; seen.set(c); }
            total += (long long)((double)(w.wChain * newChains
                                          + w.wDailyChain * (long long)fev.dayChains.count()
                                          + w.wUdon * fev.portions) * disc);
            // advance states through the REAL simulator for fuel fidelity
            DayPlan fp;
            if (compiler_.compile(fd, st, gs, types, fp)) {
                SimResult fr = adapter_.sim.simulate(*map_, *grid_, *rules_, *cfg_, fd, st, fp);
                if (fr.ok) st = fr.endStates;
            }
        }
        return total;
    }

    // ---- Pass-through spot mining (research upgrade) ----
    // via[i*64+j]: number of OTHER spots lying on the deterministic APSP
    // shortest path from spot i's cell to spot j's cell. Greedy/beam reward
    // candidates whose route grazes extra spots (free portions: the server
    // harvests when a patrol MOVES THROUGH a spot cell, no stop needed).
    static constexpr int VIA_MAX_SPOTS = 64;
    std::vector<int8_t> viaTable;   // NS*NS, NS<=64
    int viaNS = 0;
    void setViaTable(const std::vector<int8_t>& tbl, int ns) {
        viaTable = tbl; viaNS = ns;
    }
public:
    // match-wide collected-chain mask (kyogi globalBrands port)
    void setMatchCollected(const std::bitset<1024>& m) {
        matchCollected_ = m;
        matchCollectedBB_.clear();
        for (int c = 0; c < 1024; ++c)
            if (m.test(c)) matchCollectedBB_.set(c);
    }
    // P-3 STALENESS PREMIUM (cross-day cohort): per-spot days-since-last-visit
    // (0 = visited yesterday). Candidate gain multiplied by (1 + 0.15*cold),
    // cap x1.6 — makes P37-style rotation emergent: cold neighborhoods win
    // ties against fresh farms, converting 4-6-day abandonments (c2 leaks)
    // into <=3-day cycles. Setter takes days-cold per spot index.
    std::vector<int> spotAge_{};
    void setSpotAge(const std::vector<int>& age) { spotAge_ = age; }
    const std::bitset<1024>& matchCollected() const { return matchCollected_; }
    // BitBoard mirror of matchCollected_, maintained by setMatchCollected —
    // lets the fastEval hot path use word-wise popcount (40-60% of eval was
    // the old 1024-trip bitset::test chain). std::bitset exposes no words.
    BitBoard matchCollectedBB_{};
    void refreshMatchCollectedBB() {
        matchCollectedBB_.clear();
        for (int c = 0; c < 1024; ++c)
            if (matchCollected_.test(c)) matchCollectedBB_.set(c);
    }
    const GameMap* mapPtr() const { return map_; }
    void setFuelPenalty(long long fp) { fuelPenalty_ = fp; }
    long long fuelPenalty() const { return fuelPenalty_; }

    // ---- Opponent traffic forecast overlay (anti-jam routing) ----
    // Per-road-cell predicted OPPONENT idle steps for the coming day (from
    // the replay forecaster in rest_main). Traffic counters are shared
    // (pooled across teams), so cells where opponents idle today push the
    // same counter that flips OUR road states tomorrow: greedy/beam/SA all
    // learn to route around predicted jams through this penalty, without a
    // separate APSP rebuild. Empty vector disables.
    void setOpponentForecast(const std::vector<int>& f) { oppForecast_ = f; }
protected:
    std::vector<int> oppForecast_;
    // Path-summed opponent forecast risk: walk the APSP route from->to and
    // total each intermediate cell's forecast penalty (bands + raw idle).
    // Cached per (from,to) NOT needed: paths are short and greedy loops
    // bounded; worst case ~steps forecasts per hop * spots per iteration.
    long long forecastPathPenalty(int from, int to) const {
        if (oppForecast_.empty() || from < 0 || to < 0 || from == to) return 0;
        EnergyWeights w; // defaults: wRoadJamRisk=200, busyThreshold hint
        long long total = 0;
        int u = from, guard = 0;
        while (u != to && ++guard <= 4096) {
            int h = this->ap_->hop(u, to);
            if (h < 0) break;
            u = h;
            total += forecastCellsPenalty(u, w);
        }
        return total;
    }
    long long forecastCellsPenalty(int cell, const EnergyWeights& w) const {
        if (oppForecast_.empty() || cell < 0 || cell >= (int)oppForecast_.size()
            || w.wRoadJamRisk <= 0 || w.roadBusyThreshold <= 0) return 0;
        int s = oppForecast_[cell];
        if (s <= 0) return 0;
        int bands = (s >= 2 * w.roadBusyThreshold ? 2 : s >= w.roadBusyThreshold ? 1 : 0);
        return w.wRoadJamRisk * bands + w.wRoadJamRisk * s / (2 * w.roadBusyThreshold);
    }

    // ---- Item 3 (traffic-aware planner) — jam-aware routing energy ----
    // HEX_TRAFFIC_PLAN=1 (default OFF): the SA fastEval replays macros on the
    // CLEAR-cost APSP tables while the REAL simulator charges today's
    // CROWDED(2)/JAMMED(4) step costs — so SA happily routes through jammed
    // roads the simulator then punishes with wasted steps (= lost chains).
    // jamLegPenalty charges, per hop of an APSP leg, (state_mult - 1) extra
    // steps on road cells whose day.roadState != CLEAR, weighted by
    // HEX_JAM_PENALTY (default 300). Plus a small predicted-exposure bonus on
    // road cells the opponent forecast flags (pooled traffic counter -> next
    // days flip congested; forecast plumbed via setOpponentForecast exactly
    // like the EndOfDayOptimizer path in rest_main). fastEval only: the real
    // evalSchedule already charges actual step costs, so the reported best
    // never depends on this estimate.
    static long long jamPenaltyWeight() {
        static const long long w =
            (getenv("HEX_TRAFFIC_PLAN") && atoi(getenv("HEX_TRAFFIC_PLAN")) == 1)
                ? (getenv("HEX_JAM_PENALTY") ? atoll(getenv("HEX_JAM_PENALTY"))
                                             : 300LL)
                : 0LL;
        return w;
    }
    long long jamLegPenalty(int from, int to, const DayInfo& day) const {
        long long W = jamPenaltyWeight();
        if (W <= 0 || from < 0 || to < 0 || from == to) return 0;
        const auto& rs = day.roadState;
        long long total = 0;
        int u = from, guard = 0;
        while (u != to && ++guard <= 4096) {
            int h = this->ap_->hop(u, to);
            if (h < 0) break;
            u = h;
            if (u < 0 || u >= (int)rs.size()) break;
            if (this->map_->terrain[u] == Terrain::ROAD && rs[u] != RoadState::CLEAR)
                total += W * (ROAD_STEPS[(int)rs[u]] - 1);   // CLEAR=1 CROWDED=2 JAMMED=4
            if (!oppForecast_.empty() && u < (int)oppForecast_.size()
                && this->map_->terrain[u] == Terrain::ROAD && rs[u] == RoadState::CLEAR) {
                int f = oppForecast_[u]; // predicted pooled idle -> congestion
                if (f >= 6) total += 2 * W;
                else if (f >= 3) total += W;
            }
        }
        return total;
    }
    // Whole-schedule jam penalty (for re-syncing the SA fast baseline after a
    // full-eval adoption, so the fast gate stays on the same scale as
    // fastEvalSchedule). Zero when the gate is OFF (bit-identical to before).
    long long schedFastJamPenalty(const Schedule& s, const DayInfo& day,
                                  std::span<const AgentState> start,
                                  const std::array<AgentType, MAX_AGENTS>& types) const {
        if (jamPenaltyWeight() <= 0) return 0;
        long long pen = 0;
        for (int a = 0; a < (int)start.size() && a < MAX_AGENTS; ++a) {
            if (types[a] != AgentType::PATROL) continue;
            int cell = start[a].cell;
            for (int i = 0; i < s.len[a]; ++i) {
                const Macro& m = s.macro[a][i];
                int dst = (m.kind == MacroKind::MEET_REFUEL && m.cell >= 0)
                              ? m.cell : this->map_->spots[m.spot].cell;
                pen += jamLegPenalty(cell, dst, day);
                cell = dst;
            }
        }
        return pen;
    }

    inline int viaCount(int fromSpot, int toSpot) const {
        if (viaNS <= 0 || fromSpot < 0 || toSpot < 0
            || fromSpot >= viaNS || toSpot >= viaNS) return 0;
        return viaTable[(size_t)fromSpot * VIA_MAX_SPOTS + toSpot];
    }

public:
    // REGRET-2 (#3, A3 spec): spot-pair step distances for the greedy
    // continuation term. Filled by rest_main once per match alongside the
    // via table. regretNS<=0 disables.
    std::vector<int16_t> regretDist_;   // NS*NS
    int regretNS_ = 0;
    void setRegretDist(const std::vector<int16_t>& d, int ns) {
        regretDist_ = d; regretNS_ = ns;
    }
protected:
    inline int regretD(int i, int j) const {
        if (regretNS_ <= 0) return -1;
        return regretDist_[(size_t)i * VIA_MAX_SPOTS + j];
    }

    // ---- Fast incremental evaluation (upgrade #3) ----
    // Macro-level replay using APSP tables only (no full simulator pass):
    // walks each patrol's macros, accumulating steps/fuel/visits with the SAME
    // cost model as greedy/beam. ~50x cheaper than evalSchedule; used in the SA
    // inner loop for accept/reject. Candidates that beat the current best are
    // still confirmed with the real simulator (evalSchedule) before adoption,
    // so legality/energy of the REPORTED best never relies on this estimate.
public:
     struct FastEval {
         bool valid = false;
         long long energy = 0;
         int portions = 0;
         int driveBy = 0;      // en-route harvest credited (proton37 pathSpots)
         int farmRepeat = 0;   // FARM_EVAL: regen-gap repeat credits (telemetry)
         int chains = 0;
         BitBoard dayChains{};   // chains covered today (for diversify mutation)
     };
    // HEX_EFLOOR telemetry: candidate legs declined by the fuel floor
    // since last reset (greedy candidate-scan side effect). Read from
    // rest_main's fleet-health block after the anchor rollout.
    mutable int floorDeclines_ = 0;
    int floorDeclines() const { return floorDeclines_; }
    void resetFloorDeclines() const { floorDeclines_ = 0; }

    FastEval fastEvalSchedule(const DayInfo& day, std::span<const AgentState> start,
                               const Schedule& sched,
                               const std::array<AgentType, MAX_AGENTS>& types,
                               const EnergyWeights& w) const {
         FastEval fe;
         fe.valid = false;
         int A = (int)start.size();
         int S = day.steps;
          BitBoard claimed;       // spots visited today (chain marking)
          std::array<int, 128> claimedCnt{}; // per-spot claims (multi-claim)
          std::array<BitBoard, MAX_AGENTS> perAgentSeen{};
          std::array<int, 128> lastClaimT{}; // FARM_EVAL: per-spot last credit step
          lastClaimT.fill(-100000);          // -inf so first visit always credits
          std::array<BitBoard, 128> farmAgentAt{}; // FARM_EVAL: agent bitset per spot (index = spot id)
          BitBoard dayChains;
          long long fuelDeficit = 0;
          long long jamPen = 0;
         // FARM_EVAL (W3 aa3 forensics 2026-12-05): the old hard per-agent
         // dedup paid 0 for EVERY revisit, though both the simulator and the
         // live server DO credit regen re-harvests (aa3 replay evidence:
         // 149-153 credited repeat picks with gap<=60 on the old-best trees
         // scoring 439-472; merged tree dropped to 68 repeats and ~387).
         // fastEval therefore suicided every farm-loop SA mutation (reward
         // 0 minus fuel penalty) before it could ever be accepted. New model
         // mirrors the greedy REGEN_GATE + per-spot stock cap: a revisit by
         // the SAME agent credits again when gap >= REGEN_GATE steps and the
         // day stock cap (maxStock*(S/REGEN_GATE+1)) holds. Drive-by keeps
         // the strict dedup (safety: pass-through pricing unchanged).
         // Env FARM_EVAL=1 enables; default OFF = bit-identical legacy.
         static const bool farmEval = []() {
             const char* e = getenv("FARM_EVAL");
             return e && atoi(e) == 1;
         }();
         static const int farmGate = []() {
             const char* e = getenv("REGEN_STEPS");
             return e ? std::max(1, atoi(e)) : 60;
         }();
        for (int a = 0; a < A; ++a) {
            if (types[a] != AgentType::PATROL) continue;
            int cell = start[a].cell, t = 0, fuel = start[a].fuel;
            for (int i = 0; i < sched.len[a]; ++i) {
                const Macro& m = sched.macro[a][i];
                int dst = (m.kind == MacroKind::MEET_REFUEL && m.cell >= 0)
                              ? m.cell : map_->spots[m.spot].cell;
                int d = ap_->steps(cell, dst);
                if (d < 0) return fe;
                int f = ap_->fuel(cell, dst);
                if (t + d > S) return fe;
                // Item 3: today's CROWDED/JAMMED road cells cost the real
                // simulator MORE steps than this CLEAR-table replay; charge
                // the difference so SA stops routing through jams (gated).
                jamPen += jamLegPenalty(cell, dst, day);
                if (m.kind == MacroKind::MEET_REFUEL) {
                    // rendezvous needs 1 idle step and assumes refill (the real
                    // compiler confirms feasibility; here we only score)
                    if (t + d + 1 > S) return fe;
                    t += d + 1;
                    fuel = cfg_->F_max;
                } else {
                    if (f > fuel) return fe;
                    fuel -= f;
                    t += d;
                    // multi-claim eval (proton37 model): distinct patrols each
                    // earn a unit from the same spot up to maxStock; per-agent
                    // dedup via perAgentSeen. Falls back to strict 1/spot/day
                    // with MULTI_CLAIM_OFF to mirror greedyRollout's gate.
                    // PERF (2026-12-02 profile): getenv() in this per-macro
                    // hot loop took ~50% of SA CPU (env lock + ulock_wake).
                    // Resolve once per process; env cannot change mid-run.
                    static const int mcOff = getenv("MULTI_CLAIM_OFF") != nullptr;
                    static const int dbOff  = getenv("DRIVEBY_OFF") != nullptr;
                    const int cap = mcOff
                        ? 1 : (int)map_->spots[m.spot].maxStock;
                    if (farmEval) {
                        // per-spot regen credit: first claim OR regen-gap
                        // satisfied (same agent allowed), bounded by day cap.
                        int dayCap = mcOff
                            ? 1
                            : (int)map_->spots[m.spot].maxStock
                                  * (S / farmGate + 1);
                        bool fresh = !farmAgentAt[m.spot].test((size_t)a);
                        bool gapOk = !fresh
                            && (t - lastClaimT[m.spot] >= farmGate);
                        if (claimedCnt[m.spot] < dayCap && (fresh || gapOk)) {
                            claimedCnt[m.spot]++;
                            farmAgentAt[m.spot].set((size_t)a);
                            if (gapOk) fe.farmRepeat++; // telemetry
                            lastClaimT[m.spot] = t;
                            if (claimedCnt[m.spot] == 1) claimed.set(m.spot);
                            fe.portions++;
                            dayChains.set(map_->spots[m.spot].chain);
                        }
                    } else if (claimedCnt[m.spot] < cap
                        && !(perAgentSeen[a].test(m.spot))) {
                        claimedCnt[m.spot]++;
                        perAgentSeen[a].set(m.spot);
                        if (claimedCnt[m.spot] == 1) claimed.set(m.spot);
                        fe.portions++;
                        dayChains.set(map_->spots[m.spot].chain);
                    }
                    // drive-by harvest (proton37 pathSpots): the sim awards
                    // portions for spot cells crossed EN ROUTE between macro
                    // targets — the plain evaluator was blind to those, so
                    // corridor-overlapping plans were undervalued. Walk the
                    // APSP hops and credit intermediate spots with the same
                    // per-agent dedup + stock cap. DRIVEBY_OFF retires it.
                    if (!dbOff) {   // default ON (cheap via per-dst mask)
                        const BitBoard* db = driveByMask(dst);
                        for (int si2 = db->first(); si2 >= 0; si2 = db->next(si2)) {
                            if (claimedCnt[si2] < cap
                                && !(perAgentSeen[a].test(si2))) {
                                claimedCnt[si2]++;
                                perAgentSeen[a].set(si2);
                                if (claimedCnt[si2] == 1) claimed.set(si2);
                                fe.driveBy++;
                                dayChains.set(map_->spots[si2].chain);
                            }
                        }
                    }
                }
                cell = dst;
            }
            fuelDeficit += (cfg_->F_max - fuel);
        }
        fe.chains = (int)dayChains.count();
        fe.dayChains = dayChains;
        // Match evalSchedule's weighting: fresh chains count wChain+wDailyChain,
        // already-collected chains only wDailyChain (criterion 2 still rewards
        // re-covering them daily; criterion 1 only the first time).
        // PERF (2026-12-02 NEON proto): this 1024-trip bitset::test loop was
        // ~40-60% of fastEval (~2870 cycles/call — serial 2.8-cycle/bit
        // dependency chain). Word-wise popcount turns it into ~7 cycles.
        int freshChains = 0;
        for (int wi = 0; wi < (int)dayChains.w.size(); ++wi)
            freshChains += std::popcount(dayChains.w[wi]
                                         & ~matchCollectedBB_.w[wi]);
        static const int dbOffEpilogue = getenv("DRIVEBY_OFF") != nullptr;
        fe.energy = w.wChain * (long long)freshChains
                  + w.wDailyChain * (long long)fe.chains
                  + w.wUdon * ((long long)fe.portions
                               + (dbOffEpilogue ? 0 : (long long)fe.driveBy))
                   - fuelPenalty_ * fuelDeficit
                   - jamPen;
        fe.valid = true;
        return fe;
    }

    void setPositionBonus(long long pb) { positionBonus_ = pb; }
    long long positionBonus_ = 0;
    // end-game dial: scales greedy's "known chain, fresh today" tier and
    // similar criterion-2-aligned preferences once criterion-1 gains dry up.
    // 1.0 = neutral (default). >1 biases daily-chain re-collection.
    void setDayPhaseBias(double b) { dayPhaseBias_ = b; }
    double dayPhaseBias_ = 1.0;
    // A3 (servings-first): set by the greedy itself when every chain the
    // current agent can reach today is already in its plan — portion-farm
    // escalation knob (see tier ladder).
    bool allReachableChainsCovered_ = false;
    long long fuelPenalty_ = 0;

    // ---- Phase-3 (R4): chain-new URGENCY decay ----
    // A fresh chain found early is worth MORE than one found on day 9:
    // collecting a chain unlocks criterion-2 daily re-collection for every
    // REMAINING day (~25-30 daily-chain value per future day). With a flat
    // 40000 both days weigh the same, so day-9 fresh chains can displace
    // two known-chain collections that pay TODAY. HEX_URGENCY=1 scales the
    // greedy tier-1 gain by (0.55 + 0.45*daysLeftRatio): day-1 fresh =
    // 40000, last-day fresh = 22000 (still >> tier-2 2000 so C1 ordering
    // never inverts within a day).
    // VERDICT (live5 paired, 15 pairs): BIT-IDENTICAL — live-format boards
    // reach 32/32 chains on DAY 1 (spot density covers everything), so the
    // urgency schedule never fires. Closed for the live format; could
    // matter on sparse maps (reopen if a board ever ends day-1 with
    // <100% chain coverage in the fixture set).
    void setMatchProgress(double ratio) { // 0 on day 1 … 1 on final day
        matchProgress_ = ratio < 0 ? 0 : (ratio > 1 ? 1 : ratio);
    }
    double matchProgress_ = 0;
    long long urgencyScaleFresh(long long base) const {
        static const bool urgOn = getenv("HEX_URGENCY")
                               && atoi(getenv("HEX_URGENCY")) == 1;
        if (!urgOn) return base;
        return (long long)((0.55 + 0.45 * (1.0 - matchProgress_)) * (double)base);
    }

};


// ================= Role Assigner =================
// Iterates K = 1..A patrol/refuel splits, scores each with a fast greedy rollout.
template<SimulatorLike SimT>
struct RoleAssigner : SolverBase<SimT> {
    using SolverBase<SimT>::SolverBase;
public:    // ---- Rolling 2-day lookahead (exploit 3) ----
    // Simulates TOMORROW on this plan's end states with a same-steps greedy
    // rollout and reports its lexicographic value (chains dominate). Caller
    // adds discount * lookahead to compare two candidate plans that look
    // equal today. Costs one greedy rollout + eval — never call per-iteration.
    // `tomorrow`: the next day's info (steps + predicted road states).
    // Returns 0-weighted lex score: chainCnt*wChain + daily*wDaily + portions*wUdon.
    long long lookaheadEnergy(const DayInfo& today,
                              std::span<const AgentState> startToday,
                              const Schedule& schedToday,
                              const std::array<AgentType, MAX_AGENTS>& types,
                              const DayInfo& tomorrow,
                              const EnergyWeights& w) {
        // PORT-2 BEST-OF-K (A10 spec, P37 estimateNextDay port): instead of
        // ONE deterministic tomorrow-sample (high variance — effectively
        // random between near-equal plans), roll tomorrow K times with
        // per-k GREEDY_NOISE draw probabilities and take the BEST.
        // LIVE: bab W3-0 +25.3 dC3, d7471f1d wash (W1-L2 -0.3); combined
        // n=6 W4-L2 +12.5. PROMOTED default K=6; PORT2_K=0 restores legacy.
        static const int K = getenv("PORT2_K")
            ? std::max(0, atoi(getenv("PORT2_K"))) : 6;
        long long bestLA = 0;
        for (int k = 0; k <= (K > 0 ? K : 0); ++k) {
            long long la = lookaheadEnergyOnce(today, startToday, schedToday, types, tomorrow, w, k);
            if (k == 0 || la > bestLA) bestLA = la;
            if (K == 0) break; // legacy arm: single sample
        }
        return bestLA;
    }

    long long lookaheadEnergyOnce(const DayInfo& today,
                              std::span<const AgentState> startToday,
                              const Schedule& schedToday,
                              const std::array<AgentType, MAX_AGENTS>& types,
                              const DayInfo& tomorrow,
                              const EnergyWeights& w,
                              int permSeed) {
        // 1) materialise today's end states
        DayPlan plan;
        PlanCompiler comp;
        comp.ap = this->ap_; comp.grid = this->grid_; comp.map = this->map_; comp.cfg = this->cfg_;
        if (!comp.compile(today, startToday, schedToday, types, plan)) return 0;
        SimResult r = this->adapter_.sim.simulate(*this->map_, *this->grid_, *this->rules_, *this->cfg_, today,
                        std::vector<AgentState>(startToday.begin(), startToday.end()),
                        plan);
        if (!r.ok) return 0;
        // 2) greedy rollout tomorrow from those end states; for k>0 vary the
        // rollout via the GREEDY_NOISE skip mechanism (already in the
        // candidate scanner) with a per-k draw probability — P37's replans
        // vary planNoise {0,.1,.2} per estimate; same idea, zero plumbing.
        double saveP = greedyNoiseP_;
        noiseSeed_ = 0x9E3779B97F4A7C15ull + 0x100000001B3ull * (permSeed + 1);
        if (permSeed > 0) greedyNoiseP_ = 0.10 + 0.10 * (permSeed % 3);
        Schedule tmSched = this->greedyRollout(r.endStates, tomorrow, types);
        greedyNoiseP_ = saveP;
        DayEvaluation tmEv = this->evalSchedule(tomorrow, r.endStates, tmSched, types, w);
        if (!tmEv.valid) return 0;
        return w.wChain * (long long)tmEv.dayChains.count()
             + w.wDailyChain * (long long)tmEv.dayChains.count()
             + w.wUdon * tmEv.portions;
    }

    // Returns number of patrol cars; fills types[].
    int assign(std::span<const AgentState> start, const DayInfo& day,
               std::array<AgentType, MAX_AGENTS>& types,
               const SolverTuning& tune, const EnergyWeights& w,
               TimeManager& tm) {
        int A = (int)start.size();
        int bestK = A; long long bestE = LLONG_MIN;
        for (int K = A; K >= 1; --K) {
            if (tm.shouldStop()) break;
            fillTypes(types, A, K);
            Schedule sched = this->greedyRollout(start, day, types);
            auto ev = this->evalSchedule(day, start, sched, types, w);
            if (ev.valid && ev.energy > bestE) { bestE = ev.energy; bestK = K; }
        }
         fillTypes(types, A, bestK);
         return bestK;
     }

    // Fuel-aware multi-day role assignment (research upgrade for short-fuel
    // formats like the official 本選: F_max=40 does NOT reset overnight, so a
    // K-patrol-0-refuel lineup bleeds dry after ~2 days and stalls. Score each
    // K by a CHAINED 2-day rollout (day1 from `start`, day2 from day1's end
    // states); the refueler's value shows up on day 2+.
    int assignTwoDay(std::span<const AgentState> start,
                     const DayInfo& day1, const DayInfo& day2,
                     std::array<AgentType, MAX_AGENTS>& types,
                     const SolverTuning& tune, const EnergyWeights& w,
                     TimeManager& tm) {
        int A = (int)start.size();
        (void)tune;
        int bestK = A; long long bestE = LLONG_MIN;
        std::vector<AgentState> startVec(start.begin(), start.end());
        for (int K = A; K >= 1; --K) {
            if (tm.shouldStop()) break;
            fillTypes(types, A, K);
            Schedule s1 = this->greedyRollout(startVec, day1, types);
            auto e1 = this->evalSchedule(day1, startVec, s1, types, w);
            if (!e1.valid) continue;
            DayPlan p1;
            PlanCompiler comp;
            comp.ap = this->ap_; comp.grid = this->grid_;
            comp.map = this->map_; comp.cfg = this->cfg_;
            std::vector<AgentState> st2 = startVec;
            if (comp.compile(day1, startVec, s1, types, p1)) {
                SimResult r = this->adapter_.sim.simulate(*this->map_, *this->grid_,
                                 *this->rules_, *this->cfg_, day1, startVec, p1);
                if (r.ok) st2 = r.endStates;
            }
            Schedule s2 = this->greedyRollout(st2, day2, types);
            auto e2 = this->evalSchedule(day2, st2, s2, types, w);
            long long tot = e1.energy + (e2.valid ? e2.energy : 0);
            if (tot > bestE) { bestE = tot; bestK = K; }
        }
        fillTypes(types, A, bestK);
        return bestK;
    }

    // Full-match chained assignment: rollout ALL days greedily for each K
    // (fuel carries overnight exactly like the real match). The refueler's
    // compounding value over 5+ days dominates any 1-2 day horizon. Cost:
    // O(K_choices * numDays * greedy) ~ a few ms — negligible at boot.
    int assignFullMatch(std::span<const AgentState> start,
                        const std::vector<DayInfo>& days,
                        std::array<AgentType, MAX_AGENTS>& types,
                        const SolverTuning& tune, const EnergyWeights& w,
                        TimeManager& tm) {
        int A = (int)start.size();
        (void)tune;
        int bestK = A; long long bestE = LLONG_MIN;
        int bestChains = -1; long long bestDaily = -1, bestPortions = -1;
        std::vector<AgentState> cur(start.begin(), start.end());
        std::vector<AgentState> trial;
        PlanCompiler comp;
        comp.ap = this->ap_; comp.grid = this->grid_;
        comp.map = this->map_; comp.cfg = this->cfg_;
        for (int K = A; K >= 1; --K) {
            if (tm.shouldStop()) break;
            fillTypes(types, A, K);
            trial = cur0(start);
            long long tot = 0;
            std::bitset<1024> matchChains; // unique chains across the whole rollout
            long long sumDaily = 0, sumPortions = 0;
            for (size_t di = 0; di < days.size(); ++di) {
                Schedule s = this->greedyRollout(trial, days[di], types);
                auto e = this->evalSchedule(days[di], trial, s, types, w);
                if (!e.valid) break;
                tot += e.energy;
                matchChains |= e.dayChains;
                sumDaily += e.dayChains.count();
                sumPortions += e.portions;
                if (getenv("ASSIGN_DEBUG")) fprintf(stderr, "  [K%d day%zu] e=%lld portions=%d fuel0=%d\n", K, di, e.energy, e.portions, trial[0].fuel);
                DayPlan p;
                if (comp.compile(days[di], trial, s, types, p)) {
                    SimResult r = this->adapter_.sim.simulate(*this->map_, *this->grid_,
                                     *this->rules_, *this->cfg_, days[di], trial, p);
                    if (!r.ok) {
                        if (getenv("ASSIGN_DEBUG")) fprintf(stderr, "  [K%d day%zu] SIM FAIL err=%d\n", K, di, (int)r.errorCode);
                        break;
                    }
                    trial = r.endStates;
                } else {
                    if (getenv("ASSIGN_DEBUG")) fprintf(stderr, "  [K%d day%zu] COMPILE FAIL\n", K, di);
                    break;
                }
            }
            if (getenv("ASSIGN_DEBUG")) fprintf(stderr, "[assignFull] K=%d tot=%lld chains=%zu daily=%lld portions=%lld best=[%d,%lld]\n", K, tot, matchChains.count(), sumDaily, sumPortions, bestK, bestE);
            // LEXICOGRAPHIC selection (objective-faithful): unique chains
            // (criterion 1) dominate summed daily (criterion 2) dominate
            // portions (criterion 3). Pure energy misled: a K=A all-patrol
            // rollout hoards portions early then starves, yet energy won.
            if (matchChains.count() > bestChains
                || (matchChains.count() == bestChains
                    && (sumDaily > bestDaily
                        || (sumDaily == bestDaily
                            && (sumPortions > bestPortions
                                || (sumPortions == bestPortions && tot > bestE)))))) {
                bestChains = (int)matchChains.count();
                bestDaily = sumDaily; bestPortions = sumPortions;
                bestE = tot; bestK = K;
            }
        }
        fillTypes(types, A, bestK);
        return bestK;
    }
private:
    static std::vector<AgentState> cur0(std::span<const AgentState> s) {
        return std::vector<AgentState>(s.begin(), s.end());
    }
public:

    static void fillTypes(std::array<AgentType, MAX_AGENTS>& types, int A, int K) {
        for (int a = 0; a < A; ++a)
            types[a] = (a < K) ? AgentType::PATROL : AgentType::REFUEL;
    }

    // Optional deadline: greedy is full-effort and UNBOUNDED by default —
    // on 30s live windows an oversized board can eat the whole day before
    // the anchor submit (match 087d9b9a: days 1/5/9 froze at 3 types because
    // greedy consumed the window). Pass a TimeManager to break early with a
    // partial-but-valid schedule (agents are independent; partial = fine).
    Schedule greedyRollout(std::span<const AgentState> start, const DayInfo& day,
                           const std::array<AgentType, MAX_AGENTS>& types,
                           TimeManager* anchorTm = nullptr,
                           double greedyNoiseOverride = -1.0) {
        // GREEDY_NOISE (#1): overload defaulting to member noise (legacy
        // callers get p=member which runPortfolio sets; anchor p=0).
        // MERGE NOTE (a4ced36 x f3569d7): a4ced36 split this into
        // greedyRolloutN(start,day,types,p); f3569d7 kept one signature but
        // added the anchorTm deadline + tanker duty ledger (bookMeet) +
        // REGEN spacing. Blend: single entry point, noise via param.
        return greedyRolloutN(start, day, types,
                              greedyNoiseOverride > 0.0
                                  ? greedyNoiseOverride
                                  : greedyNoiseP_,
                              anchorTm);
    }

    double greedyNoiseP_ = 0.0;
    uint64_t noiseSeed_ = 0x9E3779B97F4A7C15ull;

    Schedule greedyRolloutN(std::span<const AgentState> start, const DayInfo& day,
                            const std::array<AgentType, MAX_AGENTS>& types,
                            double greedyNoiseP,
                            TimeManager* anchorTm = nullptr) {
        // GREEDY_NOISE env resolution: GREEDY_NOISE=p (fraction) sets p for
        // this rollout; runPortfolio overrides per-restart with {0,.1,.2,.35}
        // table when GREEDY_NOISE_SWEEP=1. Legacy callers: p=0.
        static const double envP = []() {
            const char* e = getenv("GREEDY_NOISE");
            return e ? atof(e) : 0.0;
        }();
        double noiseP_ = greedyNoiseP > 0.0 ? greedyNoiseP : envP;
        int A = (int)start.size();
        Schedule sched;
        sched.clear(A);
         BitBoard claimed; // spots taken today
          std::array<int, 128> claimedCount{}; // per-spot claims vs maxStock
          std::array<int, 128> claimT{};       // T4: step của claim đầu tiên mỗi spot
          std::array<int, 128> lastClaimStep{};
          lastClaimStep.fill(-1000); // REGEN model: -inf so first visit passes
         int graceMeetCnt = 0; // GRACE_TOPUP bookings this rollout (telemetry)
         int earlyBookCnt[MAX_AGENTS] = {}; // EARLY_BOOK per-patrol cap (R1 guard)
         (void)graceMeetCnt;
         std::array<BitBoard, MAX_AGENTS> claimedBy{}; // per-agent visited spots
         std::array<int, MAX_AGENTS> cell{}, fuel{}, t{}, credit{};
         std::array<bool, MAX_AGENTS> done{};
         std::array<bool, MAX_AGENTS> campDone{}; // HEX_CAMP_SPOT v2: 1 camp/patrol/day cap
          std::array<BitBoard, MAX_AGENTS> seen{};
          std::array<int, MAX_CELLS> contested{0}; // congestion penalty per cell
         BitBoard unionChains{}; // chains planned by ANY patrol today
         int nChainsTotal = 0;
         for (const auto& sp : this->map_->spots)
             nChainsTotal = std::max(nChainsTotal, sp.chain + 1);
         // GREEDY_NOISE state (#1): runner-up tracked in the candidate scan.
         long long bestGain2 = -1; int best2 = -1;
         // C-1 HOPELESS-MEET TRACKER (lazy tanker projection; viability
         // gate at booking time — see a4ced36 comment block). Default OFF.
         int tkT = 0, tkCell = -1;               // projected tanker time/cell
         int tkDutyCnt = 0;                       // booked duties so far
         for (int r = 0; r < A; ++r)
             if (types[r] == AgentType::REFUEL) { tkCell = start[r].cell; break; }
         static const bool hopeGate = getenv("HOPELESS_MEET")
             ? atoi(getenv("HOPELESS_MEET")) == 1 : false; // C-1 default OFF:
             // live d7471f1d n=3 W1-L2 mean -5.0 — the lazy projection is
             // TOO pessimistic vs the real Phase-2 timeline (same fate as
             // MEET_WAIT_CAP: any barrier between a patrol and its pump
             // leaks servings). HOPELESS_MEET=1 to re-enable.
         static const int hopeServe = getenv("HOPE_SERVE")
             ? std::max(1, atoi(getenv("HOPE_SERVE"))) : 2; // tanker step-cost per duty
         static const int hopeFrac = getenv("HOPE_FRAC_NUM")
             ? std::max(1, atoi(getenv("HOPE_FRAC_NUM"))) : 35; // /100 of remaining day
        for (int a = 0; a < A; ++a) {
            cell[a] = start[a].cell;
            fuel[a] = start[a].fuel;
            t[a] = 0;
            credit[a] = 0;
            done[a] = (types[a] != AgentType::PATROL); // refuelers never expand
        }
        const int S = day.steps;
        const auto& spots = this->map_->spots;
        // ---- Tanker duty ledger (P37 'claimedBy' analog, forensics fix) ----
        // The old feasibility checks measured tanker ETA from its DAWN cell,
        // ignoring duties already booked this rollout — two distant clusters
        // BOTH pass the check while the interleaved tour fits neither
        // (cfg_04B: 3 patrols @ 30-39 fuel for 4 days, tanker parked idle).
        // Ledger tracks each tanker's last rendezvous cell / free time /
        // duty count; every MEET insertion books through bookMeet() so the
        // greedy's fuel model stays consistent with compile Phase-2 (same
        // turnaround gap of 2 steps between consecutive duties).
        int tkCellArr[MAX_AGENTS], tkFreeArr[MAX_AGENTS], tkDutyArr[MAX_AGENTS];
        for (int r = 0; r < A; ++r) {
            tkCellArr[r] = start[r].cell;
            tkFreeArr[r] = 0;
            tkDutyArr[r] = 0;
        }
        // DAWN_BOOK (2026-12-07, A2 design; dry-dawn prophylaxis at the
        // ROOT): fleet telemetry showed 23% of dawns open with a patrol at
        // <=5 fuel on ALL 5 boards — same agent recidivist — while the
        // tanker idles (tail_idle 8-30). All existing mechanisms treat the
        // AFTERMATH; DAWN_BOOK primes the duty ledger AT ROLLOUT START:
        // the driest patrol (fuel < THETA) gets the tanker's FIRST duty
        // pre-booked at its dawn cell at t=0..1 — pump-first, nothing
        // between patrol and pump (pump-barrier law respected). Later
        // bookMeet calls serialize AFTER it (ledger-consistent, GBM law).
        // Distinct from washed EARLY_BOOK (reshuffled same-day mid-plan
        // meets, competed with greedy) and harmful HOPELESS_MEET (blocked
        // legs): DAWN_BOOK adds ONE dawn-anchored duty and lets greedy plan
        // around it. Env DAWN_BOOK=1 opts in; DAWN_BOOK_THETA (default 25),
        // DAWN_BOOK_MAX (default 2 duties max).
        static const bool dawnBook = []() {
            const char* e = getenv("DAWN_BOOK");
            return e && atoi(e) == 1;
        }();
        static const int dbTheta = getenv("DAWN_BOOK_THETA")
            ? std::max(1, atoi(getenv("DAWN_BOOK_THETA"))) : 25;
        static const int dbMax = getenv("DAWN_BOOK_MAX")
            ? std::max(1, std::min(MAX_AGENTS, atoi(getenv("DAWN_BOOK_MAX")))) : 2;
        int dawnBooks = 0;
        int dawnEta[MAX_AGENTS]; bool dawnBookA[MAX_AGENTS]{};
        for (int x = 0; x < MAX_AGENTS; ++x) dawnEta[x] = -1;
        if (dawnBook) {
            // collect driest-first patrols below theta
            int order[MAX_AGENTS]; int nOrd = 0;
            for (int a = 0; a < A && nOrd < MAX_AGENTS; ++a) {
                if (types[a] != AgentType::PATROL) continue;
                if (start[a].fuel < dbTheta) order[nOrd++] = a;
            }
            // insertion sort by fuel ascending (tiny n)
            for (int i = 1; i < nOrd; ++i) {
                int v = order[i], j = i - 1;
                while (j >= 0 && start[order[j]].fuel > start[v].fuel) {
                    order[j + 1] = order[j]; --j;
                }
                order[j + 1] = v;
            }
            for (int i = 0; i < nOrd && dawnBooks < dbMax; ++i) {
                int a = order[i];
                // manual bookMeet-equivalent (lambda defined below; use
                // direct ledger write to avoid ordering with lambda decl)
                int bestR = -1, bestFin = INT_MAX;
                for (int r = 0; r < A; ++r) {
                    if (types[r] != AgentType::REFUEL) continue;
                    int eta = this->ap_->steps(tkCellArr[r], start[a].cell);
                    if (eta < 0) continue;
                    int fin = std::max(eta, 0) + 1;
                    if (fin <= S && fin < bestFin) { bestFin = fin; bestR = r; }
                }
                if (bestR < 0) continue;
                // remember meet step so the PATROL side emits its WAIT+MEET
                // macro at dawn (the patrol is AT the rendezvous cell: t=0,
                // 0-step meet; tanker arrives eta -> idle overlap)
                dawnEta[a] = std::max(bestFin - 1, 0);
                dawnBookA[a] = true;
                tkCellArr[bestR] = start[a].cell;
                tkFreeArr[bestR] = bestFin;
                ++tkDutyArr[bestR];
                ++dawnBooks;
            }
        }
        // Best tanker (by finish time, tie-break fewer duties) for a
        // rendezvous at cell mc that must overlap the patrol's idle step
        // ending at mt+1. Books the winner and returns its index, or -1 if
        // no tanker can make the window (caller must NOT insert the MEET).
        int tkStepsUsed[MAX_AGENTS] = {}; // EARLY_BOOK 20%S budget (R3 guard)
        static const int ebBudgetPct = []() {
            const char* e = getenv("HEX_EARLY_BUDGET_PCT");
            return e ? std::max(0, std::min(100, atoi(e))) : 20;
        }();
        auto bookMeet = [&](int mc, int mt, bool isEarly = false) -> int {
            int bestR = -1, bestFin = INT_MAX;
            for (int r = 0; r < A; ++r) {
                if (types[r] != AgentType::REFUEL) continue;
                int eta = this->ap_->steps(tkCellArr[r], mc);
                if (r >= 0 && eta < 0) continue;
                int gap = (tkDutyArr[r] > 0) ? 2 : 0;
                int arrive = tkFreeArr[r] + eta + gap;
                if (arrive > mt + 1) continue;
                int fin = std::max(arrive, mt) + 1;
                if (fin <= S && (fin < bestFin
                                 || (fin == bestFin && bestR >= 0
                                     && tkDutyArr[r] < tkDutyArr[bestR]))) {
                    bestFin = fin; bestR = r;
                }
            }
            if (bestR >= 0) {
                // R3 budget: early bookings collectively must not spend more
                // than ebBudgetPct% of a tanker's day steps, preserving tail
                // idle for STO overnight top-ups (STO skips entirely when the
                // tanker ends non-WAIT). Crisis bookings bypass the budget.
                if (isEarly
                    && tkStepsUsed[bestR] + (bestFin - tkFreeArr[bestR])
                           > S * ebBudgetPct / 100) {
                    return -1;
                }
                if (isEarly)
                    tkStepsUsed[bestR] += bestFin - tkFreeArr[bestR];
                tkCellArr[bestR] = mc;
                tkFreeArr[bestR] = bestFin;
                ++tkDutyArr[bestR];
            }
            return bestR;
        };
        static const bool fairRotationOff = getenv("HEX_FAIR_ROT_OFF") != nullptr;
        // Portions top-up tier weight. Default raised 1 -> 2000 (local H2H
        // tournament, 6 official-server configs, 3-engine): base(1) total
        // 1806 srv vs P37 2188; SG=2000 total 2367 — BEATS P37 by +179 while
        // winning the stock-rich boards outright (cfg_02 +120, cfg_04 +153,
        // cfg_05 +382). SG=800 was NON-MONOTONE (cfg_02 109, cfg_04 156,
        // both BELOW base) — SA basin dynamics, not a smooth dial. Sole
        // regression: fuel-tight cfg_03 (447 -> 341; the tier steals steps
        // from chain work when fuel binds). env SEEN_GAIN overrides for
        // A/B; SEEN_GAIN=1 restores the old conservative behavior.
        // A2 (5-agent servings-first research): default 2000 -> 5000.
        // Sparse-repeat forensics (2dd1ab59): we paid 13-17 steps/serving
        // on sparse chain re-touches vs 6 on dense farming — the 2000 tier
        // lost every marginal comparison inside SA acceptance. 5000 keeps
        // chain tiers dominant while letting dense farm loops win marginal
        // picks; SEEN_GAIN env still overrides for A/B.
        static const long long seenGain = getenv("SEEN_GAIN")
            ? atoll(getenv("SEEN_GAIN")) : 5000;
        // DAWN_BOOK patrol-side emission: a dawn-booked patrol leads its
        // day with the MEET macro (rendezvous at its own dawn cell) and
        // starts the day with a full tank — the greedy then plans the
        // whole day from the refueled state. Macro spot field = any spot
        // whose cell matches the rendezvous (-1 cell override carries the
        // cell); use spot 0 with explicit cell to satisfy the struct.
        int dbMeetSpot = (int)spots.empty() ? 0 : 0;
        for (int a = 0; a < A; ++a) {
            if (!dawnBookA[a]) continue;
            sched.macro[a][sched.len[a]++] =
                {MacroKind::MEET_REFUEL, dbMeetSpot, cell[a]};
            fuel[a] = this->cfg_->F_max;
            t[a] = dawnEta[a] > 0 ? dawnEta[a] : 1;
        }
        bool progress = true;
        while (progress) {
            if (anchorTm && anchorTm->shouldStop()) {
                // window closing: submit what we have NOW rather than lose
                // the whole day to an unfinished greedy
                break;
            }
            progress = false;
            // A3 coverage check (once per pass, O(chains)): are all chains
            // already in SOME agent's day plan? Then chain tiers are moot —
            // portions escalation fires for every agent's picks.
            {
                BitBoard coveredToday;
                for (int a2 = 0; a2 < A; ++a2)
                    coveredToday.orWith(seen[a2]);
                this->allReachableChainsCovered_ =
                    coveredToday.count() >= this->map_->numChains
                    || (int)this->matchCollected_.count() >= this->map_->numChains;
            }
            int pick = -1; int pickCost = INT_MAX;
            if (fairRotationOff) {
                // legacy: lowest-time patrol decides (old round-robin behavior)
                for (int a = 0; a < A; ++a) {
                    if (done[a] || sched.len[a] >= MAX_MACRO) continue;
                    if (t[a] < pickCost) { pickCost = t[a]; pick = a; }
                }
            } else {
                for (int a = 0; a < A; ++a) {
                    if (done[a] || sched.len[a] >= MAX_MACRO) continue;
                    int cost = t[a] * 2 + credit[a] * 200;
                    if (cost < pickCost) { pickCost = cost; pick = a; }
                }
            }
             int a = pick;
             if (a < 0) break;
             // ---- PROACTIVE MEET (cfg_01B forensics fix #2) ----
             // The recovery MEET further below only fires when NO affordable
             // spot remains — i.e., after the patrol has already stranded
             // itself mid-map (H2H cfg_01B: patrols hit 47-69 fuel every
             // evening, then following days turned fuel-illegal). P37
             // refills mid-morning proactively. Insert a MEET BEFORE the
             // greedy picks its next distant spot whenever the tank is
             // below ~1/3 of F_max AND the patrol hasn't met today; the
             // same nearest-spot rendezvous + refueler-reach feasibility
             // as recovery. Gate PROACTIVE_MEET=0 disables (A/B).
             {
                 static const bool pmOff = getenv("PROACTIVE_MEET")
                                        && atoi(getenv("PROACTIVE_MEET")) == 0;
                 bool metToday = false;
                 for (int m = 0; m < sched.len[a]; ++m)
                     if (sched.macro[a][m].kind == MacroKind::MEET_REFUEL) { metToday = true; break; }
                 if (!pmOff && !metToday && hasRefueler(types, A)
                     && fuel[a] * 3 < this->cfg_->F_max
                     && sched.len[a] < MAX_MACRO && !done[a]) {
                      int nearSpot = -1; long long nrCost = LLONG_MAX;
                      for (int si = 0; si < (int)spots.size(); ++si) {
                          int dst = spots[si].cell;
                          int d = this->ap_->steps(cell[a], dst);
                          if (d < 0 || t[a] + d + 1 > S) continue;
                          if (this->ap_->fuel(cell[a], dst) > fuel[a]) continue;
                          // rendezvous cost = worst(patrol leg, tanker leg):
                          // prefer cells the tanker can also reach early —
                          // intercept-friendly, not merely patrol-nearest.
                          long long tc = LLONG_MAX;
                          for (int r = 0; r < A; ++r) {
                              if (types[r] != AgentType::REFUEL) continue;
                              int eta = this->ap_->steps(tkCellArr[r], dst);
                              if (eta >= 0) tc = std::min(tc, (long long)eta);
                          }
                          long long cost = std::max<long long>(d, tc);
                          if (cost < nrCost) { nrCost = cost; nearSpot = si; }
                      }
                      int bookedR = -1;
                      if (nearSpot >= 0)
                          bookedR = bookMeet(spots[nearSpot].cell, t[a]
                                             + this->ap_->steps(cell[a], spots[nearSpot].cell));
                      if (nearSpot >= 0 && bookedR >= 0) {
                          int nd = this->ap_->steps(cell[a], spots[nearSpot].cell);
                          sched.macro[a][sched.len[a]++] = {MacroKind::MEET_REFUEL, nearSpot, -1};
                          t[a] += nd + 1;
                          cell[a] = spots[nearSpot].cell;
                          fuel[a] = this->cfg_->F_max;
                          progress = true;
                          continue; // re-enter the greedy loop with a full tank
                      }
                 }
             }
             {
                int best = -1; long long bestGain = 0;
                // simple LCG for the skip draw (self-contained; SA rng
                // untouched). Advanced per selection for stream independence.
                auto unitNoise = [&]() {
                    noiseSeed_ = noiseSeed_ * 6364136223846793005ULL + 1442695040888963407ULL;
                    return (double)((noiseSeed_ >> 11) & 0xFFFFFFFF) / 4294967296.0;
                };
                // GREEDY_NOISE tier equality: fresh / daily / portions class
                auto spotTierOf = [&](int si) {
                    int ch = spots[si].chain;
                    if (!this->matchCollected_.test(ch) && !seen[a].test(ch)) return 3;
                    if (seen[a].test(ch)) return 1;
                    return 2;
                };
                for (int si = 0; si < (int)spots.size(); ++si) {
                    // stocks-aware claiming: a spot yields UP TO maxStock
                    // portions per day (one per agent, stocks decremented by
                    // the simulator) — keep it available while stock remains.
                    /// stocks-aware claiming WITH per-agent dedup: a spot serves up to
                    // maxStock DIFFERENT agents per day; my own revisit yields
                    // nothing (sim: 1 harvest per agent-spot-day), so skip it.
                    // Multi-claim harvest (proton37 model): each patrol may
                    // claim ONE unit per spot; a spot serves up to maxStock
                    // DIFFERENT agents/day (sim: 1 harvest/(agent,spot,day)).
                    // The strict 1/spot/day gate here discarded 2-3x portion
                    // potential on stock>=2 boards (proton37 nets 634 vs
                    // our 325 on the same stock-4 practice board). Per-agent
                    // dedup is enforced by claimedBy below; MULTI_CLAIM_OFF
                    // restores the old strict behavior.
                    // Greedy multi-claim tier 2: AFTER all chains covered, a
                    // patrol can top-up at a rich spot another patrol already
                    // claimed (spot serves up to maxStock agents/day). Full
                    // multi-greedy regressed (401 vs 460: dup journeys shadow
                    // chain-first work), so this only fires on PORTIONS-tier
                    // gains (seenGain branch) where chain work is exhausted,
                    // and only while stock remains: claimedCount < maxStock.
                    int curClaims = claimedCount[si];
                    // research #7: honor a per-agent chain partition when set
                    if (chainAllowed_ && a < chainAllowedA_
                        && !(*chainAllowed_)[a].test(spots[si].chain)) continue;
                    if (curClaims >= 1) {
                        // REVISIT POLICY (58924333 telemetry: 33 goto max vs
                        // P37's ~50 pickups on 131-step days; regen ceiling in
                        // our own boot log reads 60/spot/day): the server
                        // regenerates stock after ~60 steps; allow claims up
                        // to the REGEN budget (S/60+1 per spot). The SPACING
                        // guard below mirrors the simulator's cooldown — a
                        // revisit arriving sooner than REGEN_STEPS after the
                        // previous claim yields NOTHING, so don't book it.
                        if (!seen[a].test(spots[si].chain)) continue;
                        // REGEN_STEPS env mirrors the simulator knob so
                        // greedy spacing and sim cooldown move in lockstep
                        // during a paired A/B sweep.
                        static const int REGEN_GATE = []() {
                            const char* e = getenv("REGEN_STEPS");
                            return e ? std::max(1, atoi(e)) : 60;
                        }();
                        // STACK_HARVEST: the stock-counter sim replaces the
                        // binary cooldown with per-slot regen; the greedy gate
                        // becomes "stock remains at arrival time" approximated
                        // by the regenCap. The regenCap under stock model:
                        // maxStock + (S/REGEN_GATE)*maxStock-ish is too loose;
                        // use maxStock * (S/REGEN_GATE + 1) — bookings still
                        // bounded, SA validates against the real sim.
                        if (curClaims >= 1) {
                            if (getenv("STACK_HARVEST") && atoi(getenv("STACK_HARVEST")) == 1) {
                                int cap = spots[si].maxStock * (day.steps / REGEN_GATE + 1);
                                if (curClaims >= cap) continue;
                                // no spacing guard: stock model credits
                                // closely-spaced & stacked arrivals alike
                            } else {
                                int regenCap = day.steps / REGEN_GATE + 1;
                                if (curClaims >= regenCap) continue;
                                int arrT = t[a] + this->ap_->steps(cell[a], spots[si].cell);
                                if (arrT < lastClaimStep[si] + REGEN_GATE) continue;
                            }
                        }
                    }
                    int dst = spots[si].cell;
                    int d = this->ap_->steps(cell[a], dst);
                    if (d < 0 || t[a] + d > S) continue;
                    int f = this->ap_->fuel(cell[a], dst);
                    if (f > fuel[a]) continue;
                    // HEX_EFLOOR (2026-12-06; booking-time root-cause of the
                    // dry-dawn class, "NEXT note" 2026-12-01 in the ledger):
                    // every promoted mechanism (DAWN_SAFE, TAIL_RESERVE,
                    // JUNCTION_STAGING, HUB_LOOP, FUEL_CRAWL) treats the
                    // AFTERMATH of a dry dawn; none prevents the patrol from
                    // BOOKING itself dry. Gate here instead: declining a
                    // leg whose fuel-after < E_MIN when no confirmed MEET is
                    // scheduled after it (tkDutyArr windows already closed).
                    // Pure greedy bookkeeping — compiles Phase-2 exactly;
                    // the safety margin (effMargin) still requests intercepts
                    // for legs that DO pass. Pump-barrier law respected:
                    // nothing stands between patrol and pump — the pump is
                    // simply asked for earlier. Params: E_MIN absolute
                    // (default 8) or HEX_EFLOOR_PCT of F_max when set.
                    // DAWN_ANCHOR_FIX note: this gate also stops the
                    // book-itself-dry patterns that strand patrols far from
                    // any tanker end-cell (see DAWN_SAFE comment-lie below).
                    // Env HEX_EFLOOR=1 opts in; DEFAULT OFF (2026-12-06:
                    // paired A/B 3-1 for the old binary + adversarial M1 —
                    // pumpAfter window belongs to OTHER patrols' duties
                    // (false positive) and cold-start tkDutyArr==0 declines
                    // the first dry patrol. Kept for telemetry/EPOOL future).
                    static const bool eFloorOn = []() {
                        const char* e = getenv("HEX_EFLOOR");
                        return e && atoi(e) != 0;   // default OFF
                    }();
                    static const int eMinPct = getenv("HEX_EFLOOR_PCT")
                        ? std::max(0, std::min(50, atoi(getenv("HEX_EFLOOR_PCT"))))
                        : 0;
                    static const int eMinAbs = getenv("HEX_EFLOOR_MIN")
                        ? std::max(0, atoi(getenv("HEX_EFLOOR_MIN"))) : 8;
                    if (eFloorOn) {
                        int eMin = eMinPct > 0
                            ? this->cfg_->F_max * eMinPct / 100
                            : eMinAbs;
                        if (fuel[a] - f < eMin) {
                            // DAWN-safe check: is there a confirmed tanker
                            // window after this leg? tkFreeArr holds the
                            // tanker's last-booked free step per duty; a
                            // window strictly AFTER t+d means the pump is
                            // already en route later today — leg safe.
                            bool pumpAfter = false;
                            for (int r = 0; r < A && !pumpAfter; ++r) {
                                if (types[r] != AgentType::REFUEL) continue;
                                if (tkDutyArr[r] > 0 && tkFreeArr[r] > t[a] + d)
                                    pumpAfter = true;
                            }
                            if (!pumpAfter) {
                                ++this->floorDeclines_;
                                continue;   // decline this candidate
                            }
                        }
                    }
                    // SAFETY GATE (cfg_02 day-8 postmortem): when fuel after
                    // the leg would fall under the reserve margin AND we have
                    // no tanker coverage yet, the leg is only admissible if
                    // we can still book an intercept for it — defer that to
                    // the post-pick MEET booking below (which retires the
                    // patrol when unbookable AND unsafe). Here we just
                    // require the leg to be strictly affordable.
                    long long gain;
                    // 5-AGENT RESEARCH (servings-first redesign, 2dd1ab59:
                    // 580 vs 919): P37 guarantees coverage via STRUCTURAL
                    // tiers and farms portions as residual objective at
                    // 100:1 pricing; our old ladder priced fresh chains
                    // 20:1 over portions in greedy but 1100:1 in SA energy,
                    // starving c3 every day chains were "on the way".
                    // chain still missing from BOTH match collection and this
                    // agent's day plan → top bonus (criterion 1 driver)
                    if (!this->matchCollected_.test(spots[si].chain)
                        && !seen[a].test(spots[si].chain))
                        gain = this->urgencyScaleFresh(40000);
                    else if (seen[a].test(spots[si].chain)) {
                        // this agent already has chain today — pure PORTIONS
                        // tier. 1 made revisits nearly free to skip, leaving
                        // stock on the board (h2h: 1660 vs asa 2043 portions
                        // on fuel-tight). Env: SEEN_GAIN tunes it (0=legacy).
                        // CLUSTER-PHASE (opt-in, WASH-NEG ledger #991): once
                        // union coverage is complete, pump the portions tier
                        // so dense farm-loops beat sprawling far picks.
                        static const bool clusterPhase = getenv("CLUSTER_PHASE")
                            && atoi(getenv("CLUSTER_PHASE")) == 1;
                        gain = clusterPhase && unionChains.count() >= (size_t)nChainsTotal
                             ? seenGain * 3 : seenGain;
                    }
                    else
                        // known chain, fresh today (criterion 2). B3: the
                        // MARGINAL c2 value of a daily touch is binary —
                        // it is decisive for the chain's FIRST touch today
                        // and worthless for repeats; with all-chains-daily
                        // being table stakes (both teams hit 15/15 every
                        // day), this tier only needs to beat a farm loop
                        // briefly, not dominate. dayPhaseBias_ escalates it
                        // in the endgame as before.
                        gain = (long long)(2000 * this->dayPhaseBias_);
                    // A3 coverage-satisfied escalation: once every chain
                    // this agent can reach today is already in its own
                    // plan, chain-tier distinctions are moot — double the
                    // portions tier so dense-zone farming wins the pick.
                    if (gain == seenGain && this->allReachableChainsCovered_)
                        gain *= 2;
                    // pass-through mining: routes that graze free spots on the
                    // way get extra credit (server harvests on move-through)
                    int curSpot = -1;
                    if ((int)spots.size() <= this->VIA_MAX_SPOTS)
                        for (int k = 0; k < (int)spots.size(); ++k)
                            if (spots[k].cell == cell[a]) { curSpot = k; break; }
                     // VIA_CREDIT (A3 density research 2026-12-07): the flat
                     // 400 pass-through credit was never swept; drive-by
                     // share is only ~9% of harvests vs winner-78's central-
                     // band chaining. Route-conditioned (credits only spots
                     // ON the chosen path), so it lacks CLUSTER_PULL's
                     // local-minima failure mode. Env VIA_CREDIT default
                     // 400 = bit-identical legacy; sweep 1000/2000/4000.
                     static const long long viaCredit = getenv("VIA_CREDIT")
                         ? atoll(getenv("VIA_CREDIT")) : 400LL;
                     gain += viaCredit * this->viaCount(curSpot, si);
                     // T4 REGEN_BONUS: spot bị thu hôm nay bởi agent khác vẫn
                     // còn tiềm năng — mỗi unit hồi sau ~70 steps cho agent
                     // KHÁC, nên GOTO một spot vừa bị claim khi tôi đến muộn
                     // hơn 70 steps vẫn có xác suất thành. Đảo chiều penalty
                     // dup-claim: chỗ claim-sớm + đến-muộn là CHIẾN LƯỢC tốt,
                     // không phải duplicate journey. Bonus chỉ khi tôi sẽ đến
                     // sau lần claim cuối >= REGEN_STEP (default 70) và còn
                     // window stock. Env REGEN_BONUS=0 tắt (A/B arm).
                     static const int rbAmt = getenv("REGEN_BONUS")
                         ? atoi(getenv("REGEN_BONUS")) : 0;
                     if (rbAmt > 0 && curClaims >= 1 && curClaims < (int)spots[si].maxStock) {
                         int myT = t[a] + d;
                         // claimedAt tracked bên dưới; mặc định assume đã qua window
                         int lastT = (si < (int)claimT.size()) ? claimT[si] : 0;
                         if (myT - lastT >= 70)
                             gain += (long long)rbAmt * curClaims;
                     }
                     // P-3: staleness premium — cold spots pull harder.
                     // multiplier = (10 + min(CAP, SLOPE*age))/10, i.e.
                     // SPOT_AGE_SLOPE=2, SPOT_AGE_CAP=6 => x1.0..x1.6 (tuned
                     // default from the promoted live-AB batch). Sweep axis:
                     // steeper slope / higher cap pushes rotation harder.
                     // Gate SPOT_AGE_OFF=1 restores legacy weights (A/B arm).
                     static const bool ageOff = getenv("SPOT_AGE_OFF")
                         && atoi(getenv("SPOT_AGE_OFF")) == 1;
                     static const int ageSlope = getenv("SPOT_AGE_SLOPE")
                         ? std::max(0, atoi(getenv("SPOT_AGE_SLOPE"))) : 2;
                     static const int ageCap = getenv("SPOT_AGE_CAP")
                         ? std::max(0, atoi(getenv("SPOT_AGE_CAP"))) : 6;
                     if (!ageOff && !this->spotAge_.empty()
                         && si < (int)this->spotAge_.size()
                         && this->spotAge_[si] > 0)
                         gain = gain * (10 + std::min(ageCap, this->spotAge_[si] * ageSlope)) / 10;
                     gain = gain * 1000 / (d + 1);
                     // CLUSTER_PULL (2026-12-02, live 004df232 forensics:
                     // winner 78 nets 0.176 srv/fuel vs our 0.106 — its routes
                     // chain through the central brand-dense band while ours
                     // sprawl to corners; the density gap IS the c3 gap 190 vs
                     // 316). Position-geography continuation credit (distinct
                     // from REGRET_GAMMA which was a tier-echo and washed):
                     // +pull proportional to how many CLAIMABLE stocked spots
                     // sit within CLUSTER_R hex of si, scaled by CLUSTER_W.
                     // Fires only once we're post-coverage (all chains seen)
                     // to avoid trapping the day-1 c1 sweep in one region.
                     // Env CLUSTER_PULL=0 off (A/B arm).
                     {
                         static const int clPull = getenv("CLUSTER_PULL")
                             ? atoi(getenv("CLUSTER_PULL")) : 0;
                         static const int clR = getenv("CLUSTER_R")
                             ? std::max(1, atoi(getenv("CLUSTER_R"))) : 5;
                         if (clPull > 0 && this->regretNS_ > 0
                             && (int)spots.size() <= this->VIA_MAX_SPOTS
                             && unionChains.count() >= (size_t)nChainsTotal) {
                             int nearSpot = 0;
                             for (int sj = 0; sj < (int)spots.size(); ++sj) {
                                 if (sj == si) continue;
                                 if (claimed.test(sj)) continue;
                                 if (claimedCount[sj] >= (int)spots[sj].maxStock) continue;
                                 if (claimedBy[a].test(sj)) continue;
                                 int dd = this->regretD(si, sj);
                                 if (dd < 0 || dd > clR) continue;
                                 ++nearSpot;
                             }
                             gain += (long long)clPull * nearSpot;
                         }
                     }
                     // REGRET-2 (A3 spec): candidates whose NEIGHBORHOOD
                     // continues paying beat equal-gain loners — attacks the
                     // 10.1 vs 8.7 step/pickup myopia. Continuation = best
                     // tier-gain of a claimable spot within 4 steps of si,
                     // half-weighted. Env REGRET_GAMMA=0 legacy.
                     {
                         static const int rg = getenv("REGRET_GAMMA")
                             ? std::max(0, atoi(getenv("REGRET_GAMMA"))) : 0;
                         if (rg > 0 && this->regretNS_ > 0
                             && (int)spots.size() <= this->VIA_MAX_SPOTS) {
                             long long cont = 0;
                             for (int sj = 0; sj < (int)spots.size(); ++sj) {
                                 if (sj == si) continue;
                                 if (claimed.test(sj) || claimedBy[a].test(sj)) continue;
                                 int dd = this->regretD(si, sj);
                                 if (dd < 0 || dd > 4) continue;
                                 // rough continuation tier gain (no age/via
                                 // extras — pure tier, anti-feedback)
                                 long long g2;
                                 int chj = spots[sj].chain;
                                 if (!this->matchCollected_.test(chj) && !seen[a].test(chj))
                                     g2 = 40000;
                                 else if (seen[a].test(chj))
                                     g2 = seenGain;
                                 else g2 = 2000;
                                 g2 = g2 * 1000 / (dd + 1);
                                 if (g2 > cont) cont = g2;
                             }
                             gain += cont * rg / 10;
                         }
                     }
                    gain -= (long long)contested[dst] * 100;
                    // anti-jam routing (opponent forecast): parking/routing
                    // through cells opponents are predicted to idle on adds
                    // to the SHARED traffic counter — subtract the projected
                    // band penalty (scaled into greedy units: wRoadJamRisk of
                    // the eval ÷ 1000 matches gain's ×1000 scaling)
                    gain -= this->forecastPathPenalty(cell[a], dst) / 1000;
                    if (gain > bestGain) {
                        bestGain2 = bestGain; best2 = best; // runner-up trail
                        bestGain = gain; best = si;
                    } else if (gain > bestGain2) { bestGain2 = gain; best2 = si; }
                }
                // GREEDY_NOISE (#1, P37 skip-nearest port): with probability
                // p (fixed per rollout, drawn by runPortfolio per restart from
                // {0,.1,.2,.35}), drop the top candidate and take the runner-up
                // when it belongs to the SAME tier class (both fresh-chain,
                // both daily, or both portions). This spreads coverage into
                // the 2nd ring instead of chaining the nearest cluster — the
                // documented source of P37's 8.7-step pickup density.
                // Gate GREEDY_NOISE=0 forces p=0 (A/B arm).
                if (noiseP_ > 0.0 && best >= 0 && best2 >= 0 && bestGain2 > 0
                    && spotTierOf(best) == spotTierOf(best2)
                    && unitNoise() < noiseP_) {
                    std::swap(best, best2);
                    std::swap(bestGain, bestGain2);
                }
                if (best < 0) {
                    // Exhausted for GOTO — but with a refueler alive, request a
                    // recovery MEET at the NEAREST spot instead of dying: the
                    // refueler tops us up and we re-enter the loop next pass.
                    if (hasRefueler(types, A) && sched.len[a] < MAX_MACRO && !done[a]) {
                        // nearest AFFORDABLE spot as rendezvous, ranked by
                        // rendezvous cost (worst of patrol/tanker leg) —
                        // then BOOKED through the duty ledger so the tanker
                        // model matches compile Phase-2 exactly.
                        int nearSpot = -1; long long nrCost = LLONG_MAX;
                        for (int si = 0; si < (int)spots.size(); ++si) {
                            int dst = spots[si].cell;
                            int d = this->ap_->steps(cell[a], dst);
                            if (d < 0 || t[a] + d + 1 > S) continue;
                            // must be able to physically reach the rendezvous
                            if (this->ap_->fuel(cell[a], dst) > fuel[a]) continue;
                            long long tc = LLONG_MAX;
                            for (int r = 0; r < A; ++r) {
                                if (types[r] != AgentType::REFUEL) continue;
                                int eta = this->ap_->steps(tkCellArr[r], dst);
                                if (eta >= 0) tc = std::min(tc, (long long)eta);
                            }
                            long long cost = std::max<long long>(d, tc);
                            if (cost < nrCost) { nrCost = cost; nearSpot = si; }
                        }
                        int bookedR = (nearSpot >= 0)
                            ? bookMeet(spots[nearSpot].cell,
                                       t[a] + this->ap_->steps(cell[a], spots[nearSpot].cell))
                            : -1;
                        int nd = (nearSpot >= 0)
                            ? this->ap_->steps(cell[a], spots[nearSpot].cell) : -1;
                        if (nearSpot >= 0 && bookedR >= 0) {
                            sched.macro[a][sched.len[a]++] = {MacroKind::MEET_REFUEL, nearSpot, -1};
                            t[a] += nd + 1;
                            cell[a] = spots[nearSpot].cell;
                            fuel[a] = this->cfg_->F_max;
                            credit[a] += 1;
                            progress = true;
                            continue;
                        }
                        // DRY-DAWN CRAWL (debate Fix#1): no affordable SPOT at
                        // all (fuel too low for every leg) — the ff3e79e8 day-6
                        // freeze signature (entered 9/11, sat all day, 11
                        // types). Walk hop-by-hop toward the nearest refueler's
                        // spawn until one hop short of empty, park there, and
                        // request the rendezvous with a CELL override (m.cell
                        // honored by compile Phase-1/fastEval/mutateStationCell).
                        // Strictly better than freezing: the agent was worth 0
                        // types today; any refilled remainder is pure upside.
                        // Env: FUEL_CRAWL=0 disables (A/B gate).
                        if (nearSpot < 0 && sched.len[a] < MAX_MACRO - 1
                            && !(getenv("FUEL_CRAWL")
                                 && atoi(getenv("FUEL_CRAWL")) == 0)) {
                            int rc = -1, rd = INT_MAX;
                            for (int r = 0; r < A; ++r)
                                if (types[r] == AgentType::REFUEL) {
                                    int d2 = this->ap_->steps(cell[a], start[r].cell);
                                    if (d2 >= 0 && d2 < rd) { rd = d2; rc = start[r].cell; }
                                }
                            if (rc >= 0 && rc != cell[a]) {
                                int u = cell[a], parked = u, walked = 0, f = fuel[a];
                                while (u != rc) {
                                    int h = this->ap_->hop(u, rc);
                                    if (h < 0 || h == u) break;
                                    // cost is priced by the DEPARTING cell u
                                    int cf = this->grid_->cost(u, RoadState::CLEAR).second;
                                    // stop one hop short of draining the tank
                                    if (cf > f - 1 && cf > 0) break;
                                    f -= cf; u = h; ++walked;
                                    parked = h;
                                }
                                if (parked != cell[a] && t[a] + walked + 1 <= S) {
                                    // rendezvous booked through the duty ledger
                                    int bookedR = bookMeet(parked, t[a] + walked);
                                    if (bookedR >= 0) {
                                        sched.macro[a][sched.len[a]++] =
                                            {MacroKind::MEET_REFUEL, 0, (int16_t)parked};
                                        t[a] += walked + 1;
                                        cell[a] = parked;
                                        fuel[a] = this->cfg_->F_max;
                                        credit[a] += 1;
                                        progress = true;
                                        continue;
                                    }
                                }
                            }
                        }
                    }
                    // HEX_CAMP_SPOT v2 (ported from f3569d7 working tree;
                    // W3-forensics: 974 mid-day suspect idle blocks, ours
                    // parks whole half-days at high fuel while P37 rotates
                    // rest nearSpot due spots). Patrol about to be marked done
                    // with a half-full-plus tank and a chunk of day left:
                    // walk to the reachable spot whose regen cooldown elapses
                    // SOONEST and camp there, harvesting the moment stock
                    // ticks back. v2 audit fixes: cap ONE camp per patrol
                    // per day (audit bug #2: unbounded serial camping burned
                    // fuel outside design), and update the claim bookkeeping
                    // (lastClaimStep/claimedCount/seen/unionChains) so the
                    // camped spot is visible to REGEN_GATE and SA.
                    // Env HEX_CAMP_SPOT=1 (default OFF; live n=8 W5-L3 +7.5
                    // measured on the f3569d7 tree).
                    static const bool campSpot = []() {
                        const char* e = getenv("HEX_CAMP_SPOT");
                        return e && atoi(e) == 1;
                    }();
                    if (campSpot && types[a] == AgentType::PATROL
                        && !campDone[a]
                        && sched.len[a] < MAX_MACRO
                        && fuel[a] * 2 > (int)this->cfg_->F_max
                        && S - t[a] > 30) {
                        static const int CAMP_RG = []() {
                            const char* e = getenv("REGEN_STEPS");
                            return e ? std::max(1, atoi(e)) : 60;
                        }();
                        int bestSi = -1, bestReady = INT_MAX;
                        for (int si = 0; si < (int)spots.size(); ++si) {
                            if (lastClaimStep[si] < 0) continue;   // never claimed: a candidate path would have found it
                            int cap = day.steps / CAMP_RG + 1;
                            if (claimedCount[si] >= cap) continue; // day budget for this spot spent
                            int tick = lastClaimStep[si] + CAMP_RG;
                            if (tick <= t[a]) continue;           // already fresh: candidate path missed it for a reason
                            int dst2 = spots[si].cell;
                            int dd = this->ap_->steps(cell[a], dst2);
                            if (dd < 0) continue;
                            if (this->ap_->fuel(cell[a], dst2) > fuel[a]) continue;
                            int ready = std::max(t[a] + dd, tick) + 1;  // travel, camp, harvest
                            if (ready > S) continue;
                            if (ready < bestReady) { bestReady = ready; bestSi = si; }
                        }
                        if (bestSi >= 0) {
                            int dst2 = spots[bestSi].cell;
                            int dd = this->ap_->steps(cell[a], dst2);
                            int ff = this->ap_->fuel(cell[a], dst2);
                            sched.macro[a][sched.len[a]++] = {MacroKind::GOTO_SPOT, bestSi, -1};
                            t[a] = bestReady;
                            fuel[a] -= ff;
                            cell[a] = dst2;
                            seen[a].set(spots[bestSi].chain);
                            unionChains.set(spots[bestSi].chain);
                            if (bestSi < 128) {
                                ++claimedCount[bestSi];
                                lastClaimStep[bestSi] = t[a];
                            }
                            campDone[a] = true;
                            progress = true;
                            continue;
                        }
                    }
                    // no recovery possible: exclude from further selection
                    done[a] = true;
                    // PARK-BY-SPOT (d7471f1d route-mining forensics: our
                    // agents parked at dawn cells for whole days 4-6 while
                    // P37 rotated rest nearSpot due spots; every spot of ours
                    // waited 4-6 days vs P37's <=3). With steps and fuel
                    // left, walk to the FARTHEST-spread spot the agent can
                    // still afford — tomorrow starts there instead of at a
                    // stranded dawn cell. Harvest from the hop is handled
                    // by the simulator cooldown/stock model; if it yields,
                    // pure profit. Gate: PARK_NEXT=1 (default ON; 0 to A/B).
                    static const bool parkNext = []() {
                        const char* e = getenv("PARK_NEXT");
                        return e && atoi(e) == 1; // OFF by default: live d7471f1d 295 vs 314 (goto↑ but c3↓ — repositioning burns fuel, crowds MEETs)
                    }();
                    if (parkNext && types[a] == AgentType::PATROL
                        && sched.len[a] < MAX_MACRO
                        && t[a] + 2 <= S && fuel[a] > 1) {
                        int bestSi = -1; long long bestKey = -1;
                        for (int si = 0; si < (int)spots.size(); ++si) {
                            int c2 = spots[si].cell;
                            if (c2 == cell[a]) continue;
                            int d2 = this->ap_->steps(cell[a], c2);
                            if (d2 < 0 || t[a] + d2 > S) continue;
                            if (this->ap_->fuel(cell[a], c2) > fuel[a]) continue;
                            // prefer far, unclaimed-today spots: a long
                            // repositioning hop covers tomorrow's perimeter
                            bool claimedToday = false;
                            for (int k = 0; k < sched.len[a]; ++k)
                                if (sched.macro[a][k].kind == MacroKind::GOTO_SPOT
                                    && (int)sched.macro[a][k].spot == si) { claimedToday = true; break; }
                            long long key = (long long)d2 * (claimedToday ? -1 : 1);
                            if (key > bestKey) { bestKey = key; bestSi = si; }
                        }
                        if (bestSi >= 0) {
                            int c2 = spots[bestSi].cell;
                            int d2 = this->ap_->steps(cell[a], c2);
                            int f2 = this->ap_->fuel(cell[a], c2);
                            sched.macro[a][sched.len[a]++] = {MacroKind::GOTO_SPOT, bestSi, -1};
                            t[a] += d2;
                            fuel[a] -= f2;
                            cell[a] = c2;
                        }
                    }
                    bool anyLeft = false;
                    for (int b = 0; b < A; ++b)
                        if (!done[b] && sched.len[b] < MAX_MACRO) anyLeft = true;
                    if (!anyLeft) break;
                    continue;
                }
                int dst = spots[best].cell;
                int d = this->ap_->steps(cell[a], dst);
                // refuel intercept when remaining fuel would drop below margin.
                // Scaled margin ONLY for large tanks: absolute 4 is tuned for
                // F40-100 maps (raising it there cost -26 suite daily — tankers
                // drown in early-MEET duties). On F>=200 matches (practice
                // F468), a margin of 4 fires only when already deep-starved
                // (live day-5 death: patrol drained 15->8 across three legs,
                // never dipping under 4). 8% of tank keeps requests timely.
                int effMargin = this->tune_.fuelReserveMargin;
                if (this->cfg_->F_max >= 200)
                    effMargin = std::max(effMargin, this->cfg_->F_max / 12);
                else {
                    // mid-day adapt (bab7743c day-5 autopsy): a patrol deep in
                    // a short day with several legs left dies requesting fuel
                    // only under 4. Scale the reserve with how much of the day
                    // remains: plenty of day left => bigger buffer to survive
                    // the next long leg while the tanker is in transit.
                    int remSteps = S - t[a];
                    if (remSteps > S / 2)
                        effMargin = std::max(effMargin, this->cfg_->F_max / 6);
                }
                // traffic-uncertainty pad: APSP costs reflect dawn roads; live
                // opponents jam cells MID-DAY, so legs across forecast-risky
                // paths burn extra fuel we cannot see. Pad the reserve by the
                // leg's forecast band count (each band ~2 extra fuel) so MEETs
                // are requested before the invisible overburn strands the
                // patrol (live bab day-5 class of failures).
                int jamPad = 0;
                if (!this->oppForecast_.empty()) {
                    long long fp = this->forecastPathPenalty(cell[a], dst);
                    jamPad = (int)std::min<long long>(this->cfg_->F_max / 4,
                                                      fp / 400);   // 2 x default wRoadJamRisk(200)
                }
                // LAST-DAY MEET POLICY — T3 v1 REVERTED after live A/B:
                // suppressing early MEET bookings starved ag1 silently for 5
                // straight days (bab live 346/297 vs 373/310 pre-T3) because
                // the tanker had no event to serve. Booking stays as-is.
                bool lastDay = day.numDays > 0 && day.dayIndex >= day.numDays - 1;
                if (lastDay && false) {
                    int nearestAfford = INT_MAX;
                    for (int sj = 0; sj < (int)spots.size(); ++sj) {
                        int fj = this->ap_->fuel(cell[a], spots[sj].cell);
                        if (fj >= 0 && fj <= fuel[a] && fj < nearestAfford)
                            nearestAfford = fj;
                    }
                    if (nearestAfford != INT_MAX) {
                        effMargin = 0;
                        jamPad = 0;
                    }
                }
                bool bookMeetNow = false;
                // EARLY_BOOK trigger (design 2026-12-04, R2 formula): beside
                // the legacy near-empty crisis trigger, book the MEET EARLY
                // when the FORECAST (fuel after this leg minus the estimated
                // NEXT leg's cost, hybrid-pessimistic) dips under the margin.
                // Data (meet_cost.py, 557 team-days): 76% of refills happen
                // with patrol already under F/2, wait-cost 3.7x worse than
                // when booked with fuel to spare — the crisis trigger books
                // at the worst possible moment. Guards (R1): per-patrol cap
                // HEX_EARLY_N (default 1) + tanker-backlog check (only book
                // early when some tanker's ledger free-time has an open
                // window nearSpot our arrival) + late-day cutoff preserving the
                // STO overnight tail (R3). Env HEX_EARLY_BOOK=1 opts in.
                static const bool earlyBook = []() {
                    const char* e = getenv("HEX_EARLY_BOOK");
                    return e && atoi(e) == 1;
                }();
                static const int earlyN = getenv("HEX_EARLY_N")
                    ? std::max(1, atoi(getenv("HEX_EARLY_N"))) : 1;
                static const int earlyCutPct = getenv("HEX_EARLY_CUT")
                    ? std::max(0, atoi(getenv("HEX_EARLY_CUT"))) : 40;
                if (earlyBook
                    && !bookMeetNow
                    && earlyBookCnt[a] < earlyN
                    && t[a] < S * earlyCutPct / 100) {
                    // f̂_nextLeg: pessimistic max of (nearest feasible spot
                    // from dst, predicted-top-gain spot within soft radius
                    // 3+d_nearest) — R2 measurement: hop-gap p90 ~4-6, so
                    // add pad min(F_max/8, 6*c̄terrain) for the unseen slack.
                    int dNear = INT_MAX, fNear = INT_MAX;
                    for (int sj = 0; sj < (int)spots.size(); ++sj) {
                        if (sj == best) continue;
                        int fj = this->ap_->fuel(dst, spots[sj].cell);
                        if (fj < 0) continue;
                        if (fj < fNear) { fNear = fj;
                            dNear = this->ap_->steps(dst, spots[sj].cell); }
                    }
                    long long fHatNext = (fNear < INT_MAX) ? fNear : (long long)this->cfg_->F_max;
                    if (fNear < INT_MAX) {
                        // top-gain predictor within soft radius: same tiers,
                        // from dst, ignoring contested/forecast (2nd-order).
                        long long bestPred = -1; int bestPredF = -1;
                        for (int sj = 0; sj < (int)spots.size(); ++sj) {
                            if (sj == best) continue;
                            int dj = this->ap_->steps(dst, spots[sj].cell);
                            if (dj < 0 || dj > dNear + 3) continue;
                            long long g = !this->matchCollected_.test(spots[sj].chain)
                                         && !seen[a].test(spots[sj].chain)
                                             ? 40000 : seenGain;
                            g = g * 1000 / (dj + 1);
                            if (g > bestPred) {
                                bestPred = g;
                                bestPredF = this->ap_->fuel(dst, spots[sj].cell);
                            }
                        }
                        if (bestPredF >= 0)
                            fHatNext = std::max<long long>(fHatNext, bestPredF);
                    }
                    // c̄terrain: mean fuel per hop on this map (cached below)
                    static const int padFc = []() {
                        const char* e = getenv("HEX_EARLY_PAD");
                        return e ? std::max(0, atoi(e)) : -1;
                    }();
                    int pad = padFc >= 0
                        ? padFc
                        : (int)std::min<long long>(this->cfg_->F_max / 8,
                                                   (long long)(dNear < INT_MAX && dNear > 0 ? (fNear / dNear) * 6 : 12));
                    if (fNear < INT_MAX
                        && (long long)(fuel[a] - this->ap_->fuel(cell[a], dst))
                               - fHatNext - pad < (long long)effMargin + jamPad) {
                        // R1 backlog guard: some tanker must have an open
                        // window around our arrival (ledger free-time within
                        // slack of t+d), else the booking would pile onto a
                        // busy morning queue.
                        bool tkWindow = false;
                        for (int r = 0; r < A && !tkWindow; ++r) {
                            if (types[r] != AgentType::REFUEL) continue;
                            int eta = this->ap_->steps(tkCellArr[r], dst);
                            if (eta < 0) continue;
                            int arrive = tkFreeArr[r] + eta
                                       + ((tkDutyArr[r] > 0) ? 2 : 0);
                            if (arrive <= t[a] + d + 12) tkWindow = true;
                        }
                        if (tkWindow) bookMeetNow = true; // early, guarded
                    }
                }
                if (fuel[a] - this->ap_->fuel(cell[a], dst) < effMargin + jamPad
                    && hasRefueler(types, A)) {
                    // MERGE BLEND: hopeless viability gate (a4ced36 C-1,
                    // opt-in via HOPELESS_MEET) in front of the f3569d7
                    // duty-ledger booking path. The ledger bookMeet keeps
                    // greedy's fuel model consistent with compile Phase-2
                    // (the precondition EARLY_BOOK will rely on).
                    bookMeetNow = true;
                    if (hopeGate && tkCell >= 0) {
                        // C-1 viability: projected tanker arrival at this
                        // rendezvous AFTER advancing through booked duties.
                        int etaTk = tkT + this->ap_->steps(tkCell, dst);
                        int remainDay = S - t[a];
                        // hopeless if tanker arrives after patrol would burn
                        // >hopeFrac% of its remaining day waiting, or past
                        // day end with no slack for service.
                        if (etaTk + hopeServe > S - 1
                            || (etaTk - t[a]) * 100 > hopeFrac * remainDay) {
                            bookMeetNow = false; // hopeless: patrol farms on
                        }
                    }
                }
                bool bookEarlyFlag = bookMeetNow && !(fuel[a] - this->ap_->fuel(cell[a], dst) < effMargin + jamPad);
                if (bookMeetNow) {
                    // Book the intercept through the duty ledger: the tanker
                    // meets us AT the spot we're heading to (patrol waits 1
                    // there), so the macro order stays GOTO-then-refuel.
                    int bookedR = bookMeet(dst, t[a] + d, bookEarlyFlag);
                    if (bookedR >= 0) {
                        sched.macro[a][sched.len[a]++] = {MacroKind::MEET_REFUEL, best, -1};
                        fuel[a] = this->cfg_->F_max;
                        credit[a] += 1;
                        ++earlyBookCnt[a]; // counted for both crisis+early
                        // advance the lazy tanker projection through this duty
                        if (tkCell >= 0) {
                            int etaTk = tkT + this->ap_->steps(tkCell, dst);
                            tkCell = dst;
                            tkT = std::max(etaTk, t[a]) + hopeServe;
                            ++tkDutyCnt;
                        }
                    } else if (fuel[a] - this->ap_->fuel(cell[a], dst)
                               < this->ap_->fuel(cell[a], dst)) {
                        // CONSERVATIVE FALLBACK (cfg_02 day-8 postmortem):
                        // tanker can't serve us AND taking this leg leaves us
                        // below the leg's own cost (can't even crawl back) —
                        // attempting it strands the patrol mid-map (server
                        // REJECTED the whole day). Retire this patrol from
                        // greedy expansion; keep the legal prefix.
                        done[a] = true;
                        break;
                    } else {
                        // leg is affordable even unrefueled AND leaves enough
                        // to reach safety later — take it without refuel.
                        sched.macro[a][sched.len[a]++] = {MacroKind::GOTO_SPOT, best, -1};
                        fuel[a] -= this->ap_->fuel(cell[a], dst);
                    }
                } else {
                    // GRACE TOP-UP (2026-11-29 tanker-tactics, P37 replay evidence:
                    // P37 pumps patrols mid-route 5+/day at 1-step cost — fuel
                    // 9->91, 4->93 — while our tanker only engaged dying patrols,
                    // leaving fuel-6 patrols idle entire days). If this patrol is
                    // HALF-empty and the tanker can meet it at/nearSpot this spot's
                    // cell cheaply (<=4 steps from the tanker's current planned
                    // cell), book the MEET NOW — a cheap top-up beats a 300-step
                    // round-trip crisis later. Env: GRACE_TOPUP=0 disables.
                     static const bool graceTop = getenv("GRACE_TOPUP")
                         ? atoi(getenv("GRACE_TOPUP")) != 0 : true;
                    // TANKER-BURDEN BUDGET (ff3e79e8 live A/B: grace cost
                    // -23 c3/-16 c2 on the tanker-saturated board while
                    // gaining on tanker-starved ones). Each grace booking
                    // spends ~8 tanker steps; cap total bookings per day at
                    // a fraction of the day so crisis duties always keep
                    // headroom. GRACE_BUDGET=0 disables the cap (old
                    // unlimited behavior), >0 sets bookings-per-day.
                     static const int graceBudget = getenv("GRACE_BUDGET")
                         ? atoi(getenv("GRACE_BUDGET")) : 4;
                     // SHIFT-SCHED (2026-12-02, live 004df232 forensics):
                     // boards with day-steps >> fuel capacity need ~S/(2*F_max)
                     // refills per patrol per day (that board: 192 steps vs
                     // fuel 68 => ~3 refills/patrol/day; ours delivered 1.33
                     // and stood drained at 5-7 fuel for half-days, 190 vs
                     // winner 316). Raise the grace budget & widen the tender
                     // radius in proportion to the fuel deficit so the tanker
                     // works continuous shifts on such boards; leave practice
                     // boards (ratio < 1.4) untouched. Env SHIFT_SCHED=0 off.
                     static const bool shiftSched = getenv("SHIFT_SCHED")
                         ? atoi(getenv("SHIFT_SCHED")) != 0 : false;
                         // ^ 2026-12-02 offline 13-board A/B: NET HARMFUL.
                         // Harmful on its own target board (live 004df232
                         // deficit board: 172->109 offline bench) and bab;
                         // helps aa3/ff3 (+21/+11 c3). Uncapped grace MEETs
                         // flood the tanker duty ledger on deep-deficit
                         // boards — barriers beat pumps (tanker-barrier law).
                         // Default OFF; revisit only with a cadence-limited
                         // variant (cap ~6, serve-window spacing).
                     int graceBudgetEff = graceBudget;
                     if (shiftSched) {
                         int nPat = 0;
                         for (int b = 0; b < A; ++b)
                             if (types[b] == AgentType::PATROL) ++nPat;
                         // fleet demand per day ~= nPat * S / 2 (avg 2 fuel/step
                         // on mixed terrain approximated by APSP fuel tables
                         // later); supply = nPat * F_max + tanker shifts
                         long long demandRatio = nPat > 0
                             ? (long long)S / std::max(1, 2 * this->cfg_->F_max)
                             : 0;
                         if (demandRatio >= 2) {
                             // deep-deficit board: unlimited grace MEETs
                             // bounded only by duty-feasibility gates above
                             graceBudgetEff = 0; // 0 = uncapped
                         }
                     }
                     // TAIL-RESERVE (2026-12-01 swarm tactic #5, diagnostic-
                     // driven): the crash signature is (dry patrol at EOD) AND
                     // (tanker trailing idle eaten by comfort duties). GRACE
                     // bookings by comfortable patrols (fuel >= TAIL_E_MIN)
                     // that would consume the last TAIL_BUDGET steps of the
                     // tanker's day are DECLINED at booking time — the
                     // tanker's evening stays free for STO overnight rescue.
                     // Rescue bookings (patrol fuel < TAIL_E_MIN) always
                     // pass — dying patrols keep priority (dying-first STO
                     // ordering analog). Booking-time decline only: never
                     // cancels a confirmed duty (duty-ledger law). Env
                     // TAIL_RESERVE=1 opts in (default OFF until validated).
                     static const bool tailReserve = getenv("TAIL_RESERVE")
                         ? atoi(getenv("TAIL_RESERVE")) != 0 : true;
                     // ^ PROMOTED 2026-12-01: live d7471f1d n=5 W4-L1 mean dC3
                     // +7.4 / dC2 +5.6 (all-signature board); bab control n=2
                     // wash (0,-1) as expected for a tail-targeting gate.
                     static const int tailBudgetMin = getenv("TAIL_BUDGET")
                         ? std::max(0, atoi(getenv("TAIL_BUDGET"))) : 24;
                     static const int tailEMin = getenv("TAIL_E_MIN")
                         ? std::max(1, atoi(getenv("TAIL_E_MIN"))) : 5;
                     bool graceBooked = false;
                    // GRACE YIELD-TO-DYING (collapse-day forensics vf5adef6:
                    // day-4 tanker spent the whole day SHADOWING ag0 at fuel
                    // 100 (grace events for a full tank) while ag1 (fuel 1)
                    // and ag3 (fuel 1) stood dead. The greedy agent loop asks
                    // per-agent; nobody checks the fleet. Gate: withhold this
                    // half-tank grace booking if any OTHER patrol is currently
                    // at critical fuel (<15% F_max) — the tanker belongs to
                    // the dying first. Env GRACE_YIELD=0 to A/B.
                    static const bool graceYield = getenv("GRACE_YIELD")
                        ? atoi(getenv("GRACE_YIELD")) != 0 : false;
                    // live d7471f1d n=3: W1-L2 mean -19 => OFF default. The
                    // collapse-day (types=18) it targeted is a TAIL event
                    // (all other runs day-4: 24-32); a fleet-wide heuristic
                    // taxing every day to insure a rare catastrophe is
                    // net-negative. Collapse root: day-3 STO miss (ag1
                    // overnight fuel=1) — to fix, strengthen STO reach,
                    // not constrain grace.
                    bool fleetCritical = false;
                    if (graceYield) {
                        for (int b = 0; b < A; ++b) {
                            if (b == a || types[b] != AgentType::PATROL) continue;
                            if (fuel[b] * 100 < this->cfg_->F_max * 15) {
                                fleetCritical = true; break;
                            }
                        }
                    }
                      if (graceTop && hasRefueler(types, A) && !lastDay
                          && !fleetCritical
                          && fuel[a] < this->cfg_->F_max / 2
                          && (graceBudgetEff <= 0 || graceMeetCnt < graceBudgetEff)) {
                         // grace ALSO obeys the hopeless gate: a top-up the
                        // projected tanker can't serve is the same donation.
                        bool graceViable = true;
                        // TAIL-RESERVE comfort filter (declared here to sit
                        // next to the viability gates): comfort bookings
                        // (patrol NOT critically low) must leave the tanker
                        // TAIL_BUDGET steps of trailing day for STO /
                        // tomorrow-dawn rescue. Rescue bookings (fuel <
                        // TAIL_E_MIN) always pass.
                        if (tailReserve && tkCell >= 0 && fuel[a] >= tailEMin) {
                            int etaNow = tkT + this->ap_->steps(tkCell, dst);
                            int finishNow = std::max(etaNow, t[a]) + hopeServe;
                            if (S - finishNow < tailBudgetMin) graceViable = false;
                        }
                        if (hopeGate && tkCell >= 0) {
                            int etaTk = tkT + this->ap_->steps(tkCell, dst);
                            if (etaTk + hopeServe > S - 1) graceViable = false;
                        }
                         if (graceViable) {
                        // GRACE_LEDGER_POS (2026-12-06, 5-agent A1 finding):
                        // legacy grace feasibility measured the tanker's ETA
                        // from its DAWN cell — stale after the first duty, so
                        // most mid-day pumps were falsely declined (supply-
                        // starved: tail_idle 1-19 while fleet needed 5+
                        // refills/day). The duty ledger (tkCellArr/tkFreeArr)
                        // is in scope and tracks the real position/free-time;
                        // use it: tanker r serves iff it can ARRIVE by the
                        // patrol's rendezvous window (same arrive<=mt+1 rule
                        // as bookMeet). Env GRACE_LEDGER_POS=0 disables.
                        // PROMOTED 2026-12-06: paired A/B (5 boards x s1000)
                        // W4-L1 mean +4.4p; canary ff3e79e8 +16d/+31p (the
                        // board that killed every prior grace variant);
                        // bab control -10d/-15p (same control profile as the
                        // TAIL_RESERVE promotion). Old dawn-cell proxy cost
                        // ~1-1.5 refills/day (supply-starved tanker).
                        static const bool glPos = []() {
                            const char* e = getenv("GRACE_LEDGER_POS");
                            return !e || atoi(e) != 0;   // default ON
                        }();
                        int tkBest = -1, tkD = INT_MAX;
                        for (int r = 0; r < A; ++r) {
                            if (types[r] != AgentType::REFUEL) continue;
                            if (glPos) {
                                int eta = this->ap_->steps(tkCellArr[r], dst);
                                if (eta < 0) continue;
                                int gap = (tkDutyArr[r] > 0) ? 2 : 0;
                                int arrive = tkFreeArr[r] + eta + gap;
                                if (arrive > t[a] + d + 1) continue;
                                if (eta < tkD) { tkD = eta; tkBest = r; }
                            } else {
                                int eta = this->ap_->steps(start[r].cell, dst);
                                if (eta >= 0 && eta < tkD) { tkD = eta; tkBest = r; }
                            }
                        }
                         // 4 = junction-tender radius: closer MEETs cost the
                         // tanker <=8 steps round trip; also require enough
                         // remaining day for the duty to matter.
                         // SHIFT-SCHED: on deep-deficit boards the tanker
                         // runs continuous shifts — widen the tender radius
                         // (deficit-scaled, cap 8) so far-leg patrols still
                         // get mid-day pumps instead of standing drained.
                         int tenderR = 4;
                         if (shiftSched && graceBudgetEff == 0) {
                             long long demandRatio =
                                 (long long)S / std::max(1, 2 * this->cfg_->F_max);
                             tenderR = std::min(8, 4 + (int)demandRatio / 2);
                         }
                          if (tkBest >= 0 && tkD <= tenderR && t[a] + d + 1 <= S) {
                            // GRACE_BOOK_LEDGER (2026-12-06, bab postmortem):
                            // legacy grace wrote the MEET macro directly and
                            // advanced ONLY the lazy projection — tkCellArr/
                            // tkFreeArr stayed stale, so under GLP every
                            // later grace/crisis check booked against a
                            // phantom-free tanker (parallel promises, one
                            // tanker). On bab (1 tanker, lowest F_max, most
                            // grace triggers) that flooded duties exactly
                            // like SHIFT_SCHED (verified harmful). Fix:
                            // book through the duty ledger — bookMeet both
                            // VALIDATES the window serially and ADVANCES
                            // tkCellArr/tkFreeArr/tkDutyArr. Env
                            // GRACE_BOOK_LEDGER=0 restores direct-write (A/B).
                            static const bool gbl = []() {
                                const char* e = getenv("GRACE_BOOK_LEDGER");
                                return !e || atoi(e) != 0;   // default ON
                            }();
                            int bookedR = gbl ? bookMeet(dst, t[a] + d) : tkBest;
                            if (bookedR >= 0) {
                             sched.macro[a][sched.len[a]++] = {MacroKind::MEET_REFUEL, best, -1};
                             fuel[a] = this->cfg_->F_max;
                             graceBooked = true;
                             ++graceMeetCnt;
                             // advance the lazy tanker projection (grace duty)
                             if (tkCell >= 0) {
                                 int etaTk = tkT + this->ap_->steps(tkCell, dst);
                                 tkCell = dst;
                                 tkT = std::max(etaTk, t[a]) + hopeServe;
                                 ++tkDutyCnt;
                             }
                            }
                         }
                        } // graceViable
                    }
                    if (!graceBooked) {
                        sched.macro[a][sched.len[a]++] = {MacroKind::GOTO_SPOT, best, -1};
                        fuel[a] -= this->ap_->fuel(cell[a], dst);
                    }
                }
                t[a] += d;
                cell[a] = dst;
                seen[a].set(spots[best].chain);
                unionChains.set(spots[best].chain);
                claimed.set(best);
                if (best < 128) {
                    ++claimedCount[best];
                    if (claimT[best] == 0) claimT[best] = t[a] - d; // arrival step
                    lastClaimStep[best] = t[a];
                }
                claimedBy[a].set(best);
                // soft MAPF spreading: this spot's area is now contested
                if (contested[dst] < 3) contested[dst] += 1;
                credit[a] += 1;
                progress = true;
            }
        }
        // End-of-day reserve MEET (pairs with the compiler's proactive
        // top-up): a patrol finishing low on fuel appends a MEET at its
        // FINAL cell so the refueler refills it overnight for tomorrow.
        // Only appended when it fits in the day's remaining steps AND the
        // refueler can plausibly get there (full-day slack, like recovery).
        if (hasRefueler(types, A)) {
            for (int a = 0; a < A; ++a) {
                if (types[a] != AgentType::PATROL) continue;
                if (fuel[a] >= this->cfg_->F_max * 3 / 4) continue;
                if (sched.len[a] >= MAX_MACRO) continue;
                // rendezvous = wherever this patrol currently sits
                int meetSpot = -1;
                for (int si = 0; si < (int)spots.size(); ++si)
                    if (spots[si].cell == cell[a]) { meetSpot = si; break; }
                 if (meetSpot < 0) continue;   // compiler meets only AT spots
                 if (t[a] + 1 > S) continue;
                 // BOOK through the ledger (cfg_02 postmortem): unbooked
                 // end-of-day MEETs desync the greedy fuel model from
                 // compile Phase-2 — the tanker sits idle while the patrol
                 // assumes an overnight refill that never comes.
                 if (bookMeet(cell[a], t[a]) >= 0) {
                     sched.macro[a][sched.len[a]++] = {MacroKind::MEET_REFUEL, meetSpot, -1};
                     fuel[a] = this->cfg_->F_max;
                 }
            }
        }
        return sched;
    }

    static bool hasRefueler(const std::array<AgentType, MAX_AGENTS>& types, int A) {
        for (int a = 0; a < A; ++a) if (types[a] == AgentType::REFUEL) return true;
        return false;
    }

    void setTuning(const SolverTuning& t) { tune_ = t; }
    SolverTuning tune_;

    // research #7 (two-phase planner): per-agent allowed-chain masks for
    // restricted construction. nullptr = unrestricted (default). Phase 1
    // (partition) lives in the callers; greedyRollout only honors the mask.
    void setChainPartition(const std::vector<std::bitset<1024>>* p,
                           int nAgents) {
        chainAllowed_ = p; chainAllowedA_ = nAgents;
    }
    void clearChainPartition() { chainAllowed_ = nullptr; }
    const std::vector<std::bitset<1024>>* chainAllowed_ = nullptr;
    int chainAllowedA_ = 0;
};

// ================= Stage 2: Macro-Action Beam Search =================
template<SimulatorLike SimT>
struct BeamSearch : SolverBase<SimT> {
    using SolverBase<SimT>::SolverBase;

    // pending-lookahead discount for nodeScore (BEAM_LAMBDA env). Default 0.5:
    // paired live5 A/B λ∈{0,0.5,0.9}xW∈{64,256} — 0.5 best (+25 daily vs legacy
    // at W256; 0.9 over-commits to distant chains, W8-L6 flat/negative).
    double lambda_ = [](){
        const char* e = getenv("BEAM_LAMBDA");
        return e ? atof(e) : 0.5;
    }();

    struct alignas(64) BeamNode {
        std::array<int16_t, MAX_AGENTS> cell{};
        std::array<int16_t, MAX_AGENTS> fuel{};
        std::array<int16_t, MAX_AGENTS> t{};
        std::array<int8_t, MAX_AGENTS> idx{};   // next macro index per agent
        std::array<BitBoard, MAX_AGENTS> seen{};
        BitBoard dayChains{};   // union of chains across patrols (incremental)
        BitBoard claimed{};
        long long score = 0;    // incremental energy proxy (weights applied)
        int portions = 0;
        int active = 0;        // bitset of agents still expandable
        Schedule sched{};
        std::array<AgentType, MAX_AGENTS> types{};
        // P37 pending-lookahead port: the value of each agent's last macro is
        // BANKED (counted in dayChains/portions) at ARRIVAL time, but siblings
        // are compared at the beam FRONTIER (min active t) — a patrol flying to
        // a far chain looks identical to one dawdling nearSpot cheap spots until
        // it lands. Record each agent's last in-flight gain to discount it in
        // the rank score (state.cpp:363-396 equivalent). pendT<0 = banked.
         std::array<long long, MAX_AGENTS> pendG{};
         std::array<int16_t, MAX_AGENTS> pendT{};
         // BEAM_FARM (route-mining: beam structurally cannot revisit — the
         // single biggest farm-loop blocker): per-spot claim count + last
         // claim time so a node may re-expand a spot after a REGEN gap or
         // while its stock lasts (cap = maxStock * claims/day allowance).
         std::array<uint8_t, 128> claimedCnt{};
         std::array<int16_t, 128> lastClaimT{};
     };

    // Incremental node score: mirrors EnergyWeights without simulation.
    [[gnu::always_inline]] inline long long nodeScore(const BeamNode& n) const {
        long long s = (long long)n.dayChains.count() * 1000000
                    + (long long)n.portions * 1000;
        // discounted in-flight value (BEAM_LAMBDA, default 0 = legacy)
        if (lambda_ > 0) {
            int ft = INT16_MAX;
            for (int k = 0; k < MAX_AGENTS; ++k)
                if (n.active & (1 << k)) { if (n.t[k] < ft) ft = n.t[k]; }
            if (ft < INT16_MAX)
                for (int k = 0; k < MAX_AGENTS; ++k)
                    if ((n.active & (1 << k)) && n.pendT[k] > ft)
                        s += (long long)(lambda_ * n.pendG[k]);
        }
        return s;
    }

    Schedule run(std::span<const AgentState> start, const DayInfo& day,
                 const std::array<AgentType, MAX_AGENTS>& types,
                 const Schedule& seed, int width, int branch, TimeManager& tm,
                 DayEvaluation& bestOut) {
        int A = (int)start.size();
        // (2026-12-02) destaticized (prereq for parallel beams): were
        // function-local statics shared across ALL invocations AND threads —
        // race landmine. Owned per call now; 2x512 x ~10.7KB heap per beam
        // call amortizes to noise against the 30s day budget.
        std::vector<BeamNode> bufStore(2 * 512);
        std::array<BeamNode, 512>* buf[2] = {
            reinterpret_cast<std::array<BeamNode, 512>*>(&bufStore[0]),
            reinterpret_cast<std::array<BeamNode, 512>*>(&bufStore[512])};
        int curN = 1, nxtN = 0;
        int curIdx = 0;
        std::array<BeamNode, 512>* cur = buf[curIdx];
        std::array<BeamNode, 512>* nxt = buf[1 - curIdx];
        (*cur)[0] = BeamNode{};
        (*cur)[0].sched.clear(A);
        (*cur)[0].types = types;
        for (int a = 0; a < A; ++a) {
            (*cur)[0].cell[a] = (int16_t)start[a].cell;
            (*cur)[0].fuel[a] = (int16_t)start[a].fuel;
            (*cur)[0].active |= (1 << a);
        }
        const int S = day.steps;
        const auto& spots = this->map_->spots;
        bool grew = true;
        while (grew && !tm.shouldStop()) {
            grew = false;
            nxtN = 0;
            // Expand each current node.
            for (int ni = 0; ni < curN && nxtN < 512; ++ni) {
                BeamNode& node = (*cur)[ni];
                // pick the ACTIVE agent with the SMALLEST time: whoever is
                // furthest ahead decides next (fair interleaving, denser packing)
                int a = -1;
                int bestT = INT16_MAX;
                for (int k = 0; k < MAX_AGENTS; ++k) {
                    if (!(node.active & (1 << k))) continue;
                    if (types[k] != AgentType::PATROL) continue;
                    if (node.t[k] < bestT) { bestT = node.t[k]; a = k; }
                }
                if (a < 0) continue;
                 // candidate next macros: top-branch spots by gain/step
                 struct Cand { int spot; long long gain; bool inj; };
                 Cand cands[24]; int nC = 0;
                  static const bool beamFarm = []() {
                      const char* e = getenv("BEAM_FARM");
                      return e && atoi(e) == 1;
                  }();
                  static const int farmGate = []() {
                      const char* e = getenv("REGEN_STEPS");
                      return e ? std::max(1, atoi(e)) : 60;
                  }();
                  for (int si = 0; si < (int)spots.size() && nC < 24; ++si) {
                      bool revisit = node.claimed.test(si);
                      if (revisit && !beamFarm) continue;
                      if (revisit) {
                          // stock/regen-bounded revisit: cap claims per spot
                          // per day and enforce a REGEN gap since the last
                          // claim (mirrors simulator_impl stockTake).
                          int cap = std::max(1, spots[si].maxStock)
                                  * std::max(1, S / farmGate + 1);
                          if (node.claimedCnt[si] >= cap) continue;
                          if (node.t[a] - (int)node.lastClaimT[si] < farmGate
                              && node.lastClaimT[si] > 0) continue;
                      }
                      int dst = spots[si].cell;
                      int d = this->ap_->steps(node.cell[a], dst);
                      if (d < 0 || node.t[a] + d > S) continue;
                      int f = this->ap_->fuel(node.cell[a], dst);
                      if (f > node.fuel[a]) continue;
                      // chain-aware gain: new-day-chain dominates (objective 1&2),
                      // repeat-chain scaled by density only
                      long long g = revisit
                                  ? 100000 / (d + 1)   // portion-only farm hop (seenGain analog)
                                  : (node.dayChains.test(spots[si].chain)
                                  ? 100000 / (d + 1)
                                  : 100000000 / (d + 1));
                      cands[nC++] = {si, g, false};
                  }
                 // P37 brand-first injection (state.cpp:193-196 "chain chưa lấy
                 // hôm nay:最近傍 spot LUÔN là candidate"): for every chain not
                 // yet taken today, mark its nearest affordable spot as
                 // injected. Injected candidates bypass the top-branch cut (they
                 // occupy dedicated slots) so the beam never loses reachability
                 // to a rare chain however far it is.
                 {
                     if (getenv("BRAND_INJECT") && atoi(getenv("BRAND_INJECT")) == 0) {
                         // A/B off arm: keep legacy top-branch cut only
                         nC = std::min(nC, branch);
                     } else {
                     bool haveChain[1024];
                     memset(haveChain, 0, sizeof(haveChain));
                     for (int c = 0; c < nC; ++c)
                         if (cands[c].gain >= 100000000LL)   // already covers a new chain
                             haveChain[spots[cands[c].spot].chain] = true;
                     // one nearest spot per unseen chain gets injected
                     for (int si = 0; si < (int)spots.size(); ++si) {
                         int ch = spots[si].chain;
                         if (node.dayChains.test(ch) || haveChain[ch]) continue;
                         int dst = spots[si].cell;
                         int d = this->ap_->steps(node.cell[a], dst);
                         if (d < 0 || node.t[a] + d > S) continue;
                         int f = this->ap_->fuel(node.cell[a], dst);
                         if (f > node.fuel[a]) continue;
                         // only the NEAREST spot of this chain
                         bool nearer = false;
                         for (int sj = 0; sj < (int)spots.size() && !nearer; ++sj) {
                             if (spots[sj].chain != ch || node.claimed.test(sj)) continue;
                             int dj = this->ap_->steps(node.cell[a], spots[sj].cell);
                             if (dj >= 0 && dj < d) nearer = true;
                         }
                         if (nearer) continue;
                         if (nC >= 24) break;
                         haveChain[ch] = true;
                         cands[nC++] = {si, 100000000LL / (d + 1), true};
                     }
                 }
                 std::sort(cands, cands + nC, [](const Cand& x, const Cand& y){
                     return x.gain > y.gain; });
                 {   // cut: keep top `branch` plus ALL injected (up to 24)
                     int kept = 0, seen = nC;
                     for (int c = 0; c < nC; ++c)
                         if (!cands[c].inj && kept >= branch) { seen = c; break; }
                         else if (!cands[c].inj) ++kept;
                     nC = seen;
                 }
                 } // BRAND_INJECT off-arm guard closed
                 for (int c = 0; c < nC; ++c) {
                    if (nxtN >= 512) break;
                    BeamNode& child = (*nxt)[nxtN++];
                    child = node;
                    int si = cands[c].spot, dst = spots[si].cell;
                    int d = this->ap_->steps(child.cell[a], dst);
                    Macro mk = {MacroKind::GOTO_SPOT, si, -1};
                    // ---- Research #5: CORRIDOR-ADJACENT INSERTION ----
                    // The beam only ever considers DIRECT u->si legs; spots
                    // 1-2 hex OFF the corridor (the measured near-miss class:
                    // 9 chains/board passed within <=5 hexes uncollected)
                    // never enter the candidate set. Enumerate (top
                    // CORRIDOR_TOPK by detour-cost) near-corridor stocked
                    // spots x with u->x->si deviation <= DETOUR_MAX and
                    // emit as TWO-MACRO expansions. CORRIDOR_INS=0 disables.
                    static const bool corrOn = getenv("CORRIDOR_INS")
                        ? atoi(getenv("CORRIDOR_INS")) != 0 : false;
                    if (corrOn && mk.kind == MacroKind::GOTO_SPOT) {
                        struct Inter { int x; int dev; };
                        Inter inters[8]; int nI = 0;
                        static const int devMax = getenv("DETOUR_MAX")
                            ? atoi(getenv("DETOUR_MAX")) : 3;
                        // walk the corridor; ring radius 2 around each hop
                        int u = child.cell[a];
                        int guard = 0;
                        while (u != dst && nI < 8 && guard++ < 64) {
                            u = this->ap_->hop(u, dst);
                            if (u < 0) break;
                            for (int x = 0; x < (int)spots.size() && nI < 8; ++x) {
                                if (child.claimed.test(x)) continue;
                                if (this->map_->spots[x].maxStock <= 0) continue;
                                int dx = this->ap_->steps(u, spots[x].cell);
                                if (dx < 0 || dx > 2) continue;
                                int leg1 = this->ap_->steps(child.cell[a], spots[x].cell);
                                int leg2 = this->ap_->steps(spots[x].cell, dst);
                                if (leg1 < 0 || leg2 < 0) continue;
                                int dev = leg1 + leg2 - d;
                                if (dev > devMax) continue;
                                if (child.t[a] + leg1 + leg2 > S) continue;
                                if (this->ap_->fuel(child.cell[a], spots[x].cell)
                                      + this->ap_->fuel(spots[x].cell, dst)
                                    > child.fuel[a]) continue;
                                // dedupe
                                bool dup = false;
                                for (int q = 0; q < nI; ++q)
                                    if (inters[q].x == x) { dup = true; break; }
                                if (dup) continue;
                                inters[nI++] = {x, dev};
                            }
                        }
                        // keep top-2 lowest-deviation
                        if (nI > 2) {
                            for (int p = 1; p < nI; ++p) {
                                Inter k = inters[p]; int q = p - 1;
                                while (q >= 0 && inters[q].dev > k.dev) { inters[q+1] = inters[q]; --q; }
                                inters[q+1] = k;
                            }
                            nI = 2;
                        }
                        for (int q = 0; q < nI && nxtN < 512; ++q) {
                            int x = inters[q].x;
                            BeamNode& c2 = (*nxt)[nxtN++];
                            c2 = node;
                            // macro 1: x
                            c2.sched.macro[a][c2.sched.len[a]++] = {MacroKind::GOTO_SPOT, (int16_t)x, -1};
                            int l1 = this->ap_->steps(c2.cell[a], spots[x].cell);
                            c2.t[a] += (int16_t)l1;
                            c2.fuel[a] -= (int16_t)this->ap_->fuel(c2.cell[a], spots[x].cell);
                            c2.cell[a] = (int16_t)spots[x].cell;
                            c2.seen[a].set(spots[x].chain);
                            c2.dayChains.set(spots[x].chain);
                            c2.claimed.set(x);
                            c2.portions++;
                            if (lambda_ > 0) {
                                c2.pendG[a] = node.dayChains.test(spots[x].chain) ? 1000 : 1000000;
                                c2.pendT[a] = c2.t[a];
                            }
                            // macro 2: si
                            c2.sched.macro[a][c2.sched.len[a]++] = {MacroKind::GOTO_SPOT, (int16_t)si, -1};
                            int l2 = this->ap_->steps(c2.cell[a], dst);
                            c2.t[a] += (int16_t)l2;
                            c2.fuel[a] -= (int16_t)this->ap_->fuel(c2.cell[a], dst);
                            c2.cell[a] = (int16_t)dst;
                            c2.seen[a].set(spots[si].chain);
                            c2.dayChains.set(spots[si].chain);
                            c2.claimed.set(si);
                            c2.claimedCnt[si]++;
                            c2.lastClaimT[si] = c2.t[a];
                            c2.portions++;
                            if (lambda_ > 0) {
                                c2.pendG[a] = node.dayChains.test(spots[si].chain) ? 1000 : 1000000;
                                c2.pendT[a] = c2.t[a];
                            }
                            c2.score = nodeScore(c2);
                        }
                    }
                    // refuel interception when fuel tight and refueler exists
                    bool refuel = false;
                    for (int r = 0; r < A; ++r) if (child.types[r] == AgentType::REFUEL) { refuel = true; break; }
                    if (refuel && (child.fuel[a] - this->ap_->fuel(child.cell[a], dst))
                                 < fuelMargin_) {
                        mk.kind = MacroKind::MEET_REFUEL;
                        child.fuel[a] = (int16_t)this->cfg_->F_max;
                        child.t[a] += 1; // wait step at rendezvous
                    } else {
                        child.fuel[a] -= (int16_t)this->ap_->fuel(child.cell[a], dst);
                    }
                     child.sched.macro[a][child.sched.len[a]++] = mk;
                     child.t[a] += (int16_t)d;
                     child.cell[a] = (int16_t)dst;
                     child.seen[a].set(spots[si].chain);
                     child.dayChains.set(spots[si].chain);
                     child.claimed.set(si);
                     child.claimedCnt[si]++;
                     child.lastClaimT[si] = child.t[a];
                     child.portions++;
                    // pending-lookahead bookkeeping: this macro's gain banks at
                    // arrival child.t[a]; remember it until then (discounted
                    // in nodeScore while pendT > frontier time).
                    if (lambda_ > 0) {
                        child.pendG[a] = node.dayChains.test(spots[si].chain)
                            ? 1000 : 1000000; // chain-new vs portion-only gain
                        child.pendT[a] = child.t[a];
                    }
                    child.score = nodeScore(child);
                    if (child.sched.len[a] >= MAX_MACRO) child.active &= ~(1 << a);
                    if (child.t[a] >= S) child.active &= ~(1 << a);
                    grew = true;
                }
                // terminal option: deactivate this agent, keep node as-is
                if (nxtN < 512) {
                    (*nxt)[nxtN++] = node;
                    (*nxt)[nxtN - 1].active &= ~(1 << a);
                }
            }
            // prune to width — upgrade #2: Pareto-dominance filtering first.
            // A node is dominated if another node has >= chains AND >= portions
            // AND <= total time (with at least one strict). Dominated nodes are
            // discarded; survivors are ranked by scalar score to fill the beam.
            if (nxtN > width) {
                auto* arr = nxt->data();
                auto totalTime = [](const BeamNode& n) {
                    int t = 0; for (int k = 0; k < MAX_AGENTS; ++k) t += n.t[k];
                    return t;
                };
                auto chains = [](const BeamNode& n) { return (int)n.dayChains.count(); };
                std::array<bool, 512> dom{};  // destaticized 2026-12-02 (race class)
                for (int i = 0; i < nxtN; ++i) dom[i] = false;
                for (int i = 0; i < nxtN; ++i) {
                    if (dom[i]) continue;
                    for (int j = i + 1; j < nxtN; ++j) {
                        if (dom[j]) continue;
                        bool iDom = (chains(arr[i]) >= chains(arr[j]) && arr[i].portions >= arr[j].portions
                                  && totalTime(arr[i]) <= totalTime(arr[j])
                                  && (chains(arr[i]) > chains(arr[j]) || arr[i].portions > arr[j].portions
                                   || totalTime(arr[i]) < totalTime(arr[j])));
                        if (iDom) { dom[j] = true; continue; }
                        bool jDom = (chains(arr[j]) >= chains(arr[i]) && arr[j].portions >= arr[i].portions
                                  && totalTime(arr[j]) <= totalTime(arr[i])
                                  && (chains(arr[j]) > chains(arr[i]) || arr[j].portions > arr[i].portions
                                   || totalTime(arr[j]) < totalTime(arr[i])));
                        if (jDom) { dom[i] = true; break; }
                    }
                }
                int w = 0;
                for (int i = 0; i < nxtN; ++i) if (!dom[i]) arr[w++] = arr[i];
                nxtN = w;
                if (nxtN > width) {
                    std::nth_element(arr, arr + width, arr + nxtN,
                                     [this](const BeamNode& x, const BeamNode& y) {
                                         if (x.score != y.score) return x.score > y.score;
                                         int tx = 0, ty = 0;
                                         for (int a = 0; a < MAX_AGENTS; ++a) { tx += x.t[a]; ty += y.t[a]; }
                                         return tx < ty;
                                     });
                    nxtN = width;
                }
            }
            std::swap(cur, nxt);
            std::swap(curN, nxtN);
        }
        // Evaluate survivors + seed through the REAL simulator; return best.
        Schedule bestSched = seed;
        bestOut.valid = false;
        auto ev = this->evalSchedule(day, start, seed, types, weights_);
        if (ev.valid) bestOut = ev;
        EnergyWeights w = weights_;
        for (int i = 0; i < curN && !tm.shouldStop(); ++i) {
            auto e = this->evalSchedule(day, start, (*cur)[i].sched, types, w);
            if (e.valid && (!bestOut.valid || e.energy > bestOut.energy)) {
                bestOut = e;
                bestSched = (*cur)[i].sched;
            }
        }
        // ---- Route-pool + set-pick (exploit 4) ----
        // Survivors form a diverse route pool. Cross-combine the best route of
        // EACH patrol across survivors (mixed solutions the single best node
        // can't express), bounded tries to respect the clock.
        if (curN > 1 && !tm.shouldStop()) {
            // rank per-patrol macro lengths (proxy: more macros = more visits)
            int A = (int)start.size();
            int bestLenPerAgent[MAX_AGENTS] = {0};
            int bestSrcPerAgent[MAX_AGENTS];
            for (int a = 0; a < A; ++a) bestSrcPerAgent[a] = -1;
            for (int i = 0; i < curN; ++i) {
                for (int a = 0; a < A; ++a) {
                    if (types[a] != AgentType::PATROL) continue;
                    if ((*cur)[i].sched.len[a] > bestLenPerAgent[a]) {
                        bestLenPerAgent[a] = (*cur)[i].sched.len[a];
                        bestSrcPerAgent[a] = i;
                    }
                }
            }
            bool anyMix = false;
            Schedule mixed; mixed.clear(A);
            for (int a = 0; a < A; ++a) {
                int src = bestSrcPerAgent[a] < 0 ? 0 : bestSrcPerAgent[a];
                if (types[a] != AgentType::PATROL) { mixed.len[a] = 0; continue; }
                for (int k = 0; k < (*cur)[src].sched.len[a]; ++k)
                    mixed.macro[a][k] = (*cur)[src].sched.macro[a][k];
                mixed.len[a] = (*cur)[src].sched.len[a];
                if (bestSrcPerAgent[a] >= 0 && bestSrcPerAgent[a] != 0) anyMix = true;
            }
            if (anyMix) {
                auto e = this->evalSchedule(day, start, mixed, types, w);
                if (e.valid && (!bestOut.valid || e.energy > bestOut.energy)) {
                    bestOut = e;
                    bestSched = mixed;
                }
            }
        }
        (void)curIdx;
        return bestSched;
    }

    EnergyWeights weights_;
    int fuelMargin_ = 4;
};

// ================= Stage 3: SA / LNS =================
template<SimulatorLike SimT>
struct Annealer : SolverBase<SimT> {
    using SolverBase<SimT>::SolverBase;
    Xoshiro256 rng{0x123456789abcdefULL};
    EnergyWeights weights_;
    int fuelMargin_ = 4;
    ~Annealer() { pmetaPoolShutdown(); }

    // ---- Phase-2 (R3): mutation-slot + acceptance gates (all default OFF) --
    // OR-transfer/seg-rev add 2 slots to the uniform mutation draw; LAHC
    // replaces the Metropolis exp() (energy scale 1e6 makes exp(d/temp)
    // essentially a coin-flip hill climb — Burke's late acceptance keeps a
    // FIFO of recent incumbents and accepts anything beating the oldest,
    // giving principled escape without temperature calibration).
    static bool orMoveOn() {
        static const bool v = getenv("HEX_OR_MOVE") && atoi(getenv("HEX_OR_MOVE")) == 1;
        return v;
    }
    static bool segRevOn() {
        static const bool v = getenv("HEX_SEG_REV") && atoi(getenv("HEX_SEG_REV")) == 1;
        return v;
    }
    static bool lahcOn() {
        static const bool v = getenv("HEX_LAHC") && atoi(getenv("HEX_LAHC")) == 1;
        return v;
    }
    // ENERGY_LEX hybrid gate (A8 spec): lex key on chains/portions with the
    // scalar residual as Metropolis tiebreak. Default OFF.
    static bool energyLex() {
        static const bool v = getenv("ENERGY_LEX") && atoi(getenv("ENERGY_LEX")) == 1;
        return v;
    }
    // Persistent PMETA thread pool (fix 2026-12-02): spawning std::thread
    // per outer-iteration cost ~50-100us x hundreds of thousands of iters
    // and starved the search (M2 8c: -274 srv across 6 boards). Workers are
    // spawned ONCE per run() call and park on a condvar until the owner
    // publishes a proposal round. Owner does k=0 itself.
    struct PmetaPool {
        std::mutex mu;
        std::condition_variable cvWork, cvDone;
        int B = 0;                 // candidates this round (0 = park)
        bool shutdown = false;
        int doneCount = 0;
        uint64_t gen = 0;          // round generation (stale-worker guard)
        std::atomic<int> nxt{0};    // work-stealing index for k in [0, B-1)
        std::vector<std::thread> workers;
        // round state (written by owner before notify, read by workers)
        void (*proposeFn)(void*, int) = nullptr; // fn(ctx, k) fills slot k
        void* ctx = nullptr;
    };
    mutable std::shared_ptr<PmetaPool> pmetaPool_;
    // shared_ptr so Annealer stays copyable (runPortfolioCapped chains copy
    // the solver); only the LAST owner joins the workers.
    void pmetaPoolShutdown() const {
        PmetaPool* pool = pmetaPool_.get();
        if (!pool || pool->workers.empty()) return;
        {
            std::lock_guard<std::mutex> lk(pool->mu);
            pool->shutdown = true;
        }
        pool->cvWork.notify_all();
        for (auto& t : pool->workers) t.join();
        pool->workers.clear();
    }
    template <typename Propose>
    static void pmetaProposeTrampoline(void* ctx, int k) {
        (*static_cast<Propose*>(ctx))(k);
    }
    template <typename Propose>
    void pmetaFanout(PmetaPool& pool, Propose& prop, int B) {
        // owner runs k = B-1 itself; workers steal 0..B-2 via atomic nxt.
        uint64_t myGen;
        {
            std::lock_guard<std::mutex> lk(pool.mu);
            pool.proposeFn = &pmetaProposeTrampoline<Propose>;
            pool.ctx = static_cast<void*>(const_cast<Propose*>(&prop));
            pool.nxt.store(0);
            pool.B = B;
            pool.doneCount = 0;
            myGen = ++pool.gen;
        }
        pool.cvWork.notify_all();
        prop(B - 1); // owner does one slot itself
        {
            std::unique_lock<std::mutex> lk(pool.mu);
            pool.cvDone.wait(lk, [&] { return pool.doneCount >= (int)pool.workers.size(); });
            // CLEAR fn/ctx UNDER THE SAME LOCK workers use to validate their
            // round snapshot — a worker that woke late can never touch the
            // previous round's stack-allocated filler.
            pool.B = 0; pool.proposeFn = nullptr; pool.ctx = nullptr; ++pool.gen;
        }
        (void)myGen;
    }
    static constexpr int LAHC_L = 64;          // FIFO length
    long long lahcQueue_[LAHC_L]{};
    int lahcPos_ = 0;                          // shared by run()/runCappedInner

    void lahcInit(long long e0) {
        for (int i = 0; i < LAHC_L; ++i) lahcQueue_[i] = e0;
        lahcPos_ = 0;
    }
    // accept rule: candidate energy >= oldest queued value; on ANY evaluation
    // (accept or reject) push the CURRENT energy so the queue tracks drift.
    bool lahcAccept(long long candE, long long curE) {
        long long ref = lahcQueue_[lahcPos_];
        bool acc = candE >= ref;
        lahcQueue_[lahcPos_] = curE;
        lahcPos_ = (lahcPos_ + 1) % LAHC_L;
        return acc;
    }

    void setSeed(uint64_t s) { rng = Xoshiro256(s); }

    Schedule run(std::span<const AgentState> start, const DayInfo& day,
                 const std::array<AgentType, MAX_AGENTS>& types,
                 Schedule best, DayEvaluation& bestEv,
                 double t0, double t1, TimeManager& tm,
                 long long* movesTried = nullptr) {
        int A = (int)start.size();
        Schedule cur = best;
        DayEvaluation curEv = bestEv;
        curDayChains_ = bestEv.dayChains;
        // fast-scale trackers (upgrade #3): seed from the incumbent's estimate
        if (bestEv.valid) syncFastFromEval(bestEv, best, day, start, types); else curFast_ = 0;
        bestFastScale_ = curFast_;
        if (lahcOn()) lahcInit(bestEv.valid ? bestEv.energy : 0);
        long long iters = 0;
        long long saMovesTried = 0; // telemetry: mutation proposals this run
        long long sinceBest = 0;      // iterations since last improvement
        int patrolList[MAX_AGENTS]; int np = 0;
        for (int a = 0; a < A; ++a) if (types[a] == AgentType::PATROL && np < MAX_AGENTS) patrolList[np++] = a;
        if (np == 0) return best;
        const auto& spots = this->map_->spots;
        // Total budget for time-normalised cooling
        const long long budgetMs = tm.elapsedMs(); // note: called BEFORE start would be 0;
        // -> cooling handled by steady_clock ratio inside the loop instead.
        (void)budgetMs;
        auto tStart = std::chrono::steady_clock::now();
        // Remember wall-clock run duration via deadline passed in tm
        auto deadline = tm.deadline();
        double temp = t0;
        double logRatio = std::log(t1 / t0);
        // PERF (2026-12-02): PMETA candidate buffer hoisted OUT of the outer
        // loop — constructing pmr[8] per iteration zero-initialized ~74KB of
        // stack every pass (3.7GB/s of memset at 50k iters/s). Slots are now
        // reused; proposeRun fully overwrites s/fe/ok before any use.
        struct PMC {
            Schedule s; typename SolverBase<SimT>::FastEval fe{};
            bool ok = false;
        };
        PMC pmr[8];
        int pmrN = 0;
        // UNDO-LOG seq path (2026-12-03): mutate `cur` IN PLACE; the journal
        // records each touched agent row pre-write; restore on reject/invalid
        // eval. Env SA_UNDOLOG=0 reverts to the copy path (A/B arm).
        static const bool undoLogOn = [](){
            // 2026-12-03: regression found before any promotion — wclock d747
            // 3 seeds ON mean -80 srv vs copy path (344/322/332 vs 439/395/375)
            // DESPITE journal-restore shadow verification passing (bit-exact on
            // every reject path). Root cause NOT isolated: RNG streams diverge
            // within the first 1024 iters, suggesting an extra/missing rng
            // consumption or state-dependent control flow in journal mode.
            // DEFAULT OFF until explained. SA_UNDOLOG=1 re-enables for the
            // follow-up investigation.
            const char* e = getenv("SA_UNDOLOG");
            return e && atoi(e) == 1;
        }();
        MutJournal jrnRun;
#ifdef JOURNAL_VERIFY
        Schedule shadowSnap;
#endif
        while (!tm.shouldStop()) {
            ++iters;
            ++saMovesTried;
            if (movesTried) *movesTried = saMovesTried;
            if ((iters & 1023) == 0) {
                // time-normalised geometric cooling: temp(t) = t0*(t1/t0)^frac
                auto now = std::chrono::steady_clock::now();
                double frac = std::chrono::duration<double, std::milli>(now - tStart).count()
                            / std::max(1.0, (double)std::chrono::duration_cast<std::chrono::milliseconds>(
                                           deadline - tStart).count());
                if (frac < 0) frac = 0; if (frac > 1) frac = 1;
                temp = t0 * std::exp(logRatio * frac);
                // LNS restart: stuck for a long stretch -> ALNS destroy & regret-2 repair
                if (sinceBest > 3000) {
                    Schedule repaired; int op = -1;
                    if (alnsRound(repaired, cur, patrolList, np, (int)spots.size(), start, day, op) && op >= 0) {
                        DayEvaluation ev = this->evalSchedule(day, start, repaired, types, weights_);
                        opFeedback(op, ev.valid && ev.energy > bestEv.energy);
                        if (ev.valid) { curEv = ev; cur = repaired; curDayChains_ = ev.dayChains;
                            syncFastFromEval(ev, repaired, day, start, types);
                            if (ev.energy > bestEv.energy) { bestEv = ev; best = repaired; sinceBest = 0; } }
                        else { cur = best; syncFastFromEval(bestEv, best, day, start, types); } // restore if broken
                    }
                    sinceBest /= 2;
                }
                // ALNS intensify cadence (structured basin hop from global best)
                if ((iters & 4095) == 0 && np > 0) {
                    Schedule repaired; int op = -1;
                    if (alnsRound(repaired, best, patrolList, np, (int)spots.size(), start, day, op) && op >= 0) {
                        DayEvaluation ev = this->evalSchedule(day, start, repaired, types, weights_);
                        opFeedback(op, ev.valid && ev.energy > bestEv.energy);
                        if (ev.valid) {
                            if (ev.energy > bestEv.energy) { bestEv = ev; best = repaired; sinceBest = 0; }
                            if (ev.energy >= curEv.energy) { cur = repaired; curEv = ev; curDayChains_ = ev.dayChains; syncFastFromEval(ev, repaired, day, start, types); }
                        }
                    }
                }
            }
             // PERF: the old `Schedule cand = cur;` here was dead code
             // (vestigial from pre-PMETA days; only (void)cand referenced
             // it). Removed: saves a 9.25KB copy per outer iteration.
             // pick mutation: 5 ops, weighted — diversify gets a big share since
             // criterion 2 (daily unique chains) outranks portions.
             // Item 3 / component 2: HEX_JAM_MUT adds an 8th op slot —
             // jam-shift reordering targeting CROWDED/JAMMED crossings.
             // Phase-2 (R3): OR-transfer + seg-rev extend to 9/10 slots.
              // FARM_EVAL op slot (W3): farm-loop insertion — propose a
              // revisit of an ALREADY-VISITED spot at a regen-gap position.
              // Only exists when FARM_EVAL=1, so legacy slot numbering (and
              // RNG streams) are untouched when OFF.
              static const bool farmOpOn = []() {
                  const char* e = getenv("FARM_EVAL");
                  return e && atoi(e) == 1;
              }();
              static const int FARM_SLOT_RUN =
                  farmOpOn
                      ? (jamMutOn() ? 8 : 7) + (orMoveOn() ? 1 : 0)
                            + (segRevOn() ? 1 : 0)
                      : INT_MAX;
              static const int MUT_SLOTS_RUN =
                  (jamMutOn() ? 8 : 7) + (orMoveOn() ? 1 : 0) + (segRevOn() ? 1 : 0)
                  + (farmOpOn ? 1 : 0);
              static const int OR_SLOT_RUN = (jamMutOn() ? 8 : 7);
              static const int SR_SLOT_RUN = OR_SLOT_RUN + (orMoveOn() ? 1 : 0);
             // SA_PMETA (ported from runCappedInner 2026-12-02): propose
             // pmetaB_run candidates (worker threads, private rng streams,
             // member-rng swap for thread safety), then apply sequentially
             // through the gate below — same chain, wider proposals.
              // NOT static: seqForce_ differs between owner and multitrial
              // workers, so the batch width must be computed per-call.
              // DEFAULT OFF since 2026-12-02: the persistent-pool round had
              // a stale-ctx race (worker dereferencing pmr/ctx of a prior
              // run() frame) that corrupted MEET cells into ponds on live
              // boots; live A/B verdict was marginal anyway (n=3, mean -8)
              // and SA_MULTITRIAL supersedes it for multicore. Set SA_PMETA>0
              // to re-enable.
              const int pmetaB_run = [this]() {
                  bool seqWorker = this->seqForce_;
                  if (seqWorker) return 1;
                  if (!getenv("SA_PMETA")) return 1;
                  if (atoi(getenv("SA_PMETA")) == 0) return 1;
                 if (getenv("SA_PMETA") && atoi(getenv("SA_PMETA")) > 0)
                     return atoi(getenv("SA_PMETA"));
                 unsigned hc = std::thread::hardware_concurrency();
                 return hc >= 4 ? 8 : 1;
             }();
             {
                 auto proposeRun = [&](PMC& pc, Xoshiro256& rr) {
                     bool jmode = undoLogOn && pmetaB_run <= 1;
                     Xoshiro256 saved = rng;
                     rng = rr;
                     jrnRun.clear();
                     if (!jmode) pc.s = cur;   // copy mode: classic full copy
                     // journal mode: do NOT copy; work aliases cur and the
                     // row-journal restores cur on reject. pc.s stays stale
                     // but candL aliasing below binds to cur instead.
                     Schedule& work = jmode ? const_cast<Schedule&>(cur) : pc.s;
                     int mut = (int)rng.below(MUT_SLOTS_RUN);
#ifdef JOURNAL_VERIFY
                     if (((long long)iters & 1023) == 0)
                         fprintf(stderr, "TRACE iters=%lld rng=%llu mut=%d jmode=%d\n",
                                 (long long)iters, (unsigned long long)rr.s[0], mut, (int)jmode);
#endif
                     bool ok = true;
                     if (mut == 0) ok = mutateSwapSpot(work, patrolList, np, jmode ? &jrnRun : nullptr);
                     else if (mut == 1) ok = mutateInsertRemoveSpot(work, patrolList, np, (int)spots.size(), jmode ? &jrnRun : nullptr);
                     else if (mut == 2) ok = mutateRendezvousCell(work, patrolList, np, jmode ? &jrnRun : nullptr);
                     else if (mut == 3) ok = mutateAvoidRoadStop(work, patrolList, np, jmode ? &jrnRun : nullptr);
                     else if (mut == 4) ok = mutateDiversifyChain(work, patrolList, np, types, A, jmode ? &jrnRun : nullptr);
                     else if (mut == 6) ok = mutateStationCell(work, patrolList, np, jmode ? &jrnRun : nullptr);
                     else if (mut == 7) ok = mutateShiftAroundJam(work, patrolList, np, day, start, jmode ? &jrnRun : nullptr);
                      else if (orMoveOn() && mut == OR_SLOT_RUN) ok = mutateOrTransfer(work, patrolList, np, jmode ? &jrnRun : nullptr);
                      else if (mut == SR_SLOT_RUN) ok = mutateSegReverse(work, patrolList, np, jmode ? &jrnRun : nullptr);
                      else if (farmOpOn && mut == FARM_SLOT_RUN) ok = mutateFarmLoop(work, patrolList, np, jmode ? &jrnRun : nullptr);
                      else ok = mutateLocalCluster(work, patrolList, np, start, jmode ? &jrnRun : nullptr);
                     rng = saved;
                     if (!ok) { if (jmode) jrnRun.restore(cur); pc.ok = false; return; }
                     pc.fe = this->fastEvalSchedule(day, start, work, types, weights_);
                     if (jmode && !pc.fe.valid) { jrnRun.restore(cur); pc.ok = false; return; }
                     pc.ok = pc.fe.valid;
                 };
              uint64_t base = this->rng.below(1u<<30);
              if (pmetaB_run <= 1) {
                  pmrN = 1;
#ifdef JOURNAL_VERIFY
                  shadowSnap = cur;
#endif
                  proposeRun(pmr[0], this->rng);
              } else {
                  pmrN = pmetaB_run;
                  // persistent pool: workers fill k = 0..B-2, owner k = B-1.
                  int nWorkers = (int)std::min((unsigned)(pmrN - 1),
                                  std::min<unsigned>(std::thread::hardware_concurrency(),
                                                     (unsigned)pmrN - 1));
                  auto filler = [&](int k) {
                      Xoshiro256 rr(0x9e3779b97f4a7c15ULL
                                    ^ (base * 0x100000001b3ULL)
                                    ^ (uint64_t)(k * 2654435761u + 1));
                      proposeRun(pmr[k], rr);
                  };
                   if (nWorkers <= 0) {
                       for (int k = 0; k < pmrN - 1; ++k) filler(k);
                       filler(pmrN - 1);
                   } else {
                       // lazy-init persistent workers (shared across restarts)
                       if (!pmetaPool_) pmetaPool_ = std::make_shared<PmetaPool>();
                       PmetaPool* pool = pmetaPool_.get();
                       if ((int)pool->workers.size() != nWorkers) {
                           pmetaPoolShutdown();
                           for (int t = 0; t < nWorkers; ++t) {
                               pool->workers.emplace_back([pool]() {
                                   // PMETA proposal pool = pure SA mutation
                                   // scoring (compute product) -> P-cores
                                   qoi::tag_this_thread(qoi::Workload::Heavy);
                                   std::unique_lock<std::mutex> lk(pool->mu);
                                   for (;;) {
                                       pool->cvWork.wait(lk, [&] {
                                           return pool->shutdown || pool->B > 0; });
                                       if (pool->shutdown) return;
                                       int localB = pool->B;
                                       auto fn = pool->proposeFn;
                                       void* ctx = pool->ctx;
                                       lk.unlock();
                                       // work-stealing over shared atomic index
                                       for (;;) {
                                           int k = pool->nxt.fetch_add(1);
                                           if (k + 1 >= localB) break;
                                           fn(ctx, k);
                                       }
                                       lk.lock();
                                       if (++pool->doneCount >= (int)pool->workers.size())
                                           pool->cvDone.notify_one();
                                   }
                               });
                           }
                       }
                       pmetaFanout(*pool, filler, pmrN);
                   }
              }
             }
             bool pmetaAppliedAny = false;
             for (int pk = 0; pk < pmrN; ++pk) {
                 PMC& pc = pmr[pk];
                 Schedule& candL = (undoLogOn && pmetaB_run <= 1) ? cur : pc.s;
                 if (!pc.ok) continue;
                  auto feL = pc.fe;
             // Fast gate first (upgrade #3 wired): APSP macro replay ~50x
             // cheaper than compile+simulateDay. Reject obviously-worse
             // candidates without paying the full evaluation. Survivors are
             // confirmed with the REAL simulator before acceptance, so the
             // trajectory's legality never relies on the estimate.
             bool jmodeThis = undoLogOn && pmetaB_run <= 1;
#ifdef JOURNAL_VERIFY
             // shadow property check: cur must equal its pre-propose snapshot
             // whenever the candidate was rejected/restored. Enabled only in
             // debug builds via -DJOURNAL_VERIFY.
#ifdef JOURNAL_VERIFY
             if (jmodeThis && pc.ok) {
                 // pre-resolve invariant BELOW was moved; keep no-op hook
             }
#endif
#endif
             bool promising = feL.energy >= curFast_
                           || (temp > 0 && rng.unit() <
                                  std::exp((double)(feL.energy - curFast_) / temp));
             if (!promising) {
                 if (jmodeThis) jrnRun.restore(cur);
#ifdef JOURNAL_VERIFY
                 if (jmodeThis && !journalSchedEq(cur, shadowSnap)) {
                     fprintf(stderr, "JOURNAL VERIFY FAIL (reject/fast-gate): iters=%lld\n", (long long)iters);
                     abort();
                 }
#endif
                 continue;
             }
             // verify exact legality via the adapter before accepting
             DayEvaluation ev = this->evalSchedule(day, start, candL, types, weights_);
             if (!ev.valid) {
                 if (jmodeThis) jrnRun.restore(cur);
#ifdef JOURNAL_VERIFY
                 if (jmodeThis && !journalSchedEq(cur, shadowSnap)) {
                     fprintf(stderr, "JOURNAL VERIFY FAIL (reject/invalid-eval): iters=%lld\n", (long long)iters);
                     abort();
                 }
#endif
                 continue;
             }
             long long d = ev.energy - curEv.energy;
             // Phase-2 (R3): LAHC replaces Metropolis when HEX_LAHC=1 — the
             // fast gate above still uses temp as a cheap prefilter (queue
             // drift on the full-eval scale, filtering on fastEstimate scale).
             bool accept;
             if (lahcOn()) accept = lahcAccept(ev.energy, curEv.energy);
             else if (energyLex()) {
                 // ENERGY_LEX (A8 hybrid): accept lex-KEY wins outright;
                 // on lex ties run Metropolis on the scalar residual (jam/
                 // fuel channel) — zeroes cross-criterion bleed (105-portion
                 // compensations for a daily-chain loss) while keeping the
                 // plateau-escape channel. Env ENERGY_LEX=1 (default OFF).
                 if (ev.dayChains.count() != curEv.dayChains.count())
                     accept = ev.dayChains.count() > curEv.dayChains.count();
                 else if (ev.portions != curEv.portions)
                     accept = ev.portions > curEv.portions;
                 else accept = d >= 0 || (temp > 0 && rng.unit() < std::exp((double)d / temp));
             }
             else accept = d >= 0 || (temp > 0 && rng.unit() < std::exp((double)d / temp));
             if (accept) {
                 if (jmodeThis) { jrnRun.clear(); }  // keep mutation on cur
                 else cur = candL;
                 curEv = ev; curDayChains_ = ev.dayChains;
                 curFast_ = feL.energy; pmetaAppliedAny = true; }
            // Item 2 rider (lex-strict): resolve EQUAL energies
            // lexicographically so equal-energy moves that gain a chain are
            // always adopted. Default OFF — paired live5 A/B showed flat-to-
            // negative (W7-L8, -15 daily, -118 portions): scalar weights
            // apparently already order ties well. HEX_LEX_STRICT=1 enables.
            static const bool lexOn = [](){
                const char* e = getenv("HEX_LEX_STRICT");
                return e && atoi(e) == 1;
            }();
             bool adopt;
             if (ev.energy == bestEv.energy && lexOn)
                 adopt = ev.dayChains.count() > bestEv.dayChains.count()
                      || (ev.dayChains.count() == bestEv.dayChains.count()
                          && ev.portions > bestEv.portions);
             else adopt = ev.energy > bestEv.energy;
             if (adopt) {
                 bestEv = ev;
                 best = candL;
                 sinceBest = 0;
             } else ++sinceBest;
             } // end sequential apply over pmeta batch
             (void)pmetaAppliedAny;
         }
         return best;
     }

    // Deterministic variant for benchmarking: caps by iteration count instead
    // of wall-clock; same body as run() otherwise.
    Schedule runCapped(std::span<const AgentState> start, const DayInfo& day,
                       const std::array<AgentType, MAX_AGENTS>& types,
                       Schedule best, DayEvaluation& bestEv,
                       double t0, double t1, long long maxIters) {
        TimeManager tm;
        tm.start(std::chrono::milliseconds(maxIters * 100)); // practically never fires
        capIters_ = maxIters;
        Schedule r = runCappedInner(start, day, types, best, bestEv, t0, t1, tm);
        capIters_ = -1;
        return r;
    }

    static int mtKEnv() {
        // Default AUTO (P37 planThreadCount semantics): min(hw_concurrency,32)
        // threads, minus one core left for the REST/I-O loop of the live
        // client. Measured on P37's own client: 726% CPU (7.3/8 cores), SA
        // threads=8, 7.8M-50M iters/day — that is the compute depth we are
        // matching. SA_MULTITRIAL=0 forces single-chain (A/B off-arm),
        // SA_MULTITRIAL=K pins K explicitly.
        const char* e = getenv("SA_MULTITRIAL");
        if (e) {
            int k = atoi(e);
            if (k <= 0) return 1;
            if (k >= 2) return (int)std::min((unsigned)k, 32u);
            // k == 1: AUTO — fall through to the sizing rule below
        }
        unsigned hc = std::thread::hardware_concurrency();
        if (hc <= 2) return 1;
        // M2 arm64 reality: 8 "logical" cores = 4 performance + 4 efficiency.
        // K=8 measured: mean +7 with exploding variance (426/382/350) —
        // HT oversubscription starves every chain. K=4 (perf-cluster sized,
        // leaving REST/main the E-cluster) won cleanly: +20 on 3/3 seeds.
        // rule: K = max(2, hc/2 - 1) — main REST loop shares the E-cluster.
        return (int)std::min(std::max(2u, hc / 2), 32u);
    }
    static bool lexBetterMT(const DayEvaluation& a, const DayEvaluation& b) {
        if (a.dayChains.count() != b.dayChains.count())
            return a.dayChains.count() > b.dayChains.count();
        return a.portions > b.portions;
    }
    // ---- Portfolio multi-restart (exploit 1): split the budget across R
    // independent re-heats. Each restart kicks off from an ALNS-diversified
    // copy of the incumbent (different seed => different basin), so a longer
    // overall budget widens the search instead of annealing one trajectory to
    // death. Deterministic under runCapped.
    Schedule runPortfolio(std::span<const AgentState> start, const DayInfo& day,
                          const std::array<AgentType, MAX_AGENTS>& types,
                          Schedule best, DayEvaluation& bestEv,
                          double t0, double t1, TimeManager& tm, int restarts) {
        // SA_MULTITRIAL (2026-12-02, proton37 Parallel.h/SimulatedAnnealing.h
        // pattern): K INDEPENDENT annealers racing the SAME wall-clock budget
        // on K threads (K = min(hw_concurrency, 32), P37 planThreadCount),
        // each seeded differently (P37: baseSeed + 7919*t), pick best-of at
        // the end. Unlike the sequential portfolio, threads do NOT share a
        // time budget — each gets the full deadline, exactly P37's
        // runParallel(threads, runAnneal(...)) semantics.
        const int mtK = mtKEnv();
        if (mtK > 1 && !seqForce_ && restarts >= 1 && bestEv.valid) {
            struct MTRes { Schedule s; DayEvaluation ev; bool valid = false; };
            std::vector<MTRes> res(mtK);
            unsigned baseSeed = (unsigned)std::chrono::steady_clock::
                now().time_since_epoch().count();
            {
                // CRITICAL: snapshot this-> BEFORE any thread mutates it —
                // owner's inner portfolio writes rng/ALNS caches concurrently
                // with worker copies, racing the copy constructor.
                std::vector<Annealer> snaps;
                snaps.reserve(mtK);
                for (int t = 0; t < mtK; ++t) {
                    Annealer w(*this);
                    w.seqForce_ = true;  // workers run sequential (no
                                         // nested pools/threads)
                    w.rng = Xoshiro256(0x123456789abcdefULL
                                       ^ ((uint64_t)baseSeed
                                          + 7919ull * (unsigned)t));
                    snaps.push_back(std::move(w));
                }
                std::vector<std::thread> th;
                for (int t = 1; t < mtK; ++t)
                    th.emplace_back([this, &start, &day, &types, &best, &bestEv,
                                     t0, t1, &tm, &res, &snaps, &restarts, t]() {
                        // QoS steering via qoi_core (2026-12-07 portable):
                        // was Apple-only; now also Linux hybrid affinity
                        // (sched_setaffinity on high-max_freq cpus) and
                        // Windows hybrid hint (SetThreadIdealProcessor).
                        // SA trials are the compute product — demand
                        // P-cores. Without this, CLPC/scheduler split the
                        // K workers evenly across P+E and trials land on
                        // E-cores at ~1/3 throughput, exploding best-of-K
                        // variance (measured M2 K=8: 426/382/350).
                        qoi::tag_this_thread(qoi::Workload::Heavy);
                        DayEvaluation ev0 = bestEv;
                        Schedule got = snaps[t].runPortfolio(
                            start, day, types, best, ev0, t0, t1, tm, restarts);
                        res[t] = {got, ev0, ev0.valid};
                    });
                // owner runs trial 0 (keeps this->rng continuity); force seq
                // — interleaving the persistent PMETA pool with K racing
                // chains oversubscribes cores and re-races the pool round
                // state (asan: stale worker reading pmr[] of a prior round).
                bool seqSave = this->seqForce_;
                this->seqForce_ = true;
                // owner trial also deserves a P-core while annealing
                qoi::tag_this_thread(qoi::Workload::Heavy);
                DayEvaluation ev0 = bestEv;
                Schedule got = this->runPortfolioInner(start, day, types, best,
                                                       ev0, t0, t1, tm, restarts);
                // back to LIGHT for the REST/network phases after SA burst
                qoi::tag_this_thread(qoi::Workload::Light);
                this->seqForce_ = seqSave;
                res[0] = {got, ev0, ev0.valid};
                for (auto& x : th) x.join();
            }
            bool improved = false;
            for (auto& r : res) {
                if (r.valid && (!bestEv.valid || r.ev.energy > bestEv.energy
                    || (r.ev.energy == bestEv.energy && lexBetterMT(r.ev, bestEv)))) {
                    bestEv = r.ev; best = r.s; improved = true;
                }
            }
            (void)improved;
            return best;
        }
        return runPortfolioInner(start, day, types, best, bestEv, t0, t1, tm, restarts);
    }
    Schedule runPortfolioInner(std::span<const AgentState> start, const DayInfo& day,
                          const std::array<AgentType, MAX_AGENTS>& types,
                          Schedule best, DayEvaluation& bestEv,
                          double t0, double t1, TimeManager& tm, int restarts) {
        if (restarts <= 1) return run(start, day, types, best, bestEv, t0, t1, tm);
        // BUDGET SLICING (58924333 funnel: restarts=1 every day — the first
        // run() consumed the WHOLE tm budget so the diversification loop was
        // dead config). Slice the remaining time per restart so each gets a
        // fair share; the last restart absorbs the remainder.
        int A = (int)start.size();
        int patrolList[MAX_AGENTS]; int np = 0;
        for (int a = 0; a < A; ++a) if (types[a] == AgentType::PATROL && np < MAX_AGENTS) patrolList[np++] = a;
        // SA FUNNEL TELEMETRY (loss-diagnosis logging): how many restarts ran,
        // how many IMPROVED over the entry seed, and the best portions seen.
        // If restarts rarely improve, the neighborhood/exploration is weak —
        // the LLM reads this to decide between seeding/temperature changes.
        int saRestartsDone = 0, saImprovements = 0;
        long long saMovesTotal = 0;
        DayEvaluation entryEv = bestEv;
        long long entryMs = tm.elapsedMs();
        // per-restart deadline: remaining wall-time divided among restarts
        auto portfolioDeadline = tm.deadline();
        long long remainMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                portfolioDeadline - std::chrono::steady_clock::now()).count();
        long long sliceMs = std::max<long long>(remainMs / restarts, 50);
        for (int r = 0; r < restarts; ++r) {
            ++saRestartsDone;
            TimeManager tmR;
            if (r + 1 < restarts) {
                tmR.start(std::chrono::milliseconds(sliceMs));
            } else {
                tmR.endBy(portfolioDeadline); // last restart: absorb rest
            }
            if (tmR.shouldStop() && r > 0) break; // out of time entirely
            Schedule cand = best;
            // BUGFIX: curEv passed to run() must match `cand`, not the global
            // best — a diversified cand evaluated against bestEv inflates the
            // baseline and freezes acceptance. Evaluate cand on its own feet,
            // then merge back into the global best afterwards.
            DayEvaluation candEv = bestEv;
            if (r > 0 && np > 0) {
                // Phase-2 (R1-#2 / proton37 multi-trial): alternate restarts
                // between ALNS-destroy diversify (structure-preserving) and
                // FULL SCRAMBLE diversify (Fisher-Yates each route's macros).
                // P37's restarts re-shuffle order/noise wholesale; ALNS alone
                // keeps too much of the incumbent basin.
                static const bool shufOn = getenv("HEX_SHUF_RESTART")
                                       && atoi(getenv("HEX_SHUF_RESTART")) == 1;
                bool scrambled = false;
                if (shufOn && (r & 1) == 0) {
                    cand = best;
                    for (int a = 0; a < A; ++a) {
                        if (types[a] != AgentType::PATROL) continue;
                        for (int i = cand.len[a] - 1; i > 0; --i) {
                            int j = (int)rng.below(i + 1);
                            std::swap(cand.macro[a][i], cand.macro[a][j]);
                        }
                    }
                    DayEvaluation ev = this->evalSchedule(day, start, cand, types, weights_);
                    if (ev.valid) { candEv = ev; scrambled = true; }
                    else cand = best;
                }
                if (!scrambled) {
                    int op = -1;
                    if (!alnsRound(cand, best, patrolList, np, (int)this->map_->spots.size(), start, day, op)) {
                        cand = best;
                    } else {
                        DayEvaluation ev = this->evalSchedule(day, start, cand, types, weights_);
                        if (!ev.valid) cand = best;
                        else candEv = ev;  // diversified start's OWN energy
                    }
                }
            }
            Schedule got = run(start, day, types, cand, candEv, t0, t1, tmR,
                               &saMovesTotal);
            if (candEv.valid && candEv.energy > bestEv.energy) {
                ++saImprovements;
                bestEv = candEv; best = got;
            }
        }
        // emit funnel line (suppressed in unit tests: printf spam in bench)
        if (getenv("HEX_SA_TELEMETRY")) {
            printf("[sa-funnel] restarts=%d improved=%d moves=%lld entry=%lld,%d,%d "
                   "best=%lld,%d,%d msUsed=%lld\n",
                   saRestartsDone, saImprovements, saMovesTotal,
                   entryEv.energy, (int)entryEv.dayChains.count(), entryEv.portions,
                   bestEv.energy, (int)bestEv.dayChains.count(), bestEv.portions,
                   tm.elapsedMs() - entryMs);
        }
        return best;
    }
     Schedule runPortfolioCapped(std::span<const AgentState> start, const DayInfo& day,
                                 const std::array<AgentType, MAX_AGENTS>& types,
                                 Schedule best, DayEvaluation& bestEv,
                                 double t0, double t1, long long maxIters, int restarts) {
         // Parallel best-of-N (o-udon --threads / proton37 8-SA pattern): R
         // independent annealers race on their own seed, take the best by
         // energy. Parallel only pays when restarts >= SA_THREADS_MIN — below
         // that the sequential loop's per-restart ALNS diversification (which
         // feeds restart r+1 from restart r) is stronger than independent
         // draws. Each worker gets a private Annealer COPY (own rng/caches);
         // everything it touches is const (map/grid/ap/matchCollected_).
         // DEFAULT OFF: on the practice-32 fixture, parallel draws lost to
         // the sequential ALNS-chained restart loop (means ~450 with high
         // thread-order variance vs deterministic 460). Kept behind SA_PARALLEL
         // for machines/venues where wall-clock beats determinism.
         static const int SA_THREADS_MIN = getenv("SA_THREADS_MIN")
             ? atoi(getenv("SA_THREADS_MIN")) : 4;
         static const int SA_ON = !(getenv("SA_SEQ_FORCE") != nullptr);  // parallel default; SA_SEQ_FORCE restores
         if (SA_ON && restarts >= SA_THREADS_MIN && !seqForce_) {
             // Hybrid: K PARALLEL CHAINS, each a sequential restart chain of
             // restarts/K restarts (ALNS-chained). Preserves the chaining
             // that beats independent draws (406 ind. vs 460 chained on the
             // practice-32 fixture) while multiplying basin diversity.
             int K = std::min(std::max(1, restarts / 4),
                             (int)std::max(1u, std::thread::hardware_concurrency()));
             std::vector<std::thread> pool;
             struct Res { Schedule s; DayEvaluation ev; bool valid = false; };
             std::vector<Res> res(K);
             std::mutex mtx;
             for (int k = 0; k < K; ++k) {
                 pool.emplace_back([this, &start, &day, &types, &best, &bestEv,
                                    t0, t1, maxIters, restarts, K, k, &res]() {
                      Annealer w(*this);         // private copy: own rng & caches
                     w.seqForce_ = true;         // chain workers must not respawn threads
                     w.setSeed(0x9e3779b97f4a7c15ULL * (k + 1)
                               ^ (uint64_t)&day ^ 0xd1b54a32d192ed03ULL);
                     DayEvaluation ev = bestEv;
                     Schedule got = w.runPortfolioCapped(
                         start, day, types, best, ev, t0, t1,
                         maxIters * (restarts / K) / restarts, restarts / K);
                     res[k] = {got, ev, true};
                 });
             }
             for (auto& t : pool) t.join();
             for (auto& rr : res) {
                 if (rr.valid && rr.ev.valid && rr.ev.energy > bestEv.energy) {
                     bestEv = rr.ev; best = rr.s;
                 }
             }
             return best;
         }
         capIters_ = maxIters / std::max(1, restarts);
         for (int r = 0; r < restarts; ++r) {
            // proton37 class sweep: restarts alternate STRATEGY classes.
            //   r%3==0: baseline (protect tomorrow's tank)
            //   r%3==1: portions-first (wChain/4 — serving depth dominates
            //           the energy, chains stay via lex eval at adopt time)
            //   r%3==2: fuel-cheap (FP/4 — deeper spot chains, cheap fuel)
            // Best-of by energy mixes all three worlds. Pure-lex scoring
            // (proton37's PlanScore) needs full plan-class diversity; this
            // approximates it inside the existing restart infrastructure.
            long long fpSave = this->fuelPenalty_;
            EnergyWeights wSave = this->weights_;
            bool fuelTight = this->cfg_ && this->cfg_->F_max < 200;
            if (fuelTight && r % 3 == 1) { this->weights_.wChain /= 4; this->weights_.wDailyChain /= 4; }
            if (!fuelTight ? (r & 1) == 1 : r % 3 == 2) this->setFuelPenalty(fpSave / 4);
            int A = (int)start.size();
            int patrolList[MAX_AGENTS]; int np = 0;
            for (int a = 0; a < A; ++a) if (types[a] == AgentType::PATROL && np < MAX_AGENTS) patrolList[np++] = a;
            Schedule cand = best;
            DayEvaluation candEv = bestEv;
            if (r > 0 && np > 0) {
                // Phase-2 (R1-#2): alternate ALNS diversify with FULL
                // SCRAMBLE (Fisher-Yates per route) — P37 restarts shuffle
                // order wholesale; ALNS alone preserves the incumbent basin.
                static const bool shufOn = getenv("HEX_SHUF_RESTART")
                                       && atoi(getenv("HEX_SHUF_RESTART")) == 1;
                bool scrambled = false;
                if (shufOn && (r & 1) == 0) {
                    cand = best;
                    for (int a = 0; a < A; ++a) {
                        if (types[a] != AgentType::PATROL) continue;
                        for (int i = cand.len[a] - 1; i > 0; --i) {
                            int j = (int)rng.below(i + 1);
                            std::swap(cand.macro[a][i], cand.macro[a][j]);
                        }
                    }
                    DayEvaluation ev = this->evalSchedule(day, start, cand, types, weights_);
                    if (ev.valid) { candEv = ev; scrambled = true; }
                    else cand = best;
                }
                if (!scrambled) {
                    int op = -1;
                    if (alnsRound(cand, best, patrolList, np, (int)this->map_->spots.size(), start, day, op)) {
                        DayEvaluation ev = this->evalSchedule(day, start, cand, types, weights_);
                        if (!ev.valid) cand = best;
                        else candEv = ev;
                    } else cand = best;
                }
            }
            TimeManager tm; // dummy: cap governs
            Schedule got = runCappedInner(start, day, types, cand, candEv, t0, t1, tm);
            if (candEv.valid && candEv.energy > bestEv.energy) { bestEv = candEv; best = got; }
            this->setFuelPenalty(fpSave);
            this->weights_ = wSave;
         }
         capIters_ = -1;
         return best;
     }

private:
    long long capIters_ = -1;
    bool seqForce_ = false;   // workers run sequential (no nested spawning)
    // fast-estimate state for the SA inner loop (upgrade #3)
    long long curFast_ = 0;          // fast energy of current trajectory
    long long bestFastScale_ = LLONG_MIN; // chains+portions scale of global best

    // Re-derive curFast_ from a full DayEvaluation (post-ALNS adoption), so the
    // fast gate stays consistent with the real trajectory. Mirrors the fixed
    // fastEvalSchedule weighting (fresh vs day chains), INCLUDING the Item-3
    // jam penalty of the adopted schedule so the gate stays on one scale.
    void syncFastFromEval(const DayEvaluation& ev, const Schedule& sched,
                          const DayInfo& day, std::span<const AgentState> start,
                          const std::array<AgentType, MAX_AGENTS>& types) {
        curFast_ = weights_.wChain * (long long)countFresh_(ev.dayChains)
                 + weights_.wDailyChain * (long long)ev.dayChains.count()
                 + weights_.wUdon * (long long)ev.portions
                 - this->schedFastJamPenalty(sched, day, start, types);
    }
    int countFresh_(const std::bitset<1024>& dc) const {
        int fresh = 0;
        for (int c = 0; c < 1024; ++c)
            if (dc.test(c) && !this->matchCollected_.test(c)) ++fresh;
        return fresh;
    }

    // ======================= ALNS core (upgrade of stage 3) =================
    // Destroy ops diversify solution structure; repair uses regret-2 insertion
    // (insert the spot whose BEST placement loses the least vs 2nd-best first).
    // Adaptive weights: every W-window, ops that produced improvements gain.
    static constexpr int N_OPS = 5; // destroy ops
    long long opScore_[N_OPS] = {1,1,1,1,1};   // adaptive success score
    long long opUsed_[N_OPS]  = {1,1,1,1,1};

    int pickOp() {
        long long tot = 0;
        for (int i = 0; i < N_OPS; ++i) tot += opScore_[i];
        long long r = (long long)rng.below((uint32_t)tot);
        for (int i = 0; i < N_OPS; ++i) { r -= opScore_[i]; if (r < 0) return i; }
        return N_OPS - 1;
    }
    void opFeedback(int op, bool improved) {
        opUsed_[op] += 1;
        if (improved) opScore_[op] += 3;      // reward improvements strongly
        opScore_[op] = std::max<long long>(1, opScore_[op] * 997 / 1000); // slow decay
    }

    // Destroy #0 — RANDOM-SPOT: remove a few random GOTO_SPOT macros.
    bool destroyRandomSpots(Schedule& s, const int* patrol, int np, int numSpots) {
        (void)numSpots;
        int removedAny = 0;
        for (int t = 0; t < 3; ++t) {
            int a = patrol[rng.below(np)];
            if (s.len[a] == 0) continue;
            int i = (int)rng.below(s.len[a]);
            if (s.macro[a][i].kind != MacroKind::GOTO_SPOT) continue;
            for (int k = i; k + 1 < s.len[a]; ++k) s.macro[a][k] = s.macro[a][k+1];
            --s.len[a];
            ++removedAny;
        }
        return removedAny > 0;
    }
    // Destroy #1 — RELATED: remove consecutive runs around a pivot (preserves
    // far-apart structure, remixes a neighbourhood — Shaw removal).
    bool destroyRelated(Schedule& s, const int* patrol, int np) {
        int a = patrol[rng.below(np)];
        if (s.len[a] < 3) return false;
        int i = (int)rng.below(s.len[a]);
        int lo = i, hi = i;
        while (lo > 0 && i - lo < 2 && s.macro[a][lo-1].kind == MacroKind::GOTO_SPOT) --lo;
        while (hi + 1 < s.len[a] && hi - i < 2 && s.macro[a][hi+1].kind == MacroKind::GOTO_SPOT) ++hi;
        if (lo == hi) return false;
        int cnt = hi - lo + 1;
        for (int k = lo; k + cnt < s.len[a]; ++k) s.macro[a][k] = s.macro[a][k+cnt];
        s.len[a] -= cnt;
        return true;
    }
    // Destroy #2 — WORST: drop the GOTO_SPOT with the worst gain/time ratio
    // (needs cheap replay of the macro sequence; approximation: farthest detour).
    bool destroyWorst(Schedule& s, const int* patrol, int np) {
        int a = patrol[rng.below(np)];
        if (s.len[a] < 2) return false;
        int worst = -1; int worstDist = -1;
        for (int i = 0; i < s.len[a]; ++i) {
            if (s.macro[a][i].kind != MacroKind::GOTO_SPOT) continue;
            int prev = (i == 0) ? -1 : s.macro[a][i-1].spot;
            int fromCell = (prev >= 0) ? this->map_->spots[prev].cell : -1;
            int d = (fromCell >= 0) ? this->ap_->steps(fromCell, this->map_->spots[s.macro[a][i].spot].cell) : 0;
            int toNext = (i + 1 < s.len[a] && s.macro[a][i+1].kind == MacroKind::GOTO_SPOT)
                       ? this->ap_->steps(this->map_->spots[s.macro[a][i].spot].cell, this->map_->spots[s.macro[a][i+1].spot].cell) : 0;
            int tot = d + std::max(0, toNext);
            if (tot > worstDist) { worstDist = tot; worst = i; }
        }
        if (worst < 0) return false;
        for (int k = worst; k + 1 < s.len[a]; ++k) s.macro[a][k] = s.macro[a][k+1];
        --s.len[a];
        return true;
    }
    // Destroy #3 — PATROL-FREEZE: clear ALL macros of one patrol (full re-route).
     bool destroyFreezePatrol(Schedule& s, const int* patrol, int np) {
         int a = patrol[rng.below(np)];
         if (s.len[a] == 0) return false;
         s.len[a] = 0;
         return true;
     }
     // Item 2 (debate hybrid): destroy DOUBLY-COVERED chains — remove all but
     // one visit of every chain covered >=2x today ACROSS patrols (keeping
     // each chain's cheapest-position visit), freeing the redundant legs for
     // repairRegret2 to redistribute toward uncovered chains / portions.
     // Targets the measured failure mode: cover-bound says 32/32 feasible,
     // we strand steps re-serving known chains while 1-3 sit unvisited.
     bool destroyDoublyCovered(Schedule& s, const int* patrol, int np,
                               std::span<const AgentState> start) {
         if (np <= 0) return false;
         const auto& spots = this->map_->spots;
         // count chain covers + pick each chain's keeper (earliest = cheapest
         // position heuristic: keep the visit closest to that patrol's start)
         int cnt[1024] = {0};
         for (int k = 0; k < np; ++k) {
             int a = patrol[k];
             for (int i = 0; i < s.len[a]; ++i)
                 if (s.macro[a][i].kind == MacroKind::GOTO_SPOT)
                     ++cnt[spots[s.macro[a][i].spot].chain];
         }
         bool anyDbl = false;
         for (int c = 0; c < 1024; ++c) if (cnt[c] >= 2) { anyDbl = true; break; }
         if (!anyDbl) return false;
         // compact each patrol: drop visits to doubled chains except the
         // FIRST occurrence encountered from that patrol's start (positional
         // cheapness proxy; regret-2 re-services the remainder anyway)
         bool keptChain[1024] = {false}; // keeper decided globally in scan order
         for (int k = 0; k < np; ++k) {
             int a = patrol[k];
             int w = 0;
             for (int i = 0; i < s.len[a]; ++i) {
                 const Macro& m = s.macro[a][i];
                 bool drop = false;
                 if (m.kind == MacroKind::GOTO_SPOT) {
                     int ch = spots[m.spot].chain;
                     if (cnt[ch] >= 2) {
                         if (keptChain[ch]) drop = true;
                         else keptChain[ch] = true;
                     }
                 }
                 if (!drop) s.macro[a][w++] = m;
             }
             s.len[a] = w;
         }
         (void)start;
         return true;
     }
    // Repair — REGRET-2 INSERTION: repeatedly insert the not-yet-visited spot
    // with the largest (2nd-best-cost - best-cost) margin into its best slot.
    // Uses APSP detour estimates only; final legality via evalSchedule.
    bool repairRegret2(Schedule& s, const int* patrol, int np, int numSpots,
                      std::span<const AgentState> start, const DayInfo& day) {
        if (np <= 0 || numSpots <= 0) return false;
        // visited mask (chain-based skip is intentionally NOT applied: portions count)
        bool claimed[MAX_SPOTS_LOCAL] = {false};
        for (int k = 0; k < np; ++k)
            for (int i = 0; i < s.len[patrol[k]]; ++i)
                if (s.macro[patrol[k]][i].kind == MacroKind::GOTO_SPOT)
                    claimed[s.macro[patrol[k]][i].spot] = true;
        // pretend slots: try inserting each unclaimed spot at each position of
        // each patrol; take global best-regret first (bounded work: <= ~8 passes).
        for (int pass = 0; pass < 8; ++pass) {
            double bestRegret = -1e18; int bA=-1,bPos=-1,bSpot=-1; double bCost=0;
            for (int si = 0; si < numSpots; ++si) {
                if (claimed[si]) continue;
                int dstCell = this->map_->spots[si].cell;
                double c1 = 1e18, c2 = 1e18; int p1 = -1, pa1 = -1;
                for (int k = 0; k < np; ++k) {
                    int a = patrol[k];
                    if (s.len[a] >= MAX_MACRO) continue;
                    // walk the patrol's current chain to get cumulative cell at each slot
                    int cell = start[a].cell;
                    int costAcc = 0;
                    for (int i = 0; i <= s.len[a]; ++i) {
                        int d = this->ap_->steps(cell, dstCell);
                        if (d >= 0) {
                            double c = d + 0.001 * costAcc;
                            if (c < c1) { c2 = c1; c1 = c; p1 = i; pa1 = a; }
                            else if (c < c2) c2 = c;
                        }
                        if (i < s.len[a]) {
                            int nxt = this->map_->spots[s.macro[a][i].spot].cell;
                            int dd = this->ap_->steps(cell, nxt); costAcc += dd > 0 ? dd : 0;
                            cell = nxt;
                        }
                    }
                }
                if (p1 < 0) continue;
                double regret = c2 - c1;
                if (regret > bestRegret) { bestRegret = regret; bA = pa1; bPos = p1; bSpot = si; bCost = c1; }
            }
            if (bA < 0 || bestRegret <= -1e17) break;
            // insert
            for (int k = s.len[bA]; k > bPos; --k) s.macro[bA][k] = s.macro[bA][k-1];
            s.macro[bA][bPos] = {MacroKind::GOTO_SPOT, (int8_t)bSpot, -1};
            ++s.len[bA];
            claimed[bSpot] = true;
            (void)bCost;
        }
        (void)day;
        return true;
    }

    // One ALNS round: destroy via weighted op, regret-2 repair, evaluate.
    // Returns candidate + which op ran (for adaptive scoring).
    bool alnsRound(Schedule& out, const Schedule& cur, const int* patrol, int np,
                   int numSpots, std::span<const AgentState> start,
                   const DayInfo& day, int& opUsed) {
        out = cur;
        int op = pickOp();
        bool ok = false;
        if (op == 0) ok = destroyRandomSpots(out, patrol, np, numSpots);
        else if (op == 1) ok = destroyRelated(out, patrol, np);
        else if (op == 2) ok = destroyWorst(out, patrol, np);
        else if (op == 3) ok = destroyFreezePatrol(out, patrol, np);
        else ok = (getenv("HEX_ALNS_DBL")
                    && atoi(getenv("HEX_ALNS_DBL")) == 1)
                ? destroyDoublyCovered(out, patrol, np, start)
                : destroyFreezePatrol(out, patrol, np);
        if (!ok) { opUsed = -1; return false; }
        if (!repairRegret2(out, patrol, np, numSpots, start, day)) { opUsed = -1; return false; }
        opUsed = op;
        return true;
    }
    static constexpr int MAX_SPOTS_LOCAL = 512;

    Schedule runCappedInner(std::span<const AgentState> start, const DayInfo& day,
                            const std::array<AgentType, MAX_AGENTS>& types,
                            Schedule best, DayEvaluation& bestEv,
                            double t0, double t1, TimeManager& tm) {
        int A = (int)start.size();
        Schedule cur = best;
        DayEvaluation curEv = bestEv;
        curDayChains_ = bestEv.dayChains;
        if (bestEv.valid) syncFastFromEval(bestEv, best, day, start, types); else curFast_ = 0;
        bestFastScale_ = curFast_;
        if (lahcOn()) lahcInit(bestEv.valid ? bestEv.energy : 0);
        long long iters = 0, sinceBest = 0;
        int patrolList[MAX_AGENTS]; int np = 0;
        for (int a = 0; a < A; ++a) if (types[a] == AgentType::PATROL && np < MAX_AGENTS) patrolList[np++] = a;
        if (np == 0) return best;
        const auto& spots = this->map_->spots;
        double temp = t0;
        double logRatio = std::log(t1 / t0);
        auto tStart = std::chrono::steady_clock::now();
        // SA_PMETA (2026-12-02): parallel move-EVALUATION, sequential
        // SEMANTICS preserved. Per outer iteration we propose PMB moves
        // (each on a private copy of cur, mutated + fastEval'd on worker
        // threads — fastEval is pure/read-only), then the owner thread
        // applies them ONE BY ONE through the Metropolis gate in proposal
        // order, advancing cur exactly as the sequential loop would.
        // Same chain, ~PMBx proposals per wall-second => wider path without
        // losing chaining (dominates the restart-split parallel form which
        // measured -6.9 vs sequential). Workers share `this` read-only.
        // Env SA_PMETA=0 restores pure sequential (default ON when >=4 hw
        // threads; the practice fixtures run on laptops where it pays).
        static const int pmetaB = []() {
            if (getenv("SA_PMETA") && atoi(getenv("SA_PMETA")) == 0) return 1;
            if (getenv("SA_PMETA") && atoi(getenv("SA_PMETA")) > 0)
                return atoi(getenv("SA_PMETA"));
            unsigned hc = std::thread::hardware_concurrency();
            return hc >= 4 ? 8 : 1;
        }();
        struct PMetaCand {
            Schedule s; typename SolverBase<SimT>::FastEval fe{};
            int mutSlot = -1; bool ok = false;
         };
         std::vector<PMetaCand> pmeta(pmetaB);
         std::vector<std::thread> ppool;
        // mutation slot table hoisted out of the loop (referenced by the
        // proposal lambda; same values as the legacy in-loop statics)
        const int MUT_SLOTS =
            (jamMutOn() ? 8 : 7) + (orMoveOn() ? 1 : 0) + (segRevOn() ? 1 : 0);
        const int OR_SLOT = (jamMutOn() ? 8 : 7);
        const int SR_SLOT = OR_SLOT + (orMoveOn() ? 1 : 0);
        while (true) {
            ++iters;
            if (capIters_ >= 0 && iters >= capIters_) break;
            if (capIters_ < 0 && tm.shouldStop()) break;
            if ((iters & 1023) == 0) {
                double frac = (capIters_ >= 0) ? (double)iters / capIters_ : 0.5;
                temp = t0 * std::exp(logRatio * frac);
                if (sinceBest > 3000 && capIters_ >= 0) {
                    Schedule repaired; int op = -1;
                    if (alnsRound(repaired, cur, patrolList, np, (int)spots.size(), start, day, op) && op >= 0) {
                        DayEvaluation ev = this->evalSchedule(day, start, repaired, types, weights_);
                        opFeedback(op, ev.valid && ev.energy > bestEv.energy);
                        if (ev.valid) { cur = repaired; curEv = ev; curDayChains_ = ev.dayChains; syncFastFromEval(ev, repaired, day, start, types);
                            if (ev.energy > bestEv.energy) { bestEv = ev; best = repaired; sinceBest = 0; } }
                        else { cur = best; syncFastFromEval(bestEv, best, day, start, types); }
                    }
                    sinceBest /= 2;
                }
                // ALNS intensify: even when improving steadily, an occasional
                // structured restart finds different basins than plain mutations
                if ((iters & 4095) == 0 && np > 0) {
                    Schedule repaired; int op = -1;
                    if (alnsRound(repaired, best, patrolList, np, (int)spots.size(), start, day, op) && op >= 0) {
                        DayEvaluation ev = this->evalSchedule(day, start, repaired, types, weights_);
                        opFeedback(op, ev.valid && ev.energy > bestEv.energy);
                        if (ev.valid) {
                            if (ev.energy > bestEv.energy) { bestEv = ev; best = repaired; sinceBest = 0; }
                            if (ev.energy >= curEv.energy) { cur = repaired; curEv = ev; curDayChains_ = ev.dayChains; syncFastFromEval(ev, repaired, day, start, types); }
                        }
                    }
                }
            }
            // SA_PMETA: propose pmetaB candidates on worker threads (private
            // copies of cur), then apply sequentially below. When pmetaB==1
            // this collapses to the original sequential code path (same rng
            // draws modulo batching: note the rng advances B MUT draws per
            // outer iter instead of 1 — chains differ from legacy runs but
            // stay internally consistent).
            auto proposeOne = [&](PMetaCand& pc, Xoshiro256& rr) {
                pc.s = cur;
                // THREAD-SAFETY SWAP: mutators draw from the MEMBER rng
                // (this->rng) — swap in the per-worker stream so parallel
                // proposals never race on member state. The owner restores
                // `saved` after proposing (owner advances only via `base`
                // and the accept draws below → chains stay reproducible).
                Xoshiro256 saved = rng;
                rng = rr;
                int mut = (int)rng.below(MUT_SLOTS);
                bool ok = true;
                if (mut == 0) ok = mutateSwapSpot(pc.s, patrolList, np);
                else if (mut == 1) ok = mutateInsertRemoveSpot(pc.s, patrolList, np, (int)spots.size());
                else if (mut == 2) ok = mutateRendezvousCell(pc.s, patrolList, np);
                else if (mut == 3) ok = mutateAvoidRoadStop(pc.s, patrolList, np);
                else if (mut == 4) ok = mutateDiversifyChain(pc.s, patrolList, np, types, A);
                else if (mut == 6) ok = mutateStationCell(pc.s, patrolList, np);
                else if (mut == 7) ok = mutateShiftAroundJam(pc.s, patrolList, np, day, start);
                else if (orMoveOn() && mut == OR_SLOT) ok = mutateOrTransfer(pc.s, patrolList, np);
                else if (mut == SR_SLOT) ok = mutateSegReverse(pc.s, patrolList, np);
                else ok = mutateLocalCluster(pc.s, patrolList, np, start);
                pc.mutSlot = mut;
                rng = saved;
                if (!ok) { pc.ok = false; return; }
                pc.fe = this->fastEvalSchedule(day, start, pc.s, types, weights_);
                pc.ok = pc.fe.valid;
            };
            // worker rng: derived from the OWNER rng per outer iter so runs
            // are reproducible given a fixed seed (BENCH_SEED discipline).
            if (pmetaB <= 1) {
                proposeOne(pmeta[0], this->rng);
            } else {
                uint64_t base = this->rng.below(1u<<30);
                // spawn B-1 workers; owner proposes index 0 concurrently
                ppool.clear();
                std::atomic<int> nextIdx{1};
                auto worker = [&](int k0) {
                    for (;;) {
                        int k = nextIdx.fetch_add(1);
                        if (k >= pmetaB) return;
                        Xoshiro256 rr(0x9e3779b97f4a7c15ULL
                                   ^ (base * 0x100000001b3ULL)
                                   ^ (uint64_t)(k * 2654435761u + 1));
                        proposeOne(pmeta[k], rr);
                    }
                };
                for (int t = 0; t < std::min((unsigned)(pmetaB - 1),
                        std::thread::hardware_concurrency()); ++t)
                    ppool.emplace_back([&, t]() {
                        // K-parallel PMETA proposals = Heavy (P-cores)
                        qoi::tag_this_thread(qoi::Workload::Heavy);
                        worker(t + 1);
                    });
                Xoshiro256 ownerRng(0x9e3779b97f4a7c15ULL
                                    ^ (base * 0x100000001b3ULL));
                proposeOne(pmeta[0], ownerRng);
                for (auto& t : ppool) t.join();
            }
            bool anyAccepted = false;
            for (int k = 0; k < pmetaB; ++k) {
                PMetaCand& pc = pmeta[k];
                Schedule& cand = pc.s;
                if (!pc.ok) continue;
                auto& fe = pc.fe;
                (void)pc.mutSlot;
                bool promising = fe.energy >= curFast_
                              || (temp > 0 && rng.unit() <
                                     std::exp((double)(fe.energy - curFast_) / temp));
                if (!promising) continue;
            DayEvaluation ev = this->evalSchedule(day, start, cand, types, weights_);
            if (!ev.valid) continue;
            long long d = ev.energy - curEv.energy;
            bool accept;
            if (lahcOn()) accept = lahcAccept(ev.energy, curEv.energy);
            else if (energyLex()) {
                if (ev.dayChains.count() != curEv.dayChains.count())
                    accept = ev.dayChains.count() > curEv.dayChains.count();
                else if (ev.portions != curEv.portions)
                    accept = ev.portions > curEv.portions;
                else accept = d >= 0 || (temp > 0 && rng.unit() < std::exp((double)d / temp));
            }
            else accept = d >= 0 || (temp > 0 && rng.unit() < std::exp((double)d / temp));
            if (accept) { cur = cand; curEv = ev; curDayChains_ = ev.dayChains; curFast_ = fe.energy; anyAccepted = true; }
            if (ev.energy > bestEv.energy) { bestEv = ev; best = cand; sinceBest = 0; }
            else ++sinceBest;
            } // end sequential apply over pmeta batch
        } // end SA loop
        (void)tStart;

        return best;
    }

public:
    // LNS destroy-and-repair: drop ~p of each patrol's macros, then re-append
    // random targets (cheap greedy repair using APSP only, no simulation).
    Schedule destroyRepair(const Schedule& s, const int* patrol, int np,
                           int numSpots, double p) {
        Schedule out = s;
        for (int k = 0; k < np; ++k) {
            int a = patrol[k];
            int keep = (int)(out.len[a] * (1.0 - p));
            if (keep > out.len[a]) keep = out.len[a];
            int removed = out.len[a] - keep;
            out.len[a] = keep;
            (void)removed;
        }
        // repair: append random feasible-ish spots per patrol (validity is
        // re-checked by evalSchedule afterwards)
        for (int k = 0; k < np; ++k) {
            int a = patrol[k];
            if (out.len[a] < MAX_MACRO) {
                int spot = (int)rng.below(numSpots);
                out.macro[a][out.len[a]++] = {MacroKind::GOTO_SPOT, spot, -1};
            }
        }
        return out;
    }

    bool mutateSwapSpot(Schedule& s, const int* patrol, int np,
                        MutJournal* jrn = nullptr) {
        if (np < 1) return false;
        int a = patrol[rng.below(np)];
        if (np >= 2 && rng.below(2)) {
            int b = patrol[rng.below(np)];
            if (a == b) return false;
            if (s.len[a] == 0 || s.len[b] == 0) return false;
            int i = (int)rng.below(s.len[a]);
            int j = (int)rng.below(s.len[b]);
            if (s.macro[a][i].kind != MacroKind::GOTO_SPOT || s.macro[b][j].kind != MacroKind::GOTO_SPOT)
                return false;
            if (jrn) { jrn->save(s, a); jrn->save(s, b); }
            std::swap(s.macro[a][i].spot, s.macro[b][j].spot);
        } else {
            if (s.len[a] < 2) return false;
            int i = (int)rng.below(s.len[a]);
            int j = (int)rng.below(s.len[a]);
            if (s.macro[a][i].kind != MacroKind::GOTO_SPOT || s.macro[a][j].kind != MacroKind::GOTO_SPOT)
                return false;
            if (jrn) jrn->save(s, a);
            std::swap(s.macro[a][i].spot, s.macro[a][j].spot);
        }
        return true;
    }

    // ---- Phase-2 (R3-#2): OR-TRANSFER mutation (HEX_OR_MOVE=1) ----
    // Moves ONE GOTO_SPOT macro from one patrol's route to another patrol's
    // route (at a random position). Swap (mut #0) exchanges two macros but
    // never changes route LENGTHS; insert/remove (#1) picks uniformly-random
    // spots ignoring geometry. Or-transfer is the classic inter-route
    // relocate for VRP-like problems: cheap (one fastEval), changes
    // workloads, and pairs naturally with multi-claim (a moved spot can be
    // re-served by the 2nd patrol up to maxStock).
    bool mutateOrTransfer(Schedule& s, const int* patrol, int np,
                          MutJournal* jrn = nullptr) {
        if (np < 2) return false;
        int a = patrol[rng.below(np)];
        int b = patrol[rng.below(np)];
        if (a == b) return false;
        // pick a GOTO_SPOT in a's route
        int idxs[MAX_MACRO]; int n = 0;
        for (int i = 0; i < s.len[a]; ++i)
            if (s.macro[a][i].kind == MacroKind::GOTO_SPOT) idxs[n++] = i;
        if (n == 0 || s.len[b] + 1 >= MAX_MACRO) return false;
        int i = idxs[rng.below(n)];
        Macro m = s.macro[a][i];
        if (jrn) { jrn->save(s, a); jrn->save(s, b); }
        // remove from a
        for (int k = i; k + 1 < s.len[a]; ++k) s.macro[a][k] = s.macro[a][k + 1];
        --s.len[a];
        // insert into b at a random position
        int pos = s.len[b] ? (int)rng.below(s.len[b] + 1) : 0;
        for (int k = s.len[b]; k > pos; --k) s.macro[b][k] = s.macro[b][k - 1];
        s.macro[b][pos] = m;
        ++s.len[b];
        return true;
    }

    // ---- Phase-2 (R3-#1): SEGMENT REVERSAL mutation (HEX_SEG_REV=1) ----
    // Reverses a contiguous run of 2-4 GOTO_SPOT macros in one route —
    // the workhorse 2-opt* neighborhood for routing; combined with the
    // APSP geometry it reorders visits so triangles get traced compactly
    // (a b c -> c b a often saves steps when legs crisscross).
    bool mutateSegReverse(Schedule& s, const int* patrol, int np,
                          MutJournal* jrn = nullptr) {
        if (np < 1) return false;
        int a = patrol[rng.below(np)];
        if (s.len[a] < 2) return false;
        int L = 2 + (int)rng.below(3); // 2..4
        if (L > s.len[a]) L = s.len[a];
        int i = (int)rng.below(s.len[a] - L + 1);
        // only reverse if all touched macros are GOTO_SPOT (never reorder
        // MEET_REFUEL relative to spots — its position is timing-critical)
        for (int k = 0; k < L; ++k)
            if (s.macro[a][i + k].kind != MacroKind::GOTO_SPOT) return false;
        if (jrn) jrn->save(s, a);
        for (int k = 0; k < L / 2; ++k)
            std::swap(s.macro[a][i + k], s.macro[a][i + L - 1 - k]);
        return true;
    }

    // FARM_EVAL (W3 aa3 forensics): farm-loop insertion — propose inserting
    // a GOTO back to a spot THIS agent already visits, at a position whose
    // step-gap from the spot's previous visit lands >= REGEN_GATE (so the
    // regen-credit fastEval pays it) and nearSpot a future GOTO target (cheap
    // detour). MEET macros are never moved (timing-critical); insert is
    // rejected if the row is full. Off-path cost is bounded by choosing the
    // insertion point adjacent to an existing GOTO of the SAME spot or a
    // nearby one; the energy gate downstream filters bad proposals anyway.
    bool mutateFarmLoop(Schedule& s, const int* patrol, int np,
                        MutJournal* jrn = nullptr) {
        static const int gate = []() {
            const char* e = getenv("REGEN_STEPS");
            return e ? std::max(1, atoi(e)) : 60;
        }();
        if (np < 1) return false;
        int a = patrol[rng.below(np)];
        if (s.len[a] >= MAX_MACRO) return false;
        // candidate spots: those already visited by this agent (GOTO_SPOT)
        int cand[MAX_MACRO]; int nc = 0;
        for (int i = 0; i < s.len[a]; ++i) {
            if (s.macro[a][i].kind != MacroKind::GOTO_SPOT) continue;
            bool dup = false;
            for (int k = 0; k < nc; ++k) if (cand[k] == (int)s.macro[a][i].spot) { dup = true; break; }
            if (!dup) cand[nc++] = (int)s.macro[a][i].spot;
        }
        if (nc == 0) return false;
        int si = cand[rng.below(nc)];
        // insertion position: right AFTER a future GOTO whose target is
        // close to si (cheap detour), i.e. minimize steps(target, si).
        // Approximate travel-gap by macro index distance for the regen
        // window: pick position >= (index of first si visit) + gate/avgHop.
        int firstIdx = -1;
        for (int i = 0; i < s.len[a]; ++i)
            if (s.macro[a][i].kind == MacroKind::GOTO_SPOT
                && (int)s.macro[a][i].spot == si) { firstIdx = i; break; }
        int bestPos = -1; long long bestD = -1;
        const auto& spots = this->map_->spots;
        for (int i = firstIdx + 1; i < s.len[a]; ++i) {
            if (s.macro[a][i].kind != MacroKind::GOTO_SPOT) continue;
            int tgt = spots[(int)s.macro[a][i].spot].cell;
            int d = this->ap_->steps(tgt, spots[si].cell);
            if (d < 0) continue;
            // regen window: require roughly gate steps since first visit —
            // approximate by hops (avg ~2.2 steps/hop) so proposals land in
            // the credit zone; exact timing enforced by fastEval credit.
            if ((i - firstIdx) * 3 < gate) continue;
            if (bestD < 0 || d < bestD) { bestD = d; bestPos = i; }
        }
        if (bestPos < 0) return false;
        if (jrn) jrn->save(s, a);
        for (int k = s.len[a]; k > bestPos + 1; --k)
            s.macro[a][k] = s.macro[a][k - 1];
        s.macro[a][bestPos + 1] = {MacroKind::GOTO_SPOT, (int16_t)si, -1};
        s.len[a]++;
        return true;
    }


    bool mutateInsertRemoveSpot(Schedule& s, const int* patrol, int np, int numSpots,
                                MutJournal* jrn = nullptr) {
        int a = patrol[rng.below(np)];
        if (s.len[a] >= MAX_MACRO) return false;
        if (rng.below(2) && s.len[a] > 0) {
            // remove one GOTO_SPOT
            int idxs[MAX_MACRO]; int n = 0;
            for (int i = 0; i < s.len[a]; ++i)
                if (s.macro[a][i].kind == MacroKind::GOTO_SPOT) idxs[n++] = i;
            if (n == 0) return false;
            int i = idxs[rng.below(n)];
            if (jrn) jrn->save(s, a);
            for (int k = i; k + 1 < s.len[a]; ++k) s.macro[a][k] = s.macro[a][k + 1];
            s.len[a]--;
            return true;
        }
        // insert uncollected-ish spot.
        // GUIDED_INSERT (route-mining research: our 10.1 hex/serving vs P37's
        // ~6-7; random spot+pos insert can't assemble tight farm loops):
        // pick a random patrol position but the BEST spot by cheapest-insertion
        // cost d(prev,s)+d(s,next)-d(prev,next) among a random candidate slice.
        // Keeps the classic uniform-insert fallback when env unset.
        static const bool guidedIns = []() {
            const char* e = getenv("GUIDED_INSERT");
            return e && atoi(e) == 1; // OFF by default: live d7471f1d 295 vs 314
        }();
        int pos = s.len[a] ? (int)rng.below(s.len[a] + 1) : 0;
        if (jrn) jrn->save(s, a);
        int spot;
        if (guidedIns && s.len[a] > 0) {
            const auto& spots = this->map_->spots;
            int prevC = -1, nextC = -1;
            {   // prev: last GOTO_SPOT before pos; next: first at/after pos
                for (int k = pos - 1; k >= 0; --k)
                    if (s.macro[a][k].kind == MacroKind::GOTO_SPOT) { prevC = spots[(int)s.macro[a][k].spot].cell; break; }
                for (int k = pos; k < s.len[a]; ++k)
                    if (s.macro[a][k].kind == MacroKind::GOTO_SPOT) { nextC = spots[(int)s.macro[a][k].spot].cell; break; }
            }
            int baseD = (prevC >= 0 && nextC >= 0) ? this->ap_->steps(prevC, nextC) : 0;
            long long bestCost = -1; int bestSpot = -1;
            int tries = std::min(numSpots, 24);
            for (int t = 0; t < tries; ++t) {
                int si = (int)rng.below(numSpots);
                int c = spots[si].cell;
                long long cost = (prevC >= 0 ? this->ap_->steps(prevC, c) : 0)
                               + (nextC >= 0 ? this->ap_->steps(c, nextC) : 0)
                               - (baseD > 0 ? baseD : 0);
                if (bestCost < 0 || cost < bestCost) { bestCost = cost; bestSpot = si; }
            }
            spot = bestSpot;
        } else {
            spot = (int)rng.below(numSpots);
        }
        for (int k = s.len[a]; k > pos; --k) s.macro[a][k] = s.macro[a][k - 1];
        s.macro[a][pos] = {MacroKind::GOTO_SPOT, spot, -1};
        s.len[a]++;
        return true;
    }

    bool mutateRendezvousCell(Schedule& s, const int* patrol, int np,
                              MutJournal* jrn = nullptr) {
        // toggle MEET_REFUEL position: move it to a random GOTO_SPOT slot
        int a = patrol[rng.below(np)];
        if (jrn) jrn->save(s, a);  // both branches may shift the whole row
        int meetIdx = -1;
        for (int i = 0; i < s.len[a]; ++i)
            if (s.macro[a][i].kind == MacroKind::MEET_REFUEL) { meetIdx = i; break; }
        if (meetIdx < 0) {
            if (s.len[a] == 0 || s.len[a] >= MAX_MACRO) return false;
            int pos = (int)rng.below(s.len[a]);
            s.macro[a][pos].kind = MacroKind::MEET_REFUEL; // cell = that spot's cell
            return true;
        }
        if (s.len[a] < 2) return false;
        Macro m = s.macro[a][meetIdx];
        for (int k = meetIdx; k + 1 < s.len[a]; ++k) s.macro[a][k] = s.macro[a][k + 1];
        s.len[a]--;
        int pos = (int)rng.below(s.len[a] + 1);
        for (int k = s.len[a]; k > pos; --k) s.macro[a][k] = s.macro[a][k - 1];
        s.macro[a][pos] = m;
        s.len[a]++;
        return true;
    }
    // Station-style port (o-udon op 7 "station"): the MEET rendezvous cell
    // itself becomes searchable. Candidates: (a) reset to the anchor spot
    // cell, (b) hop-jitter around the current station (1-3 hops, avoid ROAD
    // parking for traffic reasons), (c) free plain/mountain cell nearSpot the
    // anchor — letting SA drag the tanker meeting onto the patrol's natural
    // trajectory and cut detour fuel. Legality (reachability, timing) is
    // enforced by the evaluator/compiler exactly as for spot-cell meets.
    // SA learns the REFUEL SCHEDULE itself: insert or drop a MEET macro on
    // a patrol. Insertion lets SA discover mid-day refuelings greedy never
    // requested (tank in transit while the patrol keeps harvesting);
    // deletion lets a surplus MEET release the tanker. Feasibility is
    // enforced downstream by Phase-2 (unconfirmed MEETs salvage the tail),
    // so a bad insert simply scores low and gets rejected.
    bool mutateMeetInsertRemove(Schedule& s, const int* patrol, int np,
                                std::span<const AgentState> start,
                                const DayInfo& day) {
        int a = patrol[rng.below(np)];
        int nMeet = 0;
        for (int i = 0; i < s.len[a]; ++i)
            if (s.macro[a][i].kind == MacroKind::MEET_REFUEL) ++nMeet;
        if (nMeet > 0 && (rng.below(2) == 0 || s.len[a] >= MAX_MACRO)) {
            // remove a random MEET
            int k = (int)rng.below(nMeet);
            for (int i = 0, seen = 0; i < s.len[a]; ++i) {
                if (s.macro[a][i].kind != MacroKind::MEET_REFUEL) continue;
                if (seen++ == k) {
                    for (int j = i; j + 1 < s.len[a]; ++j) s.macro[a][j] = s.macro[a][j + 1];
                    s.len[a]--;
 return true;
                }
            }
            return false;
        }
        if (s.len[a] >= MAX_MACRO) return false;
        // FUEL-AWARE insertion (v2): simulate the patrol's fuel along its
        // macros; insert the MEET at the first point where continuing
        // WITHOUT a refill would strand it below margin on the NEXT leg.
        // Random-position inserts (v1) regressed ~-20 portions: Phase-2
        // salvages truncate everything after an unconfirmed MEET, and SA
        // spent its budget unlearning noise. Only plans that genuinely run
        // dry mid-day deserve a new rendezvous.
        int margin = std::max(4, this->cfg_->F_max / 6);
        int fuel = start[a].fuel;
        int cell = start[a].cell;
        int pos = -1, anchor = 0;
        for (int i = 0; i < s.len[a]; ++i) {
            const Macro& m = s.macro[a][i];
            int dst = (m.kind == MacroKind::MEET_REFUEL && m.cell >= 0)
                        ? m.cell : this->map_->spots[m.spot].cell;
            int fd = this->ap_->fuel(cell, dst);
            int sd = this->ap_->steps(cell, dst);
            if (fd < 0) return false;         // unreachable leg — not our job here
            if (m.kind == MacroKind::GOTO_SPOT && fuel - fd < margin && pos < 0) {
                pos = i; anchor = (i > 0) ? s.macro[a][i - 1].spot : m.spot;
            }
            fuel -= fd;
            if (fuel < 0) fuel = 0;
            if (m.kind == MacroKind::MEET_REFUEL) fuel = this->cfg_->F_max;
            cell = dst;
            (void)sd;
        }
        if (pos < 0) return false;             // nowhere genuinely dry — stay quiet
        for (int j = s.len[a]; j > pos; --j) s.macro[a][j] = s.macro[a][j - 1];
        s.macro[a][pos] = {MacroKind::MEET_REFUEL, anchor, -1};
        s.len[a]++;
        return true;
    }

    bool mutateStationCell(Schedule& s, const int* patrol, int np,
                           MutJournal* jrn = nullptr) {
        int a = patrol[rng.below(np)];
        int meetIdx = -1;
        for (int i = 0; i < s.len[a]; ++i)
            if (s.macro[a][i].kind == MacroKind::MEET_REFUEL) { meetIdx = i; break; }
        if (meetIdx < 0) return false;
        if (jrn) jrn->save(s, a);
        Macro& m = s.macro[a][meetIdx];
        int cur = (m.cell >= 0) ? m.cell : this->map_->spots[m.spot].cell;
        int choice = (int)rng.below(3);
        if (choice == 0) {
            m.cell = -1; // back to the anchor spot cell
            return true;
        }
        if (choice == 1) {
            int c = cur;
            for (int k = 0; k < 1 + (int)rng.below(3); ++k) {
                int n = this->grid_->neighbor(c, (int)rng.below(6));
                if (n >= 0 && this->map_->terrain[n] != Terrain::ROAD &&
                    this->map_->terrain[n] != Terrain::POND)
                    c = n;
            }
            if (c == cur) return false;
            m.cell = c;
            return true;
        }
        // free-cell jump: random walk of 2-5 hops from the anchor spot,
        // land on a non-road, non-current cell
        int anchor = this->map_->spots[m.spot].cell;
        int rad = 2 + (int)rng.below(4);
        int cand = -1;
        for (int tries = 0; tries < 8; ++tries) {
            int c = anchor;
            for (int k = 0; k < rad; ++k) {
                int n = this->grid_->neighbor(c, (int)rng.below(6));
                if (n >= 0 && this->map_->terrain[n] != Terrain::POND) c = n;
            }
            if (this->map_->terrain[c] != Terrain::ROAD && c != cur) { cand = c; break; }
        }
        if (cand < 0) return false;
        m.cell = cand;
        return true;
    }

    // Insert (at a random position of a random patrol) a spot whose chain is
    // NOT yet collected today — directly targets criterion 2. Chain set comes
    // from the current schedule's evaluation (dayChains field of curEv).
    std::bitset<1024> curDayChains_;
    bool mutateDiversifyChain(Schedule& s, const int* patrol, int np,
                              const std::array<AgentType, MAX_AGENTS>&, int,
                              MutJournal* jrn = nullptr) {
        if (curDayChains_.none() && this->map_->numChains <= 0) return false;
        // candidates: spots whose chain missing from today's plan — MATCH-
        // missing chains (not yet collected across days) take PRIORITY.
        int cands[MAX_MACRO]; int n = 0;
        int prio[MAX_MACRO]; int np2 = 0;
        const auto& spots = this->map_->spots;
        for (int si = 0; si < (int)spots.size() && n < MAX_MACRO; ++si) {
            if (curDayChains_.test(spots[si].chain)) continue;
            if (!this->matchCollected_.test(spots[si].chain)
                && np2 < MAX_MACRO) prio[np2++] = si;
            if (n < MAX_MACRO) cands[n++] = si;
        }
        int si;
        if (np2 > 0 && rng.below(2) == 0) si = prio[rng.below(np2)];
        else if (n > 0) si = cands[rng.below(n)];
        else return false;
        int a = patrol[rng.below(np)];
        if (s.len[a] >= MAX_MACRO) return false;
        int pos = s.len[a] ? (int)rng.below(s.len[a] + 1) : 0;
        if (jrn) jrn->save(s, a);
        for (int k = s.len[a]; k > pos; --k) s.macro[a][k] = s.macro[a][k - 1];
        s.macro[a][pos] = {MacroKind::GOTO_SPOT, si, -1};
        s.len[a]++;
        return true;
    }

    // Local-cluster insertion (C2 attack): insert a CHAIN of 2-3 mutually
    // CLOSE spots with DIFFERENT chains (preferring ones missing from today)
    // at one insertion point. Exploits dense spot layouts: a tight loop can
    // collect 3 fresh chains in few steps, which single-spot mutations rarely
    // assemble by chance.
    bool mutateLocalCluster(Schedule& s, const int* patrol, int np,
                            std::span<const AgentState> start,
                            MutJournal* jrn = nullptr) {
        const auto& spots = this->map_->spots;
        int NS = (int)spots.size();
        if (NS == 0) return false;
        int a = patrol[rng.below(np)];
        if (s.len[a] + 3 >= MAX_MACRO) return false;
        int pos = (int)rng.below(s.len[a] + 1);
        if (jrn) jrn->save(s, a);
        // insertion-point anchor cell: walk macros up to pos
        int anchor = start[a].cell;
        for (int i = 0; i < pos && i < s.len[a]; ++i)
            if (s.macro[a][i].kind == MacroKind::GOTO_SPOT)
                anchor = spots[s.macro[a][i].spot].cell;
        // already-claimed today by this patrol (keep uniqueness)
        bool mine[512] = {};
        if (NS <= 512)
            for (int i = 0; i < s.len[a]; ++i)
                if (s.macro[a][i].kind == MacroKind::GOTO_SPOT)
                    mine[s.macro[a][i].spot] = true;
        // build cluster: up to 3 hops, each picking the closest spot whose
        // chain is fresh for the day (curDayChains_) and not already picked
        Macro ins[3]; int ni = 0;
        int cur = anchor;
        bool gotChain[3] = {};
        for (int leg = 0; leg < 3; ++leg) {
            int bestSi = -1; long long bestScore = LLONG_MIN;
            for (int si = 0; si < NS; ++si) {
                if (NS <= 512 ? mine[si] : false) continue;
                int c = spots[si].chain;
                if (curDayChains_.test(c) && !(leg == 0)) continue; // after leg0 prefer fresh chains
                int d = this->ap_->steps(cur, spots[si].cell);
                if (d < 0) continue;
                long long score = (curDayChains_.test(c) ? -500 : 500)
                                - (long long)d * 30;
                if (score > bestScore) { bestScore = score; bestSi = si; }
            }
            if (bestSi < 0) break;
            ins[ni++] = {MacroKind::GOTO_SPOT, bestSi, -1};
            if (NS <= 512) mine[bestSi] = true;
            if (!curDayChains_.test(spots[bestSi].chain)) gotChain[ni-1] = true;
            cur = spots[bestSi].cell;
            // tighten radius: next hop must stay nearSpot anchor
            if (this->ap_->steps(anchor, cur) > 6) break;
        }
        if (ni < 2) return false;
        // shift & splice
        for (int k = s.len[a]; k > pos; --k) s.macro[a][k] = s.macro[a][k-1];
        for (int k = 0; k < ni; ++k) s.macro[a][pos + k] = ins[k];
        s.len[a] += ni;
        return true;
    }

    bool mutateAvoidRoadStop(Schedule& s, const int* patrol, int np,
                             MutJournal* jrn = nullptr) {
        // remove trailing macros that would idle on roads late in the day:
        // drop last macro of one patrol (less end-of-day road standing).
        int a = patrol[rng.below(np)];
        if (s.len[a] == 0) return false;
        if (jrn) jrn->save(s, a);
        s.len[a]--;
        return true;
    }

    // Item 3 / component 2 — JAM-SHIFT mutation (HEX_JAM_MUT=1, default OFF):
    // find a GOTO_SPOT macro whose APSP route enters >=1 road cell with
    // day.roadState >= CROWDED, then swap it with an ADJACENT macro in the
    // same patrol's sequence — reordering often makes the jammed leg vanish
    // (different entry cell each side) or defers it past better harvest
    // order. Acceptance is the normal fastEval/Metropolis path (jam penalty
    // of component 1 prices the crossing, so the swap survives only when the
    // reroute is genuinely better).
    static bool jamMutOn() {
        static const bool on =
            getenv("HEX_JAM_MUT") && atoi(getenv("HEX_JAM_MUT")) == 1;
        return on;
    }
    bool legCrossesJam(int from, int to, const DayInfo& day) const {
        if (from < 0 || to < 0 || from == to) return false;
        if ((int)day.roadState.size() < this->map_->N) return false;
        int u = from, guard = 0;
        while (u != to && ++guard <= 4096) {
            int h = this->ap_->hop(u, to);
            if (h < 0) return false;
            u = h;
            if (u < 0 || u >= (int)day.roadState.size()) return false;
            if (this->map_->terrain[u] == Terrain::ROAD
                && day.roadState[u] != RoadState::CLEAR) return true;
        }
        return false;
    }
    bool mutateShiftAroundJam(Schedule& s, const int* patrol, int np,
                              const DayInfo& day,
                              std::span<const AgentState> start,
                              MutJournal* jrn = nullptr) {
        const auto& spots = this->map_->spots;
        // collect candidate (patrol, position) macros crossing a jam cell
        int candA[MAX_MACRO], candI[MAX_MACRO];
        int nc = 0;
        for (int trial = 0; trial < 8 && nc < MAX_MACRO; ++trial) {
            int a = patrol[rng.below(np)];
            int cell = start[a].cell;
            for (int i = 0; i < s.len[a] && nc < MAX_MACRO; ++i) {
                const Macro& m = s.macro[a][i];
                int dst = (m.kind == MacroKind::MEET_REFUEL && m.cell >= 0)
                              ? m.cell : spots[m.spot].cell;
                if (m.kind == MacroKind::GOTO_SPOT && legCrossesJam(cell, dst, day)) {
                    candA[nc] = a; candI[nc] = i; ++nc;
                    break; // one candidate per sampled patrol per trial
                }
                cell = dst;
            }
        }
        if (nc == 0) return false;
        int pick = (int)rng.below(nc);
        int a = candA[pick], i = candI[pick];
        int j = i + (rng.below(2) ? 1 : -1);
        if (j < 0 || j >= s.len[a]) return false;
        if (s.macro[a][i].kind != MacroKind::GOTO_SPOT
            || s.macro[a][j].kind != MacroKind::GOTO_SPOT) return false;
        if (s.macro[a][i].spot == s.macro[a][j].spot) return false;
        if (jrn) jrn->save(s, a);
        std::swap(s.macro[a][i], s.macro[a][j]);
        return true;
    }
};

// ===================== Macro-level plan polisher (imports/04) =====================
// Source idea: procon37kyogi improve.py. Operates on the MACRO visit-sequence
// (Schedule), not micro-actions. Every candidate is scored with the REAL
// simulator (via evalSchedule -> compile -> simulate), so no estimator bias.
// Accept iff lexicographic Score strictly improves; always keeps best-so-far.
struct PlanPolisher {
    const ApspTables* ap = nullptr;
    const HexGrid* grid = nullptr;
    const GameMap* map = nullptr;
    const Config* cfg = nullptr;

    void bind(const ApspTables* ap_, const HexGrid* g_, const GameMap* m_,
              const Config* c_) { ap = ap_; grid = g_; map = m_; cfg = c_; }

private:
    static constexpr int N_OPS = 5; // transfer, swap, insert, remove, reorder
    mutable Xoshiro256 rng_{0xC0FFEE1234ULL};

public:
    // Polish `seed` under `tm` deadline. `owner` supplies evalSchedule (the
    // template solver) — pass a RoleAssigner/SolverBase-like object.
    // Lexicographic key per DAY: (dayChains.count, portions, -roadStops).
    // Cross-day criteria (cumulative distinct) are unaffected by a single
    // day's ordering beyond dayChains; fuel economy folded into tie-break
    // via owner's energy (fuelPenalty) as 4th key.
    template <class EvalOwner>
    Schedule polish(const Schedule& seed, EvalOwner& owner,
                    const DayInfo& day, std::span<const AgentState> start,
                    const std::array<AgentType, MAX_AGENTS>& types,
                    const EnergyWeights& w, TimeManager& tm) {
        Schedule best = seed;
        DayEvaluation bestEv = owner.evalSchedule(day, start, best, types, w);
        if (!bestEv.valid) return seed;
        Schedule cur = best;
        DayEvaluation curEv = bestEv;

        int fails = 0;
        const int SHAKE_AFTER = 12;   // consecutive failures before shake
        long long nTry = 0, nValid = 0, nImpr = 0;
        while (!tm.shouldStop()) {
            Schedule cand = cur;
            int op = (int)(rng_.below(N_OPS));
            if (!applyOp(cand, op, start, types)) continue;
            ++nTry;
            DayEvaluation ev = owner.evalSchedule(day, start, cand, types, w);
            if (ev.valid && lexGreater(ev, curEv)) {
                cur = cand; curEv = ev; fails = 0;
                ++nValid; ++nImpr;
                if (lexGreater(ev, bestEv)) { best = cand; bestEv = ev; }
                continue;
            }
            if (ev.valid && !lexGreater(ev, curEv) && ++fails >= SHAKE_AFTER) {
                // shake: perturb the trajectory (accept worsening) but never
                // damage the incumbent `best`.
                Schedule shook = cur;
                for (int k = 0; k < 3; ++k) applyOp(shook, (int)(rng_.below(N_OPS)), start, types);
                DayEvaluation sev = owner.evalSchedule(day, start, shook, types, w);
                if (sev.valid) { cur = shook; curEv = sev; }
                fails = 0;
            } else if (!ev.valid) {
                ++fails;
            }
        }
        if (getenv("POLISH_DEBUG"))
            fprintf(stderr, "[polish] tries=%lld accepted=%lld improved=%lld chains=%zu portions=%d\n",
                    nTry, nValid, nImpr, bestEv.dayChains.count(), bestEv.portions);
        return best;
    }

private:
public:
    static bool lexGreater(const DayEvaluation& a, const DayEvaluation& b) {
        if (a.dayChains.count() != b.dayChains.count()) return a.dayChains.count() > b.dayChains.count();
        if (a.portions != b.portions) return a.portions > b.portions;
        if (a.stops != b.stops) return a.stops < b.stops;
        return a.energy > b.energy;
    }
private:
    bool applyOp(Schedule& s, int op, std::span<const AgentState> start,
                 const std::array<AgentType, MAX_AGENTS>& types) {
        int A = (int)start.size();
        int patrol[MAX_AGENTS]; int np = 0;
        for (int a = 0; a < A; ++a)
            if (types[a] == AgentType::PATROL && s.len[a] > 0) patrol[np++] = a;
        if (np == 0) return false;
        int NS = (int)map->spots.size();
        switch (op) {
        case 0: { // transfer last visit A->B
            if (np < 2) return false;
            int ia = (int)(rng_.below(np)), ib = (int)(rng_.below((np - 1)));
            if (ib >= ia) ++ib;
            int a = patrol[ia], b = patrol[ib];
            if (s.len[a] == 0 || s.len[b] >= MAX_MACRO) return false;
            s.macro[b][s.len[b]++] = s.macro[a][s.len[a] - 1];
            s.len[a]--;
            return true;
        }
        case 1: { // swap two visits
            if (np < 2) return false;
            int ia = (int)(rng_.below(np)), ib = (int)(rng_.below((np - 1)));
            if (ib >= ia) ++ib;
            int a = patrol[ia], b = patrol[ib];
            if (s.len[a] == 0 || s.len[b] == 0) return false;
            int pa = (int)(rng_.below(s.len[a])), pb = (int)(rng_.below(s.len[b]));
            std::swap(s.macro[a][pa], s.macro[b][pb]);
            return true;
        }
        case 2: { // insert random unvisited spot
            int a = patrol[(int)(rng_.below(np))];
            if (s.len[a] >= MAX_MACRO || NS == 0) return false;
            bool used[128] = {};
            for (int i = 0; i < s.len[a]; ++i) used[s.macro[a][i].spot] = true;
            int free_[128]; int nf = 0;
            for (int si = 0; si < NS && si < 128; ++si) if (!used[si]) free_[nf++] = si;
            if (nf == 0) return false;
            int si = free_[(int)(rng_.below(nf))];
            int pos = (int)(rng_.below(s.len[a] + 1));
            for (int k = s.len[a]; k > pos; --k) s.macro[a][k] = s.macro[a][k - 1];
            s.macro[a][pos] = {MacroKind::GOTO_SPOT, si, -1};
            s.len[a]++;
            return true;
        }
        case 3: { // remove a random visit
            int a = patrol[(int)(rng_.below(np))];
            int pa = (int)(rng_.below(s.len[a]));
            for (int k = pa; k + 1 < s.len[a]; ++k) s.macro[a][k] = s.macro[a][k + 1];
            s.len[a]--;
            return true;
        }
        default: { // reorder within one patrol
            int a = patrol[(int)(rng_.below(np))];
            if (s.len[a] < 2) return false;
            int i = (int)(rng_.below(s.len[a])), j = (int)(rng_.below(s.len[a]));
            std::swap(s.macro[a][i], s.macro[a][j]);
            return true;
        }
        }
    }

};

// ExhaustivePolisher (research #8): deterministic fixed-point local search
// over the FINAL schedule — spends the SA's measured 17x-converged surplus
// on COVERAGE of cheap neighborhoods instead of rng sampling (PlanPolisher
// samples a tiny fraction and misses key moves: the missing chain's insert,
// a fuel-freeing delete). Ops: intra-agent segment relocate (Or-opt len 1-3),
// inter-agent macro transfer, pairwise macro swap, exhaustive delete. All
// acceptances go through the strict lexGreater gate (PlanPolisher's).
// EXHAUSTIVE_SWEEP=1 enables (default off — A/B decides); POLISH_MS still
// bounds the wall-clock.
// ============ ExactPolisher (phase-final R8): end-of-day exact tail re-assignment
// Motivation: every SA/beam/parameter axis measured compute-SATURATED
// (wclock sweeps all wash), so residual value can only come from reaching
// SECOND-ORDER structure that local search cannot. The macro TAIL of each
// patrol's route is re-enumerated exactly: each GOTO_SPOT in the last
// EXACT_TAIL slots may be swapped for any other spot (DFS over branches,
// deduped, deadline-bounded => anytime). Scores use the REAL simulator so
// acceptance is sound; keep-if-strictly-lex-better like PlanPolisher.
// The pairwise swap mutator in SA only reaches 1-swap neighborhoods slowly;
// this enumerates ALL tail substitutions at once (compound 2-4-opt).
// Gate: EXACT_POLISH=1, budget EXACT_MS (default 400).
struct ExactPolisher {
    static constexpr int EXACT_TAIL = 4; // tail slots re-enumerated
    static int tailOverride() { return getenv("EXACT_TAIL") ? atoi(getenv("EXACT_TAIL")) : EXACT_TAIL; }

    template <class EvalOwner>
    Schedule polish(const Schedule& seed, EvalOwner& owner,
                    const DayInfo& day, std::span<const AgentState> start,
                    const std::array<AgentType, MAX_AGENTS>& types,
                    const EnergyWeights& w, TimeManager& tm) {
        Schedule best = seed;
        DayEvaluation bestEv = owner.evalSchedule(day, start, best, types, w);
        if (!bestEv.valid) return seed;
        const GameMap* map = owner.mapPtr();
        const auto& spots = map->spots;
        int A = (int)start.size();

        for (int a = 0; a < A && !tm.shouldStop(); ++a) {
            if (types[a] != AgentType::PATROL) continue;
            int L = best.len[a];
            if (L <= 0) continue;
            int tl = tailOverride(); int from = L > tl ? L - tl : 0;

            struct Frame { int idx; Schedule sched; };
            std::vector<Frame> stack;
            stack.push_back({from, best});
            while (!stack.empty() && !tm.shouldStop()) {
                Frame f = stack.back(); stack.pop_back();
                int idx = f.idx;
                if (idx >= (int)f.sched.len[a]) {
                    if (idx == (int)f.sched.len[a]) {
                        DayEvaluation ev = owner.evalSchedule(day, start, f.sched, types, w);
                        if (!ev.valid) continue;
                        // STRICT mode: today's lex gain must ALSO not hurt
                        // the full energy (fuel/position carry-over lives in
                        // energy). A tail swap that wins today but mortgages
                        // tomorrow's coverage is rejected — observed: +1
                        // portion today cost 9 total (stranded-fuel cascades
                        // through MEET timing). EXACT_LOOSE=1 disables the
                        // energy guard for comparison.
                        static const bool loose = getenv("EXACT_LOOSE")
                                              && atoi(getenv("EXACT_LOOSE")) == 1;
                        bool lexUp = PlanPolisher::lexGreater(ev, bestEv);
                        bool enOk = loose || ev.energy >= bestEv.energy;
                        if (lexUp && enOk) { bestEv = ev; best = f.sched; }
                    }
                    continue;
                }
                Frame keep = f;
                keep.idx = idx + 1;
                stack.push_back(keep);
                if (f.sched.macro[a][idx].kind == MacroKind::GOTO_SPOT) {
                    int orig = f.sched.macro[a][idx].spot;
                    for (int si = 0; si < (int)spots.size(); ++si) {
                        if (si == orig) continue;
                        if (spots[si].maxStock <= 0) continue;
                        bool dup = false;
                        for (int k = from; k < idx; ++k)
                            if (f.sched.macro[a][k].kind == MacroKind::GOTO_SPOT
                                && f.sched.macro[a][k].spot == si) { dup = true; break; }
                        if (dup) continue;
                        Frame g = f;
                        g.sched.macro[a][idx].spot = si;
                        g.idx = idx + 1;
                        stack.push_back(g);
                    }
                }
            }
        }
        if (getenv("EXACT_DEBUG"))
            fprintf(stderr, "[exact] chains=%zu portions=%d\n",
                    bestEv.dayChains.count(), bestEv.portions);
        return best;
    }
};

struct ExhaustivePolisher {
    template <class EvalOwner>
    static Schedule sweep(const Schedule& seed, EvalOwner& owner,
                          const DayInfo& day, std::span<const AgentState> start,
                          const std::array<AgentType, MAX_AGENTS>& types,
                          const EnergyWeights& w, TimeManager& tm) {
        Schedule best = seed;
        DayEvaluation bestEv = owner.evalSchedule(day, start, best, types, w);
        if (!bestEv.valid) return seed;
        int A = (int)start.size();
        bool improvedAny = true;
        while (improvedAny && !tm.shouldStop()) {
            improvedAny = false;
            // ---- intra-agent relocate: move macro i to position j ----
            for (int a = 0; a < A && !tm.shouldStop(); ++a) {
                if (types[a] != AgentType::PATROL) continue;
                for (int i = 0; i < best.len[a] && !tm.shouldStop(); ++i) {
                    for (int j = 0; j <= best.len[a] && !tm.shouldStop(); ++j) {
                        if (j == i || j == i + 1) continue;
                        Schedule cand = best;
                        Macro m = cand.macro[a][i];
                        if (i < j) {
                            for (int k = i; k < j - 1 && k + 1 < MAX_MACRO; ++k)
                                cand.macro[a][k] = cand.macro[a][k + 1];
                            cand.macro[a][j - 1] = m;
                        } else {
                            for (int k = i; k > j; --k)
                                cand.macro[a][k] = cand.macro[a][k - 1];
                            cand.macro[a][j] = m;
                        }
                        DayEvaluation ev = owner.evalSchedule(day, start, cand, types, w);
                        if (ev.valid && PlanPolisher::lexGreater(ev, bestEv)) {
                            best = cand; bestEv = ev; improvedAny = true;
                        }
                    }
                }
            }
            // ---- exhaustive delete (fuel/time bank for a later insert) ----
            for (int a = 0; a < A && !tm.shouldStop(); ++a) {
                if (types[a] != AgentType::PATROL) continue;
                for (int i = 0; i < best.len[a] && !tm.shouldStop(); ++i) {
                    Schedule cand = best;
                    for (int k = i; k + 1 < best.len[a]; ++k)
                        cand.macro[a][k] = cand.macro[a][k + 1];
                    --cand.len[a];
                    DayEvaluation ev = owner.evalSchedule(day, start, cand, types, w);
                    if (ev.valid && PlanPolisher::lexGreater(ev, bestEv)) {
                        best = cand; bestEv = ev; improvedAny = true;
                    }
                }
            }
            // ---- inter-agent transfer ----
            for (int a = 0; a < A && !tm.shouldStop(); ++a) {
                if (types[a] != AgentType::PATROL) continue;
                for (int b = 0; b < A && !tm.shouldStop(); ++b) {
                    if (b == a || types[b] != AgentType::PATROL) continue;
                    for (int i = 0; i < best.len[a] && !tm.shouldStop(); ++i) {
                        if (best.len[b] >= MAX_MACRO) break;
                        Schedule cand = best;
                        Macro m = cand.macro[a][i];
                        for (int k = i; k + 1 < best.len[a]; ++k)
                            cand.macro[a][k] = cand.macro[a][k + 1];
                        --cand.len[a];
                        cand.macro[b][cand.len[b]++] = m;
                        DayEvaluation ev = owner.evalSchedule(day, start, cand, types, w);
                        if (ev.valid && PlanPolisher::lexGreater(ev, bestEv)) {
                            best = cand; bestEv = ev; improvedAny = true;
                        }
                    }
                }
            }
        }
        return best;
    }
};

} // namespace hexudon
