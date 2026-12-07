// rest_main.cpp — Online runner: plays a match against the HEXUDON REST
// server driven by .env configuration. Reuses the offline solver pipeline.
//
// .env keys:
//   HEXUDON_API_BASE   e.g. https://hexudon.hairbui76.id.vn
//   HEXUDON_TOKEN      JWT bearer token (team login)
//   HEXUDON_GAME_ID    match id
//
// Flow per the server OpenAPI:
//   1. GET  /api/game/board          -> map, spots, fuelLimits, thresholds, days
//   2. run role assignment locally, POST /api/game/agent-types
//   3. loop: GET /api/game/day -> solve -> POST /api/game/actions, sleep until
//      the next day is live; stop when the match status says finished.
#include "solver/env_loader.hpp"
#include "solver/hex_rest_client.hpp"
#include "solver/mini_json.hpp"
#include "solver/solvers.hpp"
#include "solver/config.hpp"
#include "solver/simulator_bridge.hpp"
#include "core/traffic_predictor.hpp"
#include <atomic>
#include <algorithm>
#include <cstring>
#include <chrono>
#include <thread>
#include <cstdio>
#include <memory>

using namespace hexudon;

namespace {

struct BoardInfo {
    GameMap map;
    Config cfg;
    std::vector<int> daySteps;
    double daySeconds0 = 0; // first day duration (fallback polling rhythm)
    std::vector<double> daySeconds; // full per-day schedule (API-provided)
    double startsAt = 0;     // match start, epoch seconds (API-provided)
    double selectionTimeLimit = 0; // agent-selection window seconds
    int numDays = 0;
    bool isPractice = false;
};

// GET /api/game/board -> map config. Fills the CORE Config placeholders with
// the REAL server values (fuel limits, thresholds, numTeams).
bool fetchBoard(RestClient& api, const std::string& gameId, BoardInfo& bi) {
    HttpResponse r = api.get("/api/game/board?game_id=" + gameId);
    if (!r.ok2xx()) {
        fprintf(stderr, "[rest] board: HTTP %ld: %s\n", r.status, r.body.substr(0, 200).c_str());
        return false;
    }
    const std::string& b = r.body;
    GameMap& m = bi.map;
    m.H = (int)mj::num(b, "height");
    m.W = (int)mj::num(b, "width");
    if (m.H <= 0 || m.W <= 0) {
        fprintf(stderr, "[rest] board: missing height/width\n");
        return false;
    }
    m.N = m.H * m.W;
    m.terrain.assign(m.N, Terrain::PLAIN);
    // CONFIRMED live by probing: 0=Plain, 1=Road, 2=Mountain, 3=Pond.
    // (Moving onto terrain=2 cells is accepted; terrain=3 cells trigger
    //  "move onto a pond" — we previously had Pond/Mountain swapped.)
    auto rows = mj::intArray2D(b, "cells");
    for (int rr = 0; rr < (int)rows.size() && rr < m.H; ++rr)
        for (int cc = 0; cc < (int)rows[rr].size() && cc < m.W; ++cc) {
            int t = (int)rows[rr][cc];
            m.terrain[rr * m.W + cc] =
                (t == 1) ? Terrain::ROAD :
                (t == 3) ? Terrain::POND :
                (t == 2) ? Terrain::MOUNTAIN : Terrain::PLAIN;
        }
    // spots: [{brand,pos,stocks},...]
    m.spots.clear();
    for (const std::string& obj : mj::objectsInArray(b, "spots")) {
        Spot s;
        s.chain = (int)mj::num(obj, "brand", -1);
        s.cell  = (int)mj::num(obj, "pos", -1);
        s.maxStock = (int)mj::num(obj, "stocks", -1);
        if (s.cell >= 0 && s.chain >= 0) m.spots.push_back(s);
    }
    m.numChains = 0;
    for (auto& s : m.spots) m.numChains = std::max(m.numChains, s.chain + 1);
    // agent starts live in the TEAM-specific /api/game/config (field "agents").
    HttpResponse cr = api.get("/api/game/config?game_id=" + gameId);
    if (cr.ok2xx()) {
        auto v = mj::intArray(cr.body, "agents");
        for (long long x : v) m.agentStartCells.push_back((int)x);
    }
    if (m.agentStartCells.empty()) {
        // fallback: same-named fields on the board payload
        for (const char* key : {"agents", "agent_positions", "positions"}) {
            auto v = mj::intArray(b, key);
            if (!v.empty()) {
                for (long long x : v) m.agentStartCells.push_back((int)x);
                break;
            }
        }
    }
    // core Config placeholders replaced by REAL server values
    bi.cfg.F_max = (int)mj::num(b, "fuelLimits", mj::num(b, "fuel_limits", 50));
    bi.cfg.crowdedThreshold = (int)mj::num(b, "busyThreshold", mj::num(b, "busy_threshold", 10));
    bi.cfg.jammedThreshold = (int)mj::num(b, "jammedThreshold", mj::num(b, "jammed_threshold", 30));
    bi.cfg.numTeams = (int)mj::num(b, "players", 10);
    // day steps schedule
    bi.daySteps.clear();
    for (const char* key : {"daySteps", "day_steps", "steps"}) {
        auto v = mj::intArray(b, key);
        if (!v.empty()) { for (long long x : v) bi.daySteps.push_back((int)x); break; }
    }
    auto secs = mj::intArray(b, "daySeconds");
    if (!secs.empty()) bi.daySeconds0 = (double)secs[0];
    // full per-day duration schedule + match start (epoch seconds): lets the
    // client derive when the match ENDS (per-game time limit straight from
    // the API, nothing hardcoded). Also: selection window length.
    bi.daySeconds.assign(secs.begin(), secs.end());
    bi.startsAt = mj::fnum(b, "startsAt", 0.0);
    bi.selectionTimeLimit = mj::fnum(b, "agent_selection_time_limit", 0.0);
    bi.numDays = (int)bi.daySteps.size();
    bi.isPractice = b.find("\"is_practice\":true") != std::string::npos;
    return !m.agentStartCells.empty() && bi.numDays > 0;
}

// ---- Traffic forecaster from opponent replay (exploit #1) ----
// Opponent road-idle steps observed in the last finished day(s) are a strong
// prior for tomorrow: agents park where they ended today, and repeat routes.
// traffic[cell] = opponent idle steps on that road cell last completed day.
// The DayInfo the solver receives only carries TODAY's server state; the
// forecaster instead produces a speculative next-day overlay the caller may
// use to bias route choice AWAY from cells likely to become JAMMED tomorrow.
// ownAgents: our agent start cells (from /api/game/config) — used to identify
// our own team in the replay by position match, replacing the old hardcoded
// team-id "82" which would silently break on any server/team change.
std::vector<int> forecastOpponentRoadIdle(RestClient& api, const std::string& gameId,
                                          const GameMap& m,
                                          const std::vector<int>& ownAgents,
                                          std::vector<std::vector<int>>* perTeamStops = nullptr) {
    std::vector<int> idle(m.N, 0);
    HttpResponse r = api.get("/api/game/replay?game_id=" + gameId);
    if (!r.ok2xx() || m.N <= 0) return idle;
    const std::string& s = r.body;
    // "days":[...] — iterate teams of the LAST day entry only.
    size_t dp;
    if (!mj::findKey(s, "days", dp)) return idle;
    std::string daysArr = mj::arrayAt(s, "days");
    // find last day object: scan top-level objects inside days array
    std::string lastDay;
    {
        size_t i = 0;
        while (i < daysArr.size()) {
            size_t o = daysArr.find('{', i);
            if (o == std::string::npos) break;
            size_t depth = 0, j = o;
            for (; j < daysArr.size(); ++j) {
                if (daysArr[j] == '{') ++depth;
                else if (daysArr[j] == '}') { --depth; if (depth == 0) break; }
            }
            if (j >= daysArr.size()) break;
            lastDay = daysArr.substr(o, j - o + 1);
            i = j + 1;
        }
    }
    if (lastDay.empty()) return idle;
    // teams: [ {team_id, frames: [ {step, agents:[{cell,...}] } ] } ]
    for (const std::string& team : mj::objectsInArray(lastDay, "teams")) {
        std::string tid = mj::str(team, "team_id");
        // identify ourselves: decode the JWT id claim from HEXUDON_TOKEN
        // (payload {"id":N} == our team id, e.g. 82 "CTU 2" — verified live
        // vs /api/game/state team key), explicit env override as escape hatch,
        // else positional match of the frame-0 agent cells vs OUR start cells.
        std::string tidSelf;
        {
            const char* tok = std::getenv("HEXUDON_TOKEN");
            if (!tok) tidSelf = Env::instance().get("HEXUDON_TEAM_ID");
            if (tok && tidSelf.empty()) {
                // JWT: header.payload.signature — base64url-decode payload,
                // pull "id":N. No crypto check needed (we merely label our
                // own team; the server validated the token already).
                const char* dot1 = strchr(tok, '.');
                if (dot1 && dot1 > tok) {
                    const char* dot2 = strchr(dot1 + 1, '.');
                    size_t plen = dot2 ? (size_t)(dot2 - dot1 - 1) : strlen(dot1 + 1);
                    std::string pl(dot1 + 1, plen);
                    // map urlsafe alphabet -> std base64, pad
                    for (char& ch : pl) {
                        if (ch == '-') ch = '+';
                        else if (ch == '_') ch = '/';
                    }
                    pl += std::string((4 - pl.size() % 4) % 4, '=');
                    static const char TBL[] =
                        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
                    auto b6 = [&](char ch) -> int {
                        const char* q = strchr(TBL, ch);
                        return q ? (int)(q - TBL) : -1;
                    };
                    std::string decoded;
                    int acc = 0, bits = 0;
                    for (char ch : pl) {
                        int v = b6(ch);
                        if (v < 0) break;
                        acc = (acc << 6) | v; bits += 6;
                        if (bits >= 8) { bits -= 8; decoded.push_back((char)((acc >> bits) & 0xFF)); }
                    }
                    size_t ip = decoded.find("\"id\"");
                    if (ip != std::string::npos) {
                        size_t cs = decoded.find(':', ip + 4);
                        if (cs != std::string::npos) tidSelf = decoded.substr(cs + 1, 10).substr(0, decoded.substr(cs + 1).find_first_not_of("0123456789"));
                    }
                }
            }
        }
        const char* envTid = tidSelf.empty() ? nullptr : tidSelf.c_str();
        bool isOwn = envTid && tid == envTid;
        if (!isOwn) {
            auto frames = mj::objectsInArray(team, "frames");
            if (!frames.empty()) {
                std::vector<int> f0;
                for (const std::string& ag : mj::objectsInArray(frames[0], "agents"))
                    f0.push_back((int)mj::num(ag, "cell", -1));
                if (f0.size() == ownAgents.size()) {
                    int matched = 0;
                    for (int c : f0) {
                        for (int oc : ownAgents) if (c == oc) { ++matched; break; }
                    }
                    isOwn = (matched == (int)ownAgents.size());
                }
            }
        }
        if (isOwn) continue; // our own team — skip, we already account for ourselves
        if (getenv("FORECAST_DEBUG"))
            fprintf(stderr, "[fc-dbg] team %s counted as OPPONENT (env_tid=%s)\n",
                    tid.c_str(), envTid ? envTid : "(unset)");
        if (perTeamStops) perTeamStops->emplace_back(m.N, 0);
        for (const std::string& frame : mj::objectsInArray(team, "frames")) {
            for (const std::string& ag : mj::objectsInArray(frame, "agents")) {
                int cell = (int)mj::num(ag, "cell", -1);
                if (cell >= 0 && cell < m.N && m.terrain[cell] == Terrain::ROAD) {
                    idle[cell] += 1; // one frame = one step stationary on a road cell
                    if (perTeamStops) (*perTeamStops)[perTeamStops->size() - 1][cell] += 1;
                }
            }
        }
    }
    return idle;
}

} // namespace

#include <sys/stat.h>
#include <cstdarg>

namespace {
void mkdirIfNeeded(const char* p) {
#ifdef _WIN32
    _mkdir(p);   // MSVC/MinGW: 1-arg mkdir
#else
    ::mkdir(p, 0755);
#endif
}
// DPRP rollout-oracle context (research #3): park-stage rollout scoring of
// tomorrow via RoleAssigner::greedyRollout — chain count of the rolled-out
// macro schedule. Namespace-scope so the captureless function pointer and
// its static storage have linkage.
struct DPRPCtx {
    RoleAssigner<CoreSimulator>* ra;
    const GameMap* m;
};
} // namespace

int main() {
    // Main thread's default state = LIGHT (REST poll loop, HTTP waits,
    // telemetry): let the scheduler run it on E-cores whenever the
    // solver workers occupy the P-cores. Solver bursts re-tag this
    // thread Heavy via qoi::tag_this_thread at their boundaries.
    qoi::tag_this_thread(qoi::Workload::Light);
    const Env& env = Env::instance();
    std::string base = env.get("HEXUDON_API_BASE", "https://hexudon.hairbui76.id.vn");
    std::string token = env.get("HEXUDON_TOKEN");
    std::string gameId = env.get("HEXUDON_GAME_ID");
    if (token.empty() || gameId.empty()) {
        fprintf(stderr, "Missing HEXUDON_TOKEN / HEXUDON_GAME_ID (set in .env or environment)\n");
        return 1;
    }
    // Token sanity: the curl command line single-quotes the token — a quote
    // in it breaks the shell string entirely (phantom HTTP 0 forever).
    if (token.find('\'') != std::string::npos || gameId.find('\'') != std::string::npos) {
        fprintf(stderr, "[rest] token/game_id contains a single quote — refusing to run\n");
        return 1;
    }
    RestClient api(base, token);

    // ---- per-game append-only event log (post-mortem instrument) ----
    // Everything important (submits, resets, gates, verdicts) is mirrored here
    // with wall-clock timestamps; survives a crash, feeds post-match analysis.
    std::string logPath = "logs/game_" + gameId + "_" +
                          std::to_string(time(nullptr)) + ".log";
    FILE* glog = [&]() -> FILE* {
        mkdirIfNeeded("logs");
        FILE* f = fopen(logPath.c_str(), "a");
        return f;
    }();
    auto logf = [&](const char* fmt, ...) {
        if (!glog) return;
        va_list ap; va_start(ap, fmt);
        fprintf(glog, "[%lld] ", (long long)time(nullptr));
        vfprintf(glog, fmt, ap);
        fputc('\n', glog);
        fflush(glog);
        va_end(ap);
    };
    logf("boot api=%s game=%s", base.c_str(), gameId.c_str());
    // auth sentinel: turned off on the first 401 so we only spam once and the
    // operator gets ONE unmistakable, actionable line instead of a 5s spin.
    bool authWarned = false;

    // wall-clock cap in SECONDS; 0 = unlimited (play to the end)
    std::atomic<long long> timeLimitSec{0};
    // per-day DEADLINE schedule (epoch seconds), straight from the API:
    // dayBound[d] = moment day d's window closes. The client refuses to
    // START solving a day whose window is already gone and skips ahead.
    std::vector<double> dayBound;
    TrafficPredictor trafficPred; // init'd below once the board is loaded

    BoardInfo bi;
    // startup retries: a single transient failure used to ABORT the whole
    // match before it began. Try harder while the match clock is young.
    bool boardOk = false;
    for (int attempt = 1; attempt <= 5 && !boardOk; ++attempt) {
        if (fetchBoard(api, gameId, bi)) { boardOk = true; break; }
        fprintf(stderr, "[rest] board fetch failed (try %d/5) — retry in 5s\n", attempt);
        if (attempt < 5) std::this_thread::sleep_for(std::chrono::seconds(5));
    }
    if (!boardOk) {
        fprintf(stderr, "[rest] could not load board — aborting\n");
        logf("board fetch failed 5x — abort");
        return 1;
    }
    logf("board loaded: %dx%d %zu spots %d days", bi.map.H, bi.map.W,
         bi.map.spots.size(), bi.numDays);
    // traffic predictor init: real thresholds/team-count from the board
    trafficPred.init(bi.map.N, bi.cfg.numTeams,
                     bi.cfg.crowdedThreshold, bi.cfg.jammedThreshold);
    printf("[rest] board: %dx%d, %zu spots, %d chains, %d days, F_max=%d, agents=%zu\n",
           bi.map.H, bi.map.W, bi.map.spots.size(), bi.map.numChains,
           bi.numDays, bi.cfg.F_max, bi.map.agentStartCells.size());

    // ---- per-game wall-clock limit, derived FROM THE API (nothing hardcoded):
    // match end = startsAt + selection window + sum(daySeconds). The client
    // exits cleanly a bit after that even if the server still says running
    // (practice boards lack startsAt -> falls back to playing to the end).
    double matchEndEpoch = 0;
    // NOTE: practice boards carry a STALE startsAt (the match clock isn't
    // reset with practice/reset — self-paced), so applying the window there
    // made the client exit instantly ("already elapsed"). Live boards only.
    if (bi.startsAt > 0 && !bi.daySeconds.empty() && !bi.isPractice) {
        // build the per-day deadline schedule from the API clock
        double cursor = bi.startsAt + bi.selectionTimeLimit;
        dayBound.resize(bi.numDays);
        for (int d = 0; d < bi.numDays && d < (int)bi.daySeconds.size(); ++d) {
            cursor += bi.daySeconds[d];
            dayBound[d] = cursor;
        }
        double tot = bi.selectionTimeLimit;
        for (double s : bi.daySeconds) tot += s;
        matchEndEpoch = bi.startsAt + tot;
        long long remain = (long long)(matchEndEpoch - time(nullptr)) + 5;
        printf("[rest] match window: ends in %llds (API-derived)\n", remain);
        if (remain < 0) remain = 0;
        // optional override: shrink ONLY (never extend beyond the real match)
        long long cap = remain;
        if (const char* tl = std::getenv("HEXUDON_TIME_LIMIT")) {
            if (atoll(tl) > 0 && atoll(tl) < cap) cap = atoll(tl);
        }
        if (cap < 3) { // match already over; bail after one poll cycle
            printf("[rest] API-derived match window already elapsed — exiting\n");
            return 0;
        }
        timeLimitSec.store(cap);
    } else if (const char* tl = std::getenv("HEXUDON_TIME_LIMIT")) {
        if (atoll(tl) > 0) timeLimitSec.store(atoll(tl));
    }
    auto t0 = std::chrono::steady_clock::now();
    auto limitHit = [&]() {
        auto lim = timeLimitSec.load();
        if (lim <= 0) return false;
        auto el = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::steady_clock::now() - t0).count();
        if (el >= lim) {
            printf("[rest] time limit (%llds) reached (elapsed %llds) — exiting\n",
                   lim, (long long)el);
            return true;
        }
        return false;
    };

    int preSelectedK = -1; // set when the fast POST succeeded
    // ---- FAST agent-type submission (startup-race fix, live lesson
    // 2026-11-08 game 1addebd7: 48-team game's selection window closes while
    // APSP/via-table/role-assignment boot was still running; agent-types POST
    // then hit HTTP 400 "closed" -> missed_selection + roles locked to
    // defaults for the whole match). We now claim types IMMEDIATELY after
    // the board loads using the cheap total-demand heuristic; the refined
    // assignTwoDay result may still PATCH the types later if the window is
    // still open (second POST), but we never miss the window itself.
    {
        int Apre = (int)bi.map.agentStartCells.size();
        long long totalSteps = 0;
        for (int s : bi.daySteps) totalSteps += s;
        // demand model: ~1.5 fuel/step averaged over plain/road, patrol count K
        // K-floor (chain coverage): each patrol reliably sustains ~4.5 fresh
        // chains/day across tested formats (day1/day2 本選 sweeps); fewer
        // patrols than ceil(chains/4.5) forfeit full-type coverage or rely
        // on cross-day retry.
        // Empirical K table (Fmax-correct day-2 sweeps, lex-best): A4->3,
        // A5->4, A7->4 (K=5 loses 6 daily on FINAL — 3 refuelers beat 2 when
        // fleets grow: more redundant rendezvous coverage).
        int Kcov = Apre - (Apre + 4) / 5;
        // A6 sweep (melee seed777 000/002/006/045): K5 >= K4 on 4/5 boards —
        // default to 5.
        if (Apre == 6) Kcov = 5;
        // A7: K=5 wins at moderate fuel (FINAL +5 daily, gen lf_02/lf_11 +26
        // to +48 portions) but loses when razor-tight (lf_01 F=47: -3 daily
        // at K=5 — extra refueler buys rendezvous redundancy). Boundary:
        // demand/patrol > 2.5 tanks -> stay 4, else 5.
        if (Apre >= 6) Kcov = std::min(Kcov, 5);
        // near-zero-refuel: whole-match demand per patrol at K=A-1 fits in
        // one tank -> all-but-one patrol. A7-rich sweep: 037 K6 431 vs K5
        // 381, 021 K6 343 vs 298 portions; tight-A6 045 shows K6 catastrophic
        // (95 vs 160) — the one-tank guard excludes exactly those.
        if (Apre >= 6
            && (long long)totalSteps * 3 / 2 / std::max(1, Apre - 1)
                   <= (long long)bi.cfg.F_max)
            Kcov = Apre - 1;
        if (Apre >= 6 && (long long)totalSteps * 3 / 2 / std::max(1, Kcov)
                          > (long long)bi.cfg.F_max * 5 / 2)
            Kcov = std::min(Kcov, 4);
        int Kfuel = (int)(((long long)totalSteps * 3 / 2)
                          / std::max((long long)1, (long long)bi.cfg.F_max * 8 / 10));
        Kfuel = std::min(Kfuel, Apre);
        // Fuel-rich boards: the Kfuel floor of 1 shrank K below the coverage
        // optimum (h2h gen_000 F=771: K=1 chosen while asahikawa ran K=2 and
        // roughly doubled servings). When one patrol's whole-match demand
        // fits one tank, refuelers are dead weight — trust the coverage split.
        long long perPatrolDemand = totalSteps * 3 / 2 / std::max(1, Kcov);
        if (perPatrolDemand <= (long long)bi.cfg.F_max) Kfuel = Kcov;
        int Kpre = std::min(Kcov >= 1 ? Kcov : Apre, std::max(1, Kfuel));
        if (Apre >= 2) Kpre = std::min(Kpre, Apre - 1); // always keep >=1 refueler
        if (Kpre < 1) Kpre = std::max(1, Apre - 1);
        std::string bodyPre = "{\"game_id\":\"" + gameId + "\",\"types\":[";
        for (int a = 0; a < Apre; ++a)
            bodyPre += std::to_string(a < Kpre ? 0 : 1) + (a + 1 < Apre ? "," : "");
        bodyPre += "]}";
        HttpResponse rPre = api.post("/api/game/agent-types", bodyPre);
        printf("[rest] pre-boot agent-types: HTTP %ld %s (K=%d)\n",
               rPre.status, rPre.body.substr(0, 120).c_str(), Kpre);
        if (rPre.ok2xx()
            || (rPre.body.find("\"ok\"") != std::string::npos
                && rPre.body.find("\"ok\":false") == std::string::npos)) preSelectedK = Kpre;
    }

    RuleVariant rules;
    SolverConfig scfg; {
        std::ifstream f("config.json");
        if (f) { std::stringstream ss; ss << f.rdbuf(); scfg = loadSolverConfig(ss.str()); }
        // env override for PRACTICE runs: the server accepts only ONE
        // submission per day there, so a short solve+single-submit beats the
        // competition-grade improve pipeline. Live behavior untouched
        // unless the env var is explicitly set.
        if (const char* db = std::getenv("HEX_DAILY_BUDGET_MS")) {
            if (atoll(db) > 0) {
                scfg.dailyBudgetMs = atoll(db);
                printf("[rest] HEX_DAILY_BUDGET_MS=%lld override\n",
                       (long long)scfg.dailyBudgetMs);
            }
        }
        // DAY_SECONDS_SCALING (2026-12-07, V3 config table port): the new
        // format's per-mode day lengths vary 30-120s (easy 30, medium/hard
        // 45, V3 medium 60, V3 hard 60, very_hard 45) while the legacy
        // budget was tuned for 30s practice days. Scale the solve budget
        // proportionally to the board's OWN median day length so longer
        // clocks aren't wasted (60s day => ~68s solve: 2s submit-pad plus
        // proportional compute) and shorter clocks stay safe. Env
        // DAY_SCALE_BUDGET=0 disables (bit-identical legacy); practice
        // boards (single-submit) keep the explicit env override above.
        if (bi.daySeconds.size() > 0
            && !(getenv("DAY_SCALE_BUDGET")
                 && atoi(getenv("DAY_SCALE_BUDGET")) == 0)) {
            double med = 0;
            std::vector<double> sorted(bi.daySeconds);
            std::sort(sorted.begin(), sorted.end());
            med = sorted[sorted.size() / 2];
            const double LEGACY_REF_S = 30.0;   // budget 40s tuned on this
            double ratio = med / LEGACY_REF_S;
            long long scaled = (long long)(scfg.dailyBudgetMs * ratio);
            if (scaled != scfg.dailyBudgetMs) {
                printf("[rest] day-length budget scaling: median day %.0fs "
                       "(ref 30s) -> budget %lldms (was %lldms)\n",
                       med, scaled, (long long)scfg.dailyBudgetMs);
                scfg.dailyBudgetMs = scaled;
            }
        }
    }
    rules.layout = scfg.offsetType;
    HexGrid grid(bi.map, rules.layout);
    static ApspTables apBoot;
    {
        DayInfo clearDay;
        clearDay.roadState.assign(bi.map.N, RoadState::CLEAR);
        std::vector<int> dests;
        for (auto& s : bi.map.spots) dests.push_back(s.cell);
        for (int c : bi.map.agentStartCells) dests.push_back(c);
        std::sort(dests.begin(), dests.end());
        dests.erase(std::unique(dests.begin(), dests.end()), dests.end());
        apBoot.computeDestinations(grid, clearDay, dests);
    }

    // ---- Pass-through via-table (research upgrade) ----
    // For every ordered spot pair, count OTHER spots lying on the deterministic
    // hop-chain shortest path. Cheap (<= NS^2 * pathlen). Fed to the solvers so
    // greedy favours routes that graze free spots (server harvests on
    // move-through, no stop needed).
    std::vector<int8_t> viaTbl;
    int viaNS = (int)bi.map.spots.size();
    {
        const auto& spots = bi.map.spots;
        viaTbl.assign((size_t)viaNS * 64, 0);
        if (viaNS <= 64) {
            auto spotAt = [&](int cell) {
                for (int i = 0; i < viaNS; ++i) if (spots[i].cell == cell) return i;
                return -1;
            };
            for (int i = 0; i < viaNS; ++i) {
                for (int j = 0; j < viaNS; ++j) {
                    if (i == j) continue;
                    int u = spots[i].cell, v = spots[j].cell;
                    if (apBoot.steps(u, v) < 0) continue;
                    int cnt = 0;
                    while (u != v) {
                        int h = apBoot.hop(u, v);
                        if (h < 0) break;
                        u = h;
                        if (u == v) break;
                        int k = spotAt(u);
                        if (k >= 0 && k != i && k != j) ++cnt;
                    }
                    viaTbl[(size_t)i * 64 + j] = (int8_t)std::min(cnt, 100);
                }
            }
        }
    }
    // REGRET-2 spot-pair distance table (greedy continuation term)
    std::vector<int16_t> regretTbl;
    {
        const auto& spots = bi.map.spots;
        if (viaNS <= 64) {
            regretTbl.assign((size_t)viaNS * 64, -1);
            for (int i = 0; i < viaNS; ++i)
                for (int j = 0; j < viaNS; ++j)
                    if (i != j)
                        regretTbl[(size_t)i * 64 + j] =
                            (int16_t)apBoot.steps(spots[i].cell, spots[j].cell);
        }
    }

    int A = (int)bi.map.agentStartCells.size();
    const char* actionsEp = bi.isPractice ? "/api/game/practice/actions"
                                          : "/api/game/actions";
    std::vector<AgentState> states(A);
    for (int a = 0; a < A; ++a)
        states[a] = {bi.map.agentStartCells[a], bi.cfg.F_max, AgentType::PATROL};

    // role assignment on the boot (CLEAR) day-1 model
    std::array<AgentType, MAX_AGENTS> types{};
    {
        DayInfo d1; d1.steps = bi.daySteps.empty() ? 100 : bi.daySteps[0];
        d1.roadState.assign(bi.map.N, RoadState::CLEAR);
        TimeManager tm;
        tm.start(std::chrono::milliseconds(scfg.roleAssignmentLimitMs));
        RoleAssigner<CoreSimulator> ra(bi.map, grid, rules, bi.cfg, apBoot);
        // fuel-aware 2-day chained assignment: refuelers pay off from day 2+
        // when overnight fuel does NOT reset (official format F_max=40 etc.)
        // Without fuelPenalty the eval sees only today's portions and picks
        // K=A (all-patrol) — which starves from day 3 on F_max=40 maps.
        ra.setFuelPenalty(scfg.fuelPenalty);
        DayInfo d2; d2.steps = bi.daySteps.size() > 1 ? bi.daySteps[1] : d1.steps;
        d2.roadState.assign(bi.map.N, RoadState::CLEAR);
        int K = ra.assignTwoDay(states, d1, d2, types, scfg.tuning(), scfg.energyWeights(), tm);
        // HEX_K_OVERRIDE (2026-12-05, L2 kinds lever): per-board kinds sweep —
        // 2-tanker was only ever tested on bab (neutral); ff3/b501 may want
        // K=3 (more pump redundancy on tanker-saturated boards). =N forces
        // exactly N patrols (rest tankers), applied AFTER the assigner + the
        // short-fuel heuristic so the sweep observes the true engine response.
        // Default: absent = legacy behavior bit-identical.
        {
            const char* e = getenv("HEX_K_OVERRIDE");
            if (e && *e) {
                int ko = atoi(e);
                if (ko > 0 && ko <= A) {
                    K = ko;
                    RoleAssigner<CoreSimulator>::fillTypes(types, A, K);
                    printf("[rest] HEX_K_OVERRIDE=%d forced kinds\n", ko);
                }
            }
        }
        // Short-fuel heuristic v2: decide by TOTAL MATCH DEMAND, not a bare
        // F_max cutoff. Non-resetting fuel means each patrol must cover its
        // share of ~1.5 fuel/step (plain 1, road 2) for the WHOLE match from
        // one tank unless refueled. Observed live (game 1addebd7): F_max=161,
        // ~1300 total steps -> all-patrol starved from day 2 (5 srv/day).
        {
            long long totalSteps = 0;
            for (int s : bi.daySteps) totalSteps += s;
            long long demandPerPatrol = (totalSteps * 3 / 2) / std::max(1, K);
            if (K >= A && demandPerPatrol > (long long)bi.cfg.F_max) {
                K = A - 1;
                RoleAssigner<CoreSimulator>::fillTypes(types, A, K);
                printf("[rest] short-fuel override v2: totalSteps=%lld demand/patrol=%lld > F_max=%d -> K=%d\n",
                       totalSteps, demandPerPatrol, bi.cfg.F_max, K);
            }
        }
        printf("[rest] role assignment: %d patrol, %d refuel\n", K, A - K);
        // R1-#3 (proton37 port): P37 runs EXACTLY ONE refueler (2 only for
        // >=9 agents) after measuring that a spare tanker forfeits a whole
        // patrol's worth of servings. On fuel-rich boards our empirical
        // table can still pick 2+ refuelers; ONE_REFUELER=1 caps K at
        // A-1 ONLY when per-patrol demand comfortably fits the fuel budget
        // (tight-F boards keep rendezvous redundancy).
        if (getenv("ONE_REFUELER") && atoi(getenv("ONE_REFUELER")) == 1
            && A >= 3 && K < A - 1) {
            long long totalSteps = 0;
            for (int s : bi.daySteps) totalSteps += s;
            long long demandPerPatrol =
                (totalSteps * 3 / 2) / std::max(1, A - 1);
            if (demandPerPatrol <= (long long)bi.cfg.F_max) {
                K = A - 1;
                RoleAssigner<CoreSimulator>::fillTypes(types, A, K);
                printf("[rest] ONE_REFUELER: demand/patrol=%lld <= F_max=%d -> K=%d\n",
                       demandPerPatrol, bi.cfg.F_max, K);
            } else {
                printf("[rest] ONE_REFUELER: skipped (demand/patrol=%lld > F_max=%d)\n",
                       demandPerPatrol, bi.cfg.F_max);
            }
        }
        // refine-POST: only if the refined K differs from what we already
        // claimed pre-boot AND the window may still be open (400 harmless).
        if (K != preSelectedK) {
            std::string body = "{\"game_id\":\"" + gameId + "\",\"types\":[";
            for (int a = 0; a < A; ++a) body += std::to_string((int)(types[a] == AgentType::PATROL ? 0 : 1)) + (a + 1 < A ? "," : "");
            body += "]}";
            HttpResponse r = api.post("/api/game/agent-types", body);
            printf("[rest] agent-types refine: HTTP %ld %s\n", r.status, r.body.substr(0, 120).c_str());
            if (r.ok2xx() || r.body.find("\"ok\"") != std::string::npos) {
                preSelectedK = K;
            } else if (preSelectedK >= 0) {
                // window closed with the OLD selection: server keeps pre-K —
                // our solver model must MATCH the server truth, not the wish.
                K = preSelectedK;
                RoleAssigner<CoreSimulator>::fillTypes(types, A, K);
                printf("[rest] agent-types refine rejected — falling back to server-locked K=%d\n", K);
            }
        } else {
            printf("[rest] agent-types: kept pre-boot selection (K=%d)\n", K);
        }
        // sync the SOLVER model with whatever the SERVER actually locked in
        for (int a = 0; a < A; ++a) states[a].type = types[a];
    }

    // main day loop: poll /day until each day is open, solve, submit, advance
    EnergyWeights wBase = scfg.energyWeights();
    wBase.roadBusyThreshold = bi.cfg.crowdedThreshold; // real server busy threshold
    // end-game daily-chain targeting: swept on the 5 live H2H boards (Nov-20,
    // see sweep_results.csv eg-* rows): wdaily 400k->800k lifted mean daily
    // 295.8->302.6 (+7, beyond the +-15 run-noise on single boards... margin
    // consolidated across all 5) and servings 346->377 with worst-map up too
    // (289->296). 1.2M regressed; bias 2.0 ~ tie with 1.5 on daily, keep 1.5
    // for uniqueness safety on RV maps (aggressive variants lost unique types
    // historically).
    int egDays = getenv("ENDGAME_DAYS") ? atoi(getenv("ENDGAME_DAYS")) : 2;
    long long egWDaily = getenv("ENDGAME_W_DAILY") ? atoll(getenv("ENDGAME_W_DAILY")) : 800000;
    double egBias = getenv("ENDGAME_BIAS") ? atof(getenv("ENDGAME_BIAS")) : 1.5;
    EnergyWeights w = wBase;
    int dayDone = 0;
    int submittedDay = -1;
    static bool pendingReset = false; // server reset match: clear cached state
    // proton37-port: fuel endgame decay. Mid-match, unconsumed fuel is an
    // asset for tomorrow (fastEval penalizes deficits at scfg.fuelPenalty).
    // Near the end there IS no tomorrow: decay the penalty linearly to 0
    // over the final egDays days so the tail trades fuel for portions.
    // Env FUEL_DECAY_OFF disables for A/B.
    bool fuelDecayOn = egDays > 0 && !getenv("FUEL_DECAY_OFF");
    static std::bitset<1024> matchMask;
    static std::vector<AgentState> prevDayStart;
    static DayPlan prevDayPlan;
    static std::vector<int> ownYesterdayStops; // SELF-STOP-AWARE fix #4:
    // our own committed stops of the LAST ACCEPTED day's plan (SimResult.
    // stops). The traffic window for tomorrow's road state = pooled stops of
    // ALL teams over 2 days — ours included. Passing zeros here (the old
    // bug) meant the predictor never saw our own contribution: we jammed
    // ourselves and the EOD park never learned it.
    // research #6: Park-then-Re-SA warm-start — end-of-day short SA on
    // tomorrow's schedule from the parked end-states; next morning it
    // competes with the greedy anchor. Gated PARK_RESA=1 (A/B 8-6-1,
    // wash — default off).
    static std::optional<Schedule> resaWarm;
    while (dayDone < bi.numDays) {
        if (limitHit()) return 0;
        // current-day info (409 while in agent-selection window -> wait)
        HttpResponse r = api.get("/api/game/day?game_id=" + gameId);
        if (r.status == 409) {
            HttpResponse st = api.get("/api/game/state?game_id=" + gameId);
            std::string stat = mj::str(st.body, "status");
            if (stat == "finished") { printf("[rest] server reports match finished\n"); break; }
            long long sd = mj::num(st.body, "day", -1);
            double selIn = mj::fnum(st.body, "selection_opens_in", -1);
            double selDl = mj::fnum(st.body, "selection_deadline_in", -1);
            printf("[rest] waiting for day to open (state.day=%lld sel_opens_in=%.1f dl=%.1f)\n",
                   sd, selIn, selDl);
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            continue;
        }
        if (!r.ok2xx()) {
            if (r.status == 401 && !authWarned) {
                authWarned = true; // one loud line, not a 5s-spin wall of spam
                fprintf(stderr,
                    "\n[rest] !!! HTTP 401 UNAUTHORIZED — token rejected/expired.\n"
                    "    Refresh HEXUDON_TOKEN in .env (hot-reload attempt below) or get a new JWT.\n\n");
                logf("auth 401 on /day — token expired?");
                // hot-reload: operator can paste the fresh JWT into .env; we
                // re-read it once per 401 episode. If it changed, swap in.
                Env::mutableInstance().reload();
                std::string fresh = Env::instance().get("HEXUDON_TOKEN");
                if (fresh != token && !fresh.empty()) {
                    token = fresh;
                    api = RestClient(base, token);
                    authWarned = false;
                    printf("[rest] token HOT-RELOADED from .env\n");
                    logf("token hot-reloaded");
                }
            }
            fprintf(stderr, "[rest] day info: HTTP %ld — retry in 5s\n", r.status);
            std::this_thread::sleep_for(std::chrono::seconds(5));
            continue;
        }
        if (r.status == 401) authWarned = false; // recovered: re-arm the warning
        const std::string& d = r.body;
        long long serverDay = mj::num(d, "day", -1);
        if (serverDay < 0) {
            // day not open on this endpoint either
            std::this_thread::sleep_for(std::chrono::seconds(2));
            continue;
        }
        // server can serve a terminal "day":numDays once the match ends (or
        // past-the-end day index) — that day has no steps to fill and used to
        // produce an EMPTY plan that got 422'd. Ignore anything out of range.
        if ((int)serverDay >= bi.numDays) {
            printf("[rest] day %lld out of range (%d days) — treating as finished\n",
                   serverDay, bi.numDays);
            break;
        }
        if ((int)serverDay == submittedDay) {
            // Reset sentinel: the server day should only equal submittedDay
            // right after a successful submit — a LONG dwell here (or the
            // server's days_submitted reset) means the match was RESET to an
            // earlier day. Check once per dwell to stay cheap.
            static int dwell = 0;
            if (++dwell >= 15) { // ~30s dwelling on the same submitted day
                dwell = 0;
                HttpResponse st = api.get("/api/game/state?game_id=" + gameId);
                long long sub = st.ok2xx() ? mj::num(st.body, "days_submitted", -2) : -2;
                if (sub >= 0 && (int)sub < submittedDay) pendingReset = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2000));
            if (pendingReset) {
                printf("[rest] RESET DETECTED: server back at day %lld (submitted=%d)"
                       " — clearing per-match state and resyncing\n",
                       serverDay, submittedDay);
                logf("RESET (dwell path): server day %lld < submitted %d",
                     serverDay, submittedDay);
                submittedDay = -1;
                matchMask.reset();
                prevDayStart.clear();
                prevDayPlan = DayPlan{};
                pendingReset = false;
                continue; // re-fetch the (fresh) day from scratch
            }
            continue;
        }
        // The server went BACKWARDS to a day we haven't skipped: a reset
        // landed us on a lower day than submittedDay — wipe cached state.
        if (submittedDay >= 0 && (int)serverDay < submittedDay) {
            printf("[rest] RESET DETECTED: server day %lld < submitted %d"
                   " — clearing per-match state\n", serverDay, submittedDay);
            submittedDay = -1;
            matchMask.reset();
            prevDayStart.clear();
            prevDayPlan = DayPlan{};
        }
        dayDone = (int)serverDay;
        // Per-day deadline, two sources merged (earliest wins):
        //   1) precomputed dayBound[] (API startsAt schedule — sometimes absent)
        //   2) the /day payload's own "endsAt" countdown epoch (realtime,
        //      authoritative when daySeconds/startsAt are missing — live game
        //      d7471f1d served none and the SA pipeline overran 30s windows,
        //      losing days 0/1/3 to "already at day N+1" skips).
        double dayDeadline = (dayDone < (int)dayBound.size()) ? dayBound[dayDone] : 0;
        {
            double endsAt = mj::fnum(d, "endsAt", -1);
            if (endsAt > 0) {
                // live servers: epoch seconds; some venues send a COUNTDOWN
                // (seconds left) — heuristically anything under ~1e6 is a
                // countdown, epochs are ~1.7e9+
                double dl = (endsAt > 1e6) ? endsAt : endsAt + time(nullptr);
                // STALE schedule guard: a practice reset leaves the /day
                // payload carrying the ORIGINAL live epoch (hours in the
                // past). Honoring it skipped every day forever ("window
                // already closed (14732s overdue)"). Only a deadline that
                // is still in the future (or barely past) is trustworthy.
                if (dl > time(nullptr) - 60
                    && (dayDeadline <= 0 || dl < dayDeadline))
                    dayDeadline = dl;
            }
        }
        double slackSec = dayDeadline > 0 ? dayDeadline - time(nullptr) : 1e9;
        if (slackSec <= 1.0) {
            printf("[rest] day %d window already closed (%.0fs overdue) — skipping\n",
                   dayDone, -slackSec);
            submittedDay = dayDone; // don't retry this day; wait for the next
            continue;
        }
        printf("[rest] processing day %d (%.0fs left in window)\n", dayDone, slackSec);
        // per-day end-game profile: recompute weights for this day phase
        {
            int daysLeft = bi.numDays - (dayDone + 1);
            bool endgame = egDays > 0 && daysLeft < egDays;
            // Criterion-2 early lock: once ~all chains have been collected
            // at least once this MATCH (criterion 1 saturated), every further
            // chain visit is worth exactly criterion-2 value per day — no
            // novelty premium remains. Boost wDailyChain from THAT day on,
            // not just the final egDays window (debate consensus Nov-20: the
            // 2-day cliff was a top-3 cause of the proton37 dailyTypes gap).
             // midDaily=true resumes the SAME profile as the endgame days.
             // MID_DAILY_EARLY (2026-12-05, W1 short-day lever): W1 bench saw
             // mid-match daily boost worth +28 total daily types on d747
             // (307 vs 279) when applied from day 1; the >=90% gate delays it
             // on boards that unlock C1 slowly (short days unlock later).
             // =1 lowers the lock threshold to >=70%. Default OFF preserves
             // the promoted 90% behavior bit-identically.
             static const int mdEarlyPct = []() {
                 const char* e = getenv("MID_DAILY_EARLY");
                 return e ? std::max(51, std::min(90, atoi(e))) : 90;
             }();
             bool midDaily = !endgame && egWDaily > 0
                             && (int)matchMask.count() * 100
                                    >= bi.map.numChains * mdEarlyPct; // lock gate
            w = wBase;
            if (endgame || midDaily) {
                if (egWDaily > 0) w.wDailyChain = egWDaily;
                if (midDaily && !endgame)
                    printf("[rest] day %d: C1 locked (%d/%d chains) — mid-match daily boost\n",
                           dayDone + 1, (int)matchMask.count(), bi.map.numChains);
                if (endgame)
                    printf("[rest] ENDGAME day %d/%d: wDailyChain=%lld bias=%.1f\n",
                           dayDone + 1, bi.numDays, w.wDailyChain, egBias);
            }
        }
         // exploit #1: opponent road-idle forecaster (replay of finished days).
         // DEFERRED to after the anchor submit: on 48-team live servers the
         // replay GET grows to 5-15s (593KB+), and fetching it before the
         // anchor let entire days slip past the 30s window (lost-day chase in
         // the 1addebd7 rematch). Zero forecast for the greedy anchor is fine.
         static std::vector<int> forecast;
         forecast.assign(bi.map.N, 0);
        // status
        // /day carries no step count; trust /state's steps_today, else daySteps[day].
        long long steps = -1;
        {
            HttpResponse st = api.get("/api/game/state?game_id=" + gameId);
            if (st.ok2xx()) steps = mj::num(st.body, "steps_today", -1);
        }
        if (steps < 0 && dayDone < (int)bi.daySteps.size()) steps = bi.daySteps[dayDone];
        // P1: NEVER invent a step count for a live day — a 100-step default
        // produced oversized garbage plans. Fall back to the boot schedule's
        // FIRST day if anything, else re-poll later.
        if (steps < 0 && !bi.daySteps.empty()) steps = bi.daySteps[0];
        if (steps <= 0) {
            fprintf(stderr, "[rest] day %d: no trustworthy step count — re-poll\n", dayDone);
            std::this_thread::sleep_for(std::chrono::seconds(2));
            continue;
        }
        // positions & fuel: /day serves "agents":[{"kind":0,"pos":558,"fuel":468},...]
        // (fallback: legacy "positions"/"fuel" arrays)
        {
            std::vector<long long> pos, fuel;
            size_t pa = d.find("\"agents\"");
            if (pa != std::string::npos) {
                size_t ob = d.find('[', pa);
                size_t cb2 = d.find(']', ob);
                if (ob != std::string::npos && cb2 != std::string::npos) {
                    size_t i = ob;
                    while (true) {
                        size_t eo = d.find('{', i);
                        if (eo == std::string::npos || eo > cb2) break;
                        size_t ec = d.find('}', eo);
                        if (ec == std::string::npos) break; // guard: unterminated object
                        long long kind = mj::num(d.substr(eo, ec - eo + 1), "kind", -1);
                        pos.push_back(mj::num(d.substr(eo, ec - eo + 1), "pos", -1));
                        fuel.push_back(kind == 0 ? mj::num(d.substr(eo, ec - eo + 1), "fuel", bi.cfg.F_max) : 0);
                        i = ec + 1;
                    }
                }
            } else {
                pos = mj::intArray(d, "positions");
                fuel = mj::intArray(d, "fuel");
            }
            if ((int)pos.size() == A) {
                // server-authoritative kinds (joined mid-match or missed the
                // selection window): /day returns each agent's locked kind —
                // if it disagrees with our model, the model is wrong (fuel
                // semantics differ by role) and every plan 409s. Sync.
                {
                    size_t ob2 = d.find('[', pa);
                    if (ob2 != std::string::npos) {
                    std::vector<long long> kinds;
                    size_t i = ob2;
                    while (true) {
                        size_t eo2 = d.find('{', i);
                        if (eo2 == std::string::npos) break;
                        size_t cbx = d.find(']', ob2);
                        if (cbx == std::string::npos || eo2 > cbx) break;
                        size_t ec2 = d.find('}', eo2);
                        if (ec2 == std::string::npos) break;
                        kinds.push_back(mj::num(d.substr(eo2, ec2 - eo2 + 1), "kind", -1));
                        i = ec2 + 1;
                    }
                    if ((int)kinds.size() == A) {
                        bool mismatch = false;
                        for (int a = 0; a < A; ++a) {
                            AgentType sv = (kinds[a] == 1) ? AgentType::REFUEL : AgentType::PATROL;
                            if (sv != types[a]) mismatch = true;
                        }
                        if (mismatch) {
                            for (int a = 0; a < A; ++a) {
                                types[a] = (kinds[a] == 1) ? AgentType::REFUEL : AgentType::PATROL;
                                states[a].type = types[a];
                            }
                            printf("[rest] kinds SYNCED from server day-state (%lld patrols)\n",
                                   std::count(kinds.begin(), kinds.end(), 0));
                        }
                    }
                    }
                }
                // Bounds-validate server positions/fuel BEFORE solver intake:
                // a garbage pos (parse miss -> -1) would index APSP/terrain
                // out of bounds; a bogus fuel corrupts the fuel model.
                bool posValid = true;
                for (int a = 0; a < A; ++a)
                    if (pos[a] < 0 || pos[a] >= bi.map.N) { posValid = false; break; }
                if (!posValid) {
                    fprintf(stderr, "[rest] day %d: agent position out of bounds"
                                     " — skipping state sync this poll\n", dayDone);
                } else {
                for (int a = 0; a < A; ++a) states[a].cell = (int)pos[a];
                for (int a = 0; a < A; ++a)
                    if (types[a] == AgentType::PATROL && fuel[a] >= 0)
                        states[a].fuel = (int)fmin(fuel[a], bi.cfg.F_max);
                }
            } else {
                fprintf(stderr, "[rest] WARN: parsed %zu agent positions (expected %d)\n", pos.size(), A);
            }
        }

        DayInfo day;
        day.steps = (int)steps;
        day.roadState.assign(bi.map.N, RoadState::CLEAR);
        day.dayIndex = dayDone;
        day.numDays = bi.numDays;
        // fuel endgame decay (proton37 port): in the final egDays days,
        // scale the fuel penalty down to 0 — leftover fuel has no value
        // once the match is about to end.
        long long fpToday = scfg.fuelPenalty;
        if (fuelDecayOn && bi.numDays - (dayDone + 1) < egDays) {
            int left = bi.numDays - (dayDone + 1); // 0 .. egDays-1
            fpToday = scfg.fuelPenalty * left / std::max(1, egDays);
            printf("[rest] day %d endgame fuel decay: FP %lld -> %lld\n",
                   dayDone, (long long)scfg.fuelPenalty, fpToday);
        }
        // /day serves "traffics":[{"pos":2,"status":0},...] (array of objects);
        // older field name "road_condition" was a map {cell:state} — kept as fallback.
        {
            auto applyState = [&](int cell, int st) {
                if (cell >= 0 && cell < bi.map.N)
                    day.roadState[cell] = st >= 2 ? RoadState::JAMMED
                                      : st == 1 ? RoadState::CROWDED
                                                 : RoadState::CLEAR;
            };
            size_t tp = d.find("\"traffics\"");
            if (tp != std::string::npos) {
                size_t ob = d.find('[', tp);
                size_t cb2 = d.find(']', ob);
                if (ob != std::string::npos && cb2 != std::string::npos) {
                    size_t i = ob;
                    while (true) {
                        size_t eo = d.find('{', i);
                        if (eo == std::string::npos || eo > cb2) break;
                        size_t ec = d.find('}', eo);
                        if (ec == std::string::npos) break;
                        std::string obj = d.substr(eo, ec - eo + 1);
                        applyState((int)mj::num(obj, "pos", -1), (int)mj::num(obj, "status", 0));
                        i = ec + 1;
                    }
                }
            } else {
                size_t p = d.find("\"road_condition\"");
                if (p == std::string::npos) p = d.find("\"roads\"");
                if (p != std::string::npos) {
                    size_t ob = d.find('{', p);
                    size_t cb = d.find('}', ob);
                    if (ob != std::string::npos && cb != std::string::npos) {
                        size_t i = ob;
                        while (true) {
                            size_t qs = d.find('"', i);
                            if (qs == std::string::npos || qs >= cb) break;
                            size_t qe = d.find('"', qs + 1);
                            if (qe == std::string::npos) break;
                            int cell = atoi(d.substr(qs + 1, qe - qs - 1).c_str());
                            size_t colon = d.find(':', qe);
                            int st = atoi(d.c_str() + colon + 1);
                            applyState(cell, st);
                            i = qe + 1;
                        }
                    }
                }
            }
        }

        // ---- match-wide collected-chains mask (kyogi globalBrands port) ----
        // Replay YESTERDAY's accepted plan from yesterday's start states to
        // accumulate which chains the whole MATCH has collected. Drives the
        // solver's criterion-1 bonus (see SolverBase::matchCollected_).
        static DayInfo prevDayInfo;
        // P-3 staleness ledger: days since each spot last served by US.
        static std::vector<int> spotAge;
        static std::vector<int> spotLastDay;
        if (spotAge.empty() || (int)spotAge.size() != (int)bi.map.spots.size()) {
            spotAge.assign(bi.map.spots.size(), 0);
            spotLastDay.assign(bi.map.spots.size(), -10);
        }
        if (!prevDayStart.empty() && dayDone > 0) {
            CoreSimulator cs;
            SimResult pr = cs.simulate(bi.map, grid, rules, bi.cfg, prevDayInfo,
                                       prevDayStart, prevDayPlan);
            if (pr.ok) {
                for (int c = 0; c < 1024; ++c) if (pr.dayChains.test(c)) matchMask.set(c);
                for (const auto& h : pr.harvest)
                    if (h.spot >= 0 && h.spot < (int)spotLastDay.size())
                        spotLastDay[h.spot] = dayDone - 1;
            }
        }
        for (int si = 0; si < (int)spotAge.size(); ++si)
            spotAge[si] = dayDone - spotLastDay[si];
        prevDayStart.assign(states.begin(), states.end());
        prevDayPlan = DayPlan{};
        prevDayInfo = day;

        // solve
        const ApspTables* apToday = &apBoot;
        static ApspTables apDaily;
        bool allClear = true;
        for (RoadState rs : day.roadState) if (rs != RoadState::CLEAR) { allClear = false; break; }
        if (!allClear) {
            std::vector<int> dests;
            for (auto& s : bi.map.spots) dests.push_back(s.cell);
            for (int c : bi.map.agentStartCells) dests.push_back(c);
            std::sort(dests.begin(), dests.end());
            dests.erase(std::unique(dests.begin(), dests.end()), dests.end());
            apDaily.computeDestinations(grid, day, dests);
            apToday = &apDaily;
        }

        // clamp the improve pipeline to the day's remaining window
        // (API-derived deadline): never spend budget past the day edge.
        long long usable = scfg.dailyBudgetMs - scfg.safetyBufferMs;
        // absolute steady-clock instant when the day window closes: pipelined
        // TimeManagers get END-BY deadlines (not durations), so re-clamping
        // happens live as the pipeline progresses — if the window ends, all
        // remaining phases stop immediately instead of finishing pointless
        // work on a day the server has already advanced past.
        std::chrono::steady_clock::time_point windowEnd =
            dayDeadline > 0
                ? std::chrono::steady_clock::now()
                      + std::chrono::milliseconds(
                            (long long)std::max(0.0, (dayDeadline - time(nullptr)) * 1000.0)
                            - scfg.safetyBufferMs)
                : std::chrono::steady_clock::time_point::max();
        if (dayDeadline > 0) {
            double remainMs = (dayDeadline - time(nullptr)) * 1000.0
                              - scfg.safetyBufferMs;
            long long capped = (long long)remainMs;
            if (capped < usable) {
                if (capped <= 0) capped = 1;
                usable = capped;
                printf("[rest] day %d budget clamped to %.1fs (window remainder)\n",
                       dayDone, usable / 1000.0);
            }
        }
        bool heldNeedsSubmit = false; // set by hold-anchor; cleared on any submit
        bool holdSubmitNow = false;   // submit-paced venue: defer mid-pipeline
        bool daySubmittedOk = false;  // became true iff some submit was ACCEPTED
        // submits (each one ADVANCES the day instantly) to the single
        // end-of-pipeline safety-net submit carrying the fully improved plan.
        auto submitPlan = [&](const DayPlan& plan) -> bool {
        heldNeedsSubmit = false; // any successful/immediate submit satisfies the hold
        std::string body = "{\"game_id\":\"" + gameId + "\",\"day\":" + std::to_string(dayDone) + ",\"actions\":[";
        for (int a = 0; a < A; ++a) {
            body += "[";
            int curCell = states[a].cell;
            int used = 0;
            std::string acts;
            for (size_t i = 0; i < plan.perAgent[a].size(); ++i) {
                const Action& act = plan.perAgent[a][i];
                if (act.kind == Action::MOVE) {
                    int dir = -1;
                    for (int d = 0; d < HexGrid::NUM_DIRS; ++d)
                        if (grid.neighbor(curCell, d) == act.target) { dir = d; break; }
                    if (dir < 0) { // adjacency mismatch: skip this and stop the tail
                        fprintf(stderr, "[rest] WARN: action target %d not adjacent to %d — truncating agent %d\n",
                                act.target, curCell, a);
                        break;
                    }
                    acts += std::to_string((dir + 1) % 6);
                    used += grid.cost(curCell, day.roadState[curCell]).first;
                    curCell = act.target;
                } else {
                    acts += std::to_string(-act.k);
                    used += act.k;
                }
                if (i + 1 < plan.perAgent[a].size()) acts += ",";
            }
            // pad the remainder of the day with WAIT so total == stepsToday
            if (used < day.steps) acts += (acts.empty() ? "" : ",") + std::to_string(-(day.steps - used));
            body += acts;
            body += "]";
            if (a + 1 < A) body += ",";
        }
         body += "]}";
            // Day-gate: if the server already advanced past our day (we solved
            // slowly / joined a running match), submitting is guaranteed 409 —
            // detect it, report, and let the outer loop resync to the live day.
            {
                HttpResponse gs = api.get("/api/game/state?game_id=" + gameId);
                long long sd = -1;
                if (gs.ok2xx()) sd = mj::num(gs.body, "day", -1);
                if (sd >= 0 && (int)sd > dayDone) {
                    printf("[rest] day %d submit SKIPPED — server already at day %lld\n",
                           dayDone, sd);
                    return false;
                }
            }
            HttpResponse sr;
            bool ok = false;
            // P0 retry: transient transport errors (status 0) and 5xx are
            // retriable; 4xx means the payload/window is wrong — never retry
            // (a 409 here simply means the day rolled over; 400/422 = bug).
            for (int attempt = 1; attempt <= 3 && !ok; ++attempt) {
                sr = api.post(actionsEp, body);
                printf("[rest] day %d submit (try %d): HTTP %ld %s\n", dayDone, attempt,
                       sr.status, sr.body.substr(0, 200).c_str());
                ok = sr.ok2xx()
                     || (sr.body.find("\"ok\"") != std::string::npos
                         && sr.body.find("\"ok\":false") == std::string::npos);
                if (!ok && attempt < 3) {
                    if (sr.status >= 400 && sr.status < 500 && sr.status != 408 && sr.status != 429)
                        break; // permanent rejection: retrying can't help
                    if (dayDeadline > 0 && time(nullptr) + 3 > dayDeadline) break;
                    fprintf(stderr, "[rest] submit retry in 3s\n");
                    std::this_thread::sleep_for(std::chrono::seconds(3));
                }
            }
            if (!ok) {
                fprintf(stderr, "[rest] rejected body (len %zu): %s\n", body.size(),
                        body.substr(0, 600).c_str());
                logf("day %d submit REJECTED (http %ld, body len %zu): %.200s",
                     dayDone, sr.status, body.size(), body.c_str());
            }
            else { // ACCEPTED: persist plan AND our committed stops for the
                   // self-aware traffic window (agent 6 finding #4).
                prevDayPlan = plan; daySubmittedOk = true;
                CoreSimulator csSub;
                SimResult rSub = csSub.simulate(bi.map, grid, rules, bi.cfg,
                                                day, states, plan);
                if (rSub.ok) ownYesterdayStops = rSub.stops;
            }
            logf("day %d submit %s (http %ld)", dayDone, ok ? "ACCEPTED" : "failed",
                 sr.status);
            return ok;
        };
        // helper: compile + EOD patch + legality-gate a schedule into a plan
        auto finalizeSchedule = [&](const Schedule& sched, DayPlan& out) -> bool {
            PlanCompiler comp;
            comp.ap = apToday; comp.grid = &grid; comp.map = &bi.map; comp.cfg = &bi.cfg;
            if (!comp.compile(day, states, sched, types, out)) {
                fprintf(stderr, "[rest] day %d finalize COMPILE FAIL\n", dayDone);
                out.perAgent.assign(A, {}); return false;
            }
            {
                DayPlan patched = out;
                EndOfDayOptimizer eod;
                eod.ap = apToday; eod.grid = &grid; eod.map = &bi.map; eod.cfg = &bi.cfg;
                // STOCK FIX (debate patch 1a): rank parking spots by REMAINING
                // stock (maxStock minus what this plan already harvests), not
                // raw maxStock — the old signal parked agents on emptied spots,
                // wasting the P37-style dawn-serve.
                std::vector<int> stock(bi.map.spots.size());
                for (size_t si = 0; si < bi.map.spots.size(); ++si)
                    stock[si] = bi.map.spots[si].maxStock;
                {
                    CoreSimulator csPre;
                    SimResult rPre = csPre.simulate(bi.map, grid, rules, bi.cfg,
                                                    day, states, out);
                    if (rPre.ok)
                        for (const HarvestEntry& h : rPre.harvest)
                            if (h.spot >= 0 && h.spot < (int)stock.size())
                                stock[h.spot] = std::max(0, stock[h.spot] - 1);
                }
                // exploit #1: bias overnight positioning away from roads the
                // opponents are predicted to jam tomorrow (replay forecaster)
                // patch 1b: brand-fresh vector for the park score (P37 PENDING_BRAND)
                static std::vector<uint8_t> brandFresh;
                brandFresh.assign(bi.map.spots.size(), 0);
                for (size_t si = 0; si < bi.map.spots.size(); ++si)
                    brandFresh[si] = matchMask.test(bi.map.spots[si].chain) ? 0 : 1;
                if (!getenv("PARK_BRAND_OFF")) eod.spotBrandFresh = &brandFresh;
                // Forensic fix 2: park-toward-orphan-clusters — distance of
                // each spot to the nearest spot of a chain this plan did NOT
                // serve today (chronic NW-band misses). Uses the SAME pre-EOD
                // simulation as the stock fix (1a) — no extra compute.
                static std::vector<int> orphanDist;
                orphanDist.assign(bi.map.spots.size(), -1);
                if (dayDone + 1 < bi.numDays) {
                    CoreSimulator csO;
                    SimResult rO = csO.simulate(bi.map, grid, rules, bi.cfg,
                                                day, states, out);
                    if (rO.ok && rO.dayChains.count() < (size_t)bi.map.numChains) {
                        for (size_t si = 0; si < bi.map.spots.size(); ++si) {
                            int best = -1;
                            for (size_t sj = 0; sj < bi.map.spots.size(); ++sj)
                                if (!rO.dayChains.test(bi.map.spots[sj].chain)) {
                                    int d = apToday->steps(bi.map.spots[si].cell,
                                                           bi.map.spots[sj].cell);
                                    if (d >= 0 && (best < 0 || d < best)) best = d;
                                }
                            orphanDist[si] = best; // -1 if no orphans matched
                        }
                        eod.spotOrphanDist = &orphanDist;
                    }
                }
                // Research #3 (DPRP): give the park stage a TOMORROW
                // rollout oracle — greedy-rollout day D+1 from each top
                // park candidate and pick by actual next-day chains.
                // Cheap (<= ~16 rollouts x ~0.3ms); PARK_ROLLOUT=0 kills.
                if (dayDone + 1 < bi.numDays
                    && getenv("PARK_ROLLOUT")
                    && atoi(getenv("PARK_ROLLOUT")) == 1) {
                    static DayInfo tmrD;
                    tmrD = day;
                    tmrD.steps = (dayDone + 1 < (int)bi.daySteps.size())
                                     ? bi.daySteps[dayDone + 1] : day.steps;
                    {
                        std::vector<int> knownWin(bi.map.N, 0);
                        if ((int)ownYesterdayStops.size() == bi.map.N)
                            for (int c = 0; c < bi.map.N; ++c)
                                knownWin[c] += ownYesterdayStops[c];
                        tmrD.roadState = trafficPred.predictRoadState(knownWin);
                        bool predClr = true;
                        for (RoadState rs : tmrD.roadState)
                            if (rs != RoadState::CLEAR) { predClr = false; break; }
                        if (predClr) tmrD.roadState = day.roadState;
                    }
                    // tomorrow's dawn states = today's END states (pre-park:
                    // rollout candidates substitute the parked cell directly)
                    CoreSimulator csX;
                    SimResult rEnd = csX.simulate(bi.map, grid, rules, bi.cfg,
                                                   day, states, out);
                    if (rEnd.ok) {
                        static std::vector<AgentState> tmrSt;
                        tmrSt = rEnd.endStates;
                        static std::array<AgentType, MAX_AGENTS> ty;
                        ty = types;
                        static RoleAssigner<CoreSimulator>* raRoll = nullptr;
                        if (!raRoll) raRoll = new RoleAssigner<CoreSimulator>(bi.map, grid, rules, bi.cfg, *apToday);
                        raRoll->setMatchCollected(matchMask);
                        static DPRPCtx sCtx; // outlive apply (static storage)
                        sCtx.ra = raRoll; sCtx.m = &bi.map;
                        static DayInfo sTmrD; static std::vector<AgentState> sSt;
                        static std::array<AgentType, MAX_AGENTS> sTy;
                        sTmrD = tmrD; sSt = tmrSt; sTy = ty;
                        eod.tmrDay = &sTmrD;
                        eod.tmrStates = &sSt;
                        eod.tmrTypes = &sTy;
                        eod.rolloutCtx = (void*)&sCtx;
                        eod.rolloutChainsFn =
                            [](void* ctx, const std::vector<AgentState>& st,
                               const DayInfo& tmr2,
                               const std::array<AgentType, MAX_AGENTS>& ty2) -> int {
                            auto* c = (DPRPCtx*)ctx;
                            Schedule s = c->ra->greedyRollout(st, tmr2, ty2);
                            std::bitset<1024> ch;
                            int A = (int)st.size();
                            for (int a = 0; a < A; ++a)
                                for (int i = 0; i < s.len[a]; ++i)
                                    if (s.macro[a][i].kind == MacroKind::GOTO_SPOT)
                                        ch.set(c->m->spots[s.macro[a][i].spot].chain);
                            return (int)ch.count();
                        };
                    }
                }
                // Research #9 fix: the road-state rule scales per-cell stop
                // thresholds by TEAM COUNT (thr*numTeams, simulator.hpp
                // roadStateFromTraffic) — passing raw jammedThreshold made
                // tomorrowJamRisk over-flag jams on multi-team boards
                // (threshold too low => every mildly-used road looks risky).
                eod.apply(day, states, stock, dayDone + 1 >= bi.numDays, patched,
                          forecast.data(), bi.cfg.jammedThreshold
                              * std::max(1, bi.cfg.numTeams));
                // detach DPRP pointers (they point into statics reused later)
                eod.tmrDay = nullptr; eod.tmrStates = nullptr;
                eod.tmrTypes = nullptr; eod.rolloutCtx = nullptr;
                eod.rolloutChainsFn = nullptr;
                CoreSimulator cs;
                if (cs.simulate(bi.map, grid, rules, bi.cfg, day, states, patched).ok) out = patched;
                // Kyogi prepare()-equivalent: reuse the refueler's trailing
                // idle time to top up patrols at their final cells BEFORE the
                // day ends — prevents the "low-tank dawn" failure mode where a
                // patrol ends at fuel=8, dawn-harvests, then sits dead all next
                // day (live day-5 incident: 6/20 types instead of 18).
                // PIPELINE-ORDER FIX (#10): mine FIRST, THEN supplier tail.
                // IdleMiner ran after STO previously — mining moved patrols
                // off their final cells while the tanker was already routed
                // there for overnight top-up (rendezvous voided).
                // LIVE A/B (bab n=3): p-fix W1-L2 mean -6.7 => NOT promoted;
                // default = LEGACY order, PIPE_FIX=1 opts into the reorder.
                bool pipeFixed = getenv("PIPE_FIX")
                               && atoi(getenv("PIPE_FIX")) == 1;
                if (pipeFixed) {
                if (dayDone + 1 < bi.numDays || true) {
                    bool mined = false;
                    if (getenv("IDLEM_OFF")) {
                        PatrolTailHarvest pth;
                        pth.ap = apToday; pth.grid = &grid; pth.map = &bi.map;
                        pth.cfg = &bi.cfg;
                        mined = pth.apply(day, states, types, rules, out, cs);
                    } else {
                        IdleMiner im;
                        im.ap = apToday; im.grid = &grid; im.map = &bi.map;
                        im.cfg = &bi.cfg;
                        mined = im.apply(day, states, types, rules, out, cs);
                    }
                    if (mined)
                        logf("day %d idle-miner: extra servings accepted",
                             dayDone);
                }
                if (dayDone + 1 < bi.numDays) {
                    DayPlan tail = out;
                    SupplierTailOptimizer sto;
                    sto.ap = apToday; sto.grid = &grid; sto.map = &bi.map;
                    sto.cfg = &bi.cfg;
                    if (sto.apply(day, states, types, rules, tail, cs)
                        && cs.simulate(bi.map, grid, rules, bi.cfg, day, states, tail).ok)
                        out = tail;
                }
                } else {
                // legacy order (STO then IdleMiner) — NOPIPE_FIX A/B arm
                if (dayDone + 1 < bi.numDays) {
                    DayPlan tail = out;
                    SupplierTailOptimizer sto;
                    sto.ap = apToday; sto.grid = &grid; sto.map = &bi.map;
                    sto.cfg = &bi.cfg;
                    if (sto.apply(day, states, types, rules, tail, cs)
                        && cs.simulate(bi.map, grid, rules, bi.cfg, day, states, tail).ok)
                        out = tail;
                }
                if (dayDone + 1 < bi.numDays || true) {
                    bool mined = false;
                    if (getenv("IDLEM_OFF")) {
                        PatrolTailHarvest pth;
                        pth.ap = apToday; pth.grid = &grid; pth.map = &bi.map;
                        pth.cfg = &bi.cfg;
                        mined = pth.apply(day, states, types, rules, out, cs);
                    } else {
                        IdleMiner im;
                        im.ap = apToday; im.grid = &grid; im.map = &bi.map;
                        im.cfg = &bi.cfg;
                        mined = im.apply(day, states, types, rules, out, cs);
                    }
                    if (mined)
                        logf("day %d idle-miner: extra servings accepted",
                             dayDone);
                }
                }
            }
            CoreSimulator cs;
            return cs.simulate(bi.map, grid, rules, bi.cfg, day, states, out).ok;
        };

        // Submit-early-improve-later: get a valid plan on the server ASAP (locks
        // a low response time), then keep optimizing and resubmit when better.
        // The server applies the LAST valid submission; equal-or-better plans
        // re-sent are free insurance, strictly better ones raise the score.
        Schedule sched; sched.clear(A);
        DayEvaluation bestEv;
        DayPlan plan;
        int efloorDeclinesToday = 0;   // HEX_EFLOOR anchor-rollout counter (telemetry)
        // True lexicographic preference (mirrors BTC criteria): dayChains >
        // portions > roadStops > energy. Used for ALL submit/adopt decisions
        // so weighted-energy drift can never trade chains for portions.
        auto lexBetter = [](const DayEvaluation& a, const DayEvaluation& b) {
            if (a.dayChains.count() != b.dayChains.count()) return a.dayChains.count() > b.dayChains.count();
            if (a.portions != b.portions) return a.portions > b.portions;
            if (a.stops != b.stops) return a.stops < b.stops;
            return a.energy > b.energy;
        };
        {
            RoleAssigner<CoreSimulator> ra(bi.map, grid, rules, bi.cfg, *apToday);
            ra.setFuelPenalty(fpToday);
            ra.setViaTable(viaTbl, viaNS);
            ra.setRegretDist(regretTbl, viaNS);
            ra.setMatchCollected(matchMask);
            ra.setSpotAge(spotAge);
            ra.setOpponentForecast(forecast);
            ra.resetFloorDeclines();
            sched = ra.greedyRollout(states, day, types);
            efloorDeclinesToday = ra.floorDeclines();
            double biasToday = (egDays > 0 && bi.numDays - (dayDone + 1) < egDays)
                               ? egBias : 1.0;
            ra.setDayPhaseBias(biasToday);
            // types desyncs plans from server-side kinds and regressed scores.
            sched = ra.greedyRollout(states, day, types);
            auto ev = ra.evalSchedule(day, states, sched, types, w);
            // research #7 prototype: two-phase planner — Voronoi chain
            // partition by patrol start cell, restricted greedy competes
            // with the free anchor (same as bench5 mirror). 25-pair A/B
            // 12-13 (wash) -> gated HEX_TWO_PHASE=1, default OFF.
            if (getenv("HEX_TWO_PHASE") && atoi(getenv("HEX_TWO_PHASE")) == 1
                && ev.valid) {
                int nPat = 0, patIdx[MAX_AGENTS];
                for (int a = 0; a < A; ++a)
                    if (types[a] == AgentType::PATROL) patIdx[nPat++] = a;
                if (nPat >= 2) {
                    static std::vector<std::bitset<1024>> part;
                    part.assign(A, {});
                    std::vector<int> chainCnt(A, 0);
                    for (const Spot& s : bi.map.spots) {
                        int sx = s.cell % bi.map.W, sy = s.cell / bi.map.W;
                        int bestA = -1; long long bestD = LLONG_MAX;
                        for (int k = 0; k < nPat; ++k) {
                            int a = patIdx[k];
                            int ax = states[a].cell % bi.map.W, ay = states[a].cell / bi.map.W;
                            long long dd = (ax-sx)*(long long)(ax-sx) + (ay-sy)*(long long)(ay-sy);
                            if (dd < bestD) { bestD = dd; bestA = a; }
                        }
                        if (bestA >= 0 && !part[bestA].test(s.chain)) {
                            part[bestA].set(s.chain); ++chainCnt[bestA];
                        }
                    }
                    bool balanced = true;
                    for (int k = 0; k < nPat; ++k)
                        if (chainCnt[patIdx[k]] == 0) balanced = false;
                    if (balanced) {
                        ra.setChainPartition(&part, A);
                        Schedule rSched = ra.greedyRollout(states, day, types);
                        ra.clearChainPartition();
                        DayEvaluation rev = ra.evalSchedule(day, states, rSched, types, w);
                        if (rev.valid && lexBetter(rev, ev)) {
                            printf("[rest] day %d TWO_PHASE restricted rollout beats anchor\n",
                                   dayDone);
                            sched = rSched; ev = rev;
                        }
                    }
                }
            }
            // research #6: compete yesterday's parked Re-SA seed against the
            // greedy anchor — beam/SA refine whichever wins.
            if (resaWarm.has_value() && ev.valid) {
                DayEvaluation evW = ra.evalSchedule(day, states, *resaWarm, types, w);
                if (evW.valid && lexBetter(evW, ev)) {
                    printf("[rest] day %d RESA warm-start beats greedy anchor\n", dayDone);
                    sched = *resaWarm; ev = evW;
                }
            }
            resaWarm.reset();
            if (ev.valid) bestEv = ev;
            finalizeSchedule(sched, plan);
            // PRACTICE_HOLD_ANCHOR: practice servers advance days ON SUBMIT
            // (self-paced, no wall-clock day window — verified: improve
            // resubmits right after the anchor always logged "already at day
            // N+1"). Early-anchoring therefore burns the day at greedy
            // quality. AUTO on practice venues (bi.isPractice); env var only
            // forces the behavior on live games (default off there).
            bool holdAnchor = bi.isPractice || getenv("PRACTICE_HOLD_ANCHOR");
            if (holdAnchor) {
                printf("[rest] day %d anchor HELD (practice venue) — improve pipeline will submit\n", dayDone);
                heldNeedsSubmit = true; // guarantee exactly one submit below
                holdSubmitNow = true;   // and DEFER every mid-pipeline submit
            }
            if (!holdAnchor)
                submitPlan(plan); // early anchor submission (greedy quality, instant)
        }
        {
            // forecast arrives HERE (after anchor, before beam/SA improve):
            // the beam/SA/EOD all consume it, and the anchor is already safe.
            // BUT it costs a replay GET that scales with teams (5-15s on big
            // live servers). Skip when the remaining window can't absorb it —
            // beam/SA on stale/persistent data beat losing the day outright.
            double remForFc = dayDeadline > 0 ? dayDeadline - time(nullptr) : 1e9;
            bool fcAffordable = remForFc > 12.0; // replay GET + improve headroom
            if (!fcAffordable)
                printf("[rest] day %d forecast SKIPPED — only %.0fs left in window\n",
                       dayDone, remForFc);
            if (dayDone > 0 && fcAffordable) {
                std::vector<std::vector<int>> oppTeamStops;
                forecast = forecastOpponentRoadIdle(api, gameId, bi.map,
                                                    bi.map.agentStartCells, &oppTeamStops);
                // feed the traffic predictor for next-day road-state estimation
                {
                    std::vector<int> ownDummy(bi.map.N, 0);
                    trafficPred.observe(dayDone, ownDummy, oppTeamStops);
                }
                int risky = 0;
                for (int v = 0; v < bi.map.N; ++v)
                    if (forecast[v] > 0) ++risky;
                if (risky > 0) {
                    printf("[rest] day %d forecast: %d opponent-parked road cells\n", dayDone, risky);
                    logf("day %d forecast: %d risky cells", dayDone, risky);
                }
            }
        }
        {
            // beam: nominal slice of the budget, but hard-stopped at the day
            // window's end (endBy, not start(duration)) — see windowEnd above.
            TimeManager tmB;
            {
                auto beamEnd = std::chrono::steady_clock::now()
                    + std::chrono::milliseconds(usable * scfg.beamFractionPct / 100);
                tmB.endBy(std::min(windowEnd, beamEnd));
            }
            BeamSearch<CoreSimulator> bs(bi.map, grid, rules, bi.cfg, *apToday);
            bs.weights_ = w;
            bs.setFuelPenalty(fpToday);
            bs.setViaTable(viaTbl, viaNS);
            bs.setMatchCollected(matchMask);
            bs.setOpponentForecast(forecast);
            DayEvaluation ev;
            // BEAM_FAT (2026-12-02, live 004df232 forensics): on stock-surplus
            // boards (total daily stock >> realistic patrol capacity) the
            // portions-tier is route-bound — a wider beam explores long
            // harvest chains the greedy misses. Scale width with the stock/
            // step-budget surplus; leave the default 64 on tight boards.
            // Env BEAM_FAT=0 disables (A/B arm).
            int beamW = scfg.beamWidth;
            int beamB = scfg.beamBranch;
            {
                static const bool beamFat = getenv("BEAM_FAT")
                    ? atoi(getenv("BEAM_FAT")) != 0 : false;
                if (beamFat) {
                    long long stockUnits = 0;
                    for (const auto& s : bi.map.spots) stockUnits += s.maxStock;
                    long long capacity = 0;
                    for (int a = 0; a < A; ++a)
                        if (types[a] == AgentType::PATROL)
                            capacity += day.steps / 2;   // ~1 serve / 4 steps incl. travel
                    if (capacity > 0 && stockUnits > capacity * 3 / 2)
                        beamW = std::max(beamW, 256),
                        beamB = std::max(beamB, 8);
                }
            }
             // BEAM_MT (2026-12-05, next multicore lever per ledger #1307:
             // K-parallel-widths beams reusing the SA_MULTITRIAL best-of
             // pattern; beam destaticize landed 12-02 made instances
             // independent. K beams of DIFFERENT widths race the same
             // wall-clock deadline; pick lexicographic best (c2 daily
             // chains, then c3 portions). Widths: narrow 64 exploits quick,
             // wide 256 explores long harvest chains (BEAM_FAT's own
             // finding); on stock-surplus boards a third fat lane joins.
             // Env BEAM_MT=K (default 1 = legacy single-lane, OFF).
             static const int beamMt = []() {
                 const char* e = getenv("BEAM_MT");
                 return e ? std::max(1, atoi(e)) : 1;
             }();
             Schedule bsched;
             if (beamMt > 1) {
                 struct BmLane { Schedule s; DayEvaluation ev; bool pat = false; };
                 std::vector<BmLane> lanes(beamMt);
                 std::vector<int> laneW(beamMt), laneB(beamMt);
                 laneW[0] = beamW; laneB[0] = beamB;                  // nominal
                 laneW[1 % beamMt] = std::max(64, std::min(beamW, 64));
                 laneB[1 % beamMt] = std::max(4, std::min(beamB, 6));
                 if (beamMt > 2) {
                     laneW[2] = 256; laneB[2] = 8;                   // wide lane
                 }
                  std::vector<std::thread> th(beamMt - 1);
                  for (int k = 1; k < beamMt; ++k) {
                      th[k-1] = std::thread([&, k]() {
                          // beam lane = solver compute -> P-cores (all
                          // platforms, qoi_core: mac QoS / linux affinity /
                          // windows ideal-processor hint)
                          qoi::tag_this_thread(qoi::Workload::Heavy);
                          BeamSearch<CoreSimulator> bk(bi.map, grid, rules, bi.cfg, *apToday);
                         bk.weights_ = w;
                         bk.setFuelPenalty(fpToday);
                         bk.setViaTable(viaTbl, viaNS);
                         bk.setMatchCollected(matchMask);
                         bk.setOpponentForecast(forecast);
                         lanes[k].s = bk.run(states, day, types, sched,
                                             laneW[k], laneB[k], tmB, lanes[k].ev);
                         lanes[k].pat = true;
                     });
                 }
                 {   // lane 0 on the calling thread (keeps rng/type order)
                     lanes[0].s = bs.run(states, day, types, sched, laneW[0], laneB[0], tmB, lanes[0].ev);
                     lanes[0].pat = true;
                 }
                 for (auto& t : th) t.join();
                 for (const auto& L : lanes) {
                     if (L.pat && L.ev.valid && (!ev.valid || lexBetter(L.ev, ev))) {
                         ev = L.ev; bsched = L.s;
                     }
                 }
             } else {
                 bsched = bs.run(states, day, types, sched, beamW, beamB, tmB, ev);
             }
             printf("[rest] day %d phases: greedy=%lld,%d,%d beam=%lld,%d,%d(v%d)\n",
                    dayDone, bestEv.energy, (int)bestEv.dayChains.count(), bestEv.portions,
                    ev.energy, (int)(ev.valid ? ev.dayChains.count() : 0), ev.portions, (int)ev.valid);
            if (ev.valid && (!bestEv.valid || lexBetter(ev, bestEv))) {
                bestEv = ev; sched = bsched;
                DayPlan bp; if (finalizeSchedule(sched, bp)) { plan = bp; if (!holdSubmitNow) submitPlan(bp); }
            }
        }
        {
            // Split the post-beam budget: SA gets 75%, polish 25%. Polish runs
            // with STRICT lexicographic acceptance (PlanPolisher.lexGreater),
            // immune to weighted-energy drift; SA stays the broad explorer.
            long long postBeam = usable - scfg.safetyBufferMs
                               - usable * scfg.beamFractionPct / 100;
            long long saMs = postBeam * 3 / 4;
            // ENDGAME SA profile: last egDays days there is no tomorrow —
            // portions are all that matters. Give SA the whole post-beam
            // budget (polish adds nothing once the tank is expendable) and
            // anneal cooler (start 300) so restarts EXPLOIT the beam plan
            // instead of melting it. Fuel-tight d7471f1d day 9: ours 26 vs
            // proton37 46 with the standard exploration profile.
            double saT0 = scfg.saStartTemp, saT1 = scfg.saEndTemp;
            if (fuelDecayOn && bi.numDays - (dayDone + 1) < egDays) {
                saMs = postBeam;
                saT0 = std::min(saT0, 300.0);
            }
            TimeManager tmS;
            {
                auto saEnd = std::chrono::steady_clock::now()
                    + std::chrono::milliseconds(saMs);
                tmS.endBy(std::min(windowEnd, saEnd));
            }
            if (bestEv.valid) {
                Annealer<CoreSimulator> an(bi.map, grid, rules, bi.cfg, *apToday);
                an.weights_ = w;
                an.setFuelPenalty(fpToday);
                an.setViaTable(viaTbl, viaNS);
                an.setMatchCollected(matchMask);
                an.setOpponentForecast(forecast);
                an.setSeed(0xfeedULL + dayDone);
                // PRE-SA snapshot: runPortfolio updates bestEv BY REFERENCE
                // while merging restart results — re-comparing the SA output
                // against the ALREADY-UPDATED bestEv compares the plan with
                // itself, always ties, and NEVER submits the improvement
                // (live: SA found 75-80 portion plans, server kept the 41
                // greedy anchor for 6 of 10 days).
                DayEvaluation preSA = bestEv;
                // REPLAN_SPREAD (2026-12-02 Exp B): on stock-surplus boards
                // (same gate as BEAM_FAT) widen the SA portfolio — more
                // restarts = more noise-diverse plans racing (P37 runs 16
                // tomorrow-replans; ours: 3). Cheap: restarts share the time
                // budget. Env REPLAN_SPREAD=0 off.
                int saRestarts = scfg.saRestartCount;
                {
                    static const bool rsOn = getenv("REPLAN_SPREAD")
                        ? atoi(getenv("REPLAN_SPREAD")) != 0 : false;
                    if (rsOn) {
                        long long stockUnits = 0;
                        for (const auto& s : bi.map.spots) stockUnits += s.maxStock;
                        long long capacity = 0;
                        for (int a = 0; a < A; ++a)
                            if (types[a] == AgentType::PATROL)
                                capacity += day.steps / 2;
                        if (capacity > 0 && stockUnits > capacity * 3 / 2)
                            saRestarts = std::max(saRestarts, 8);
                    }
                }
                Schedule improved = an.runPortfolio(states, day, types, sched, bestEv,
                                                    saT0, saT1, tmS,
                                                    saRestarts);
                // adopt the SA result if it is at least as good (guard vs eval drift)
                RoleAssigner<CoreSimulator> ra(bi.map, grid, rules, bi.cfg, *apToday);
                ra.setFuelPenalty(fpToday);
                ra.setViaTable(viaTbl, viaNS);
            ra.setRegretDist(regretTbl, viaNS);
                ra.setMatchCollected(matchMask);
            ra.setSpotAge(spotAge);
                ra.setOpponentForecast(forecast);
                DayEvaluation ev2 = ra.evalSchedule(day, states, improved, types, w);
                printf("[rest] day %d SA result: %lld,%d,%d(v%d) vs pre-SA %lld,%d,%d\n",
                       dayDone, ev2.energy, (int)(ev2.valid ? ev2.dayChains.count() : 0), ev2.portions, (int)ev2.valid,
                       preSA.energy, (int)preSA.dayChains.count(), preSA.portions);
                if (ev2.valid && (!preSA.valid || lexBetter(ev2, preSA))) {
                    sched = improved; bestEv = ev2;
                    DayPlan fp; if (finalizeSchedule(sched, fp)) { plan = fp; if (!holdSubmitNow) submitPlan(fp); }
                } else if (!lexBetter(preSA, ev2)) {
                    // ev2 ties preSA but runPortfolio may have merged a better
                    // internal candidate INTO bestEv whose schedule == improved
                    // — adopt the schedule so downstream phases start from it.
                    sched = improved; bestEv = ev2;
                }
                // ---- imports/04: macro-level plan polish (lexicographic) ----
                // Every candidate is re-scored with the REAL simulator; accept
                // only on strict lexicographic improvement. Runs on whatever
                // budget remains after SA.
                TimeManager tmP;
                {
                    auto pEnd = std::chrono::steady_clock::now()
                        + std::chrono::milliseconds(postBeam - saMs);
                    tmP.endBy(std::min(windowEnd, pEnd));
                }
                PlanPolisher pp;
                pp.bind(apToday, &grid, &bi.map, &bi.cfg);
                Schedule polished = pp.polish(sched, ra, day, states, types, w, tmP);
                DayEvaluation ev3 = ra.evalSchedule(day, states, polished, types, w);
                // lexicographic-true comparison against the incumbent
                if (ev3.valid && lexBetter(ev3, bestEv)) {
                    sched = polished; bestEv = ev3;
                    DayPlan gp; if (finalizeSchedule(sched, gp)) { plan = gp; if (!holdSubmitNow) submitPlan(gp); }
                }
                // ---- rolling 2-day lookahead tiebreak (proton37 port) ----
                // Plans that tie on TODAY's lexicographic score can differ
                // hugely in what they leave behind for tomorrow (position,
                // fuel, spot proximity). Simulate TOMORROW greedily from each
                // candidate's end states (road assumed = today's, stocks
                // reset) and pick the higher (discounted) continuation.
                // Only run on ties, never in inner loops: one greedy+eval
                // per side.
                if (dayDone + 1 < bi.numDays && !getenv("LOOKAHEAD_OFF")) {
                    auto lexTie = [](const DayEvaluation& a, const DayEvaluation& b) {
                        return a.valid && b.valid
                            && a.dayChains.count() == b.dayChains.count()
                            && a.portions == b.portions;
                    };
                    if (lexTie(ev2, ev3) || (ev3.valid && lexTie(bestEv, ev3) && !lexBetter(ev3, bestEv))) {
                        // compare incumbent sched vs polished on tomorrow
                        DayInfo tmr;
                        tmr.steps = (dayDone + 1 < (int)bi.daySteps.size())
                                        ? bi.daySteps[dayDone + 1] : day.steps;
                        // Tomorrow's road state: PREDICTED from observed
                        // opponent stops (EMA model) instead of blindly
                        // assuming today's. Falls back to today's state when
                        // no opponent data has been seen yet (day-1 anchor).
                        {
                            // SELF-STOP-AWARE (#4): the 2-day traffic window
                            // pools ALL teams' stops INCLUDING ours. Old bug:
                            // zeros vector — the predictor never saw our own
                            // contribution, so we jammed ourselves blind.
                            std::vector<int> knownWin(bi.map.N, 0);
                            if ((int)ownYesterdayStops.size() == bi.map.N)
                                for (int c = 0; c < bi.map.N; ++c)
                                    knownWin[c] += ownYesterdayStops[c];
                            tmr.roadState = trafficPred.predictRoadState(knownWin);
                            bool predClr = true;
                            for (RoadState rs : tmr.roadState)
                                if (rs != RoadState::CLEAR) { predClr = false; break; }
                            if (predClr) tmr.roadState = day.roadState; // no signal yet
                        }
                        long long laCur = ra.lookaheadEnergy(day, states, sched, types, tmr, w);
                        long long laNew = ra.lookaheadEnergy(day, states, polished, types, tmr, w);
                        double disc = 0.5; // continuation discount
                        double scCur = (double)bestEv.energy + disc * (double)laCur;
                        double scNew = (double)ev3.energy + disc * (double)laNew;
                        if (scNew > scCur) {
                            printf("[rest] day %d lookahead FLIP: %lld vs %lld -> adopt polished\n",
                                   dayDone, laNew, laCur);
                            sched = polished; bestEv = ev3;
                            DayPlan lp; if (finalizeSchedule(sched, lp)) { plan = lp; if (!holdSubmitNow) submitPlan(lp); }
                        }
                    }
                }
            }
        }

        // COVERAGE-REPAIR PASS (2026-11-29, P37 solo benchmarks: P37 hits
        // perfect c2=320 on 3/5 boards while we leak 1-2 chains/day): before
        // the final submit, check the best schedule's dayChains vs chains
        // REACHABLE today; force-insert the cheapest missing chain (append
        // GOTO at a patrol's route tail). Real-sim veto via lexBetter.
        {
            RoleAssigner<CoreSimulator> raCov(bi.map, grid, rules, bi.cfg, *apToday);
            static const bool covRepair = getenv("COV_REPAIR_OFF") == nullptr;
            if (covRepair && bestEv.valid) {
                std::vector<int> missing;
                for (int ch = 0; ch < bi.map.numChains; ++ch) {
                    if (bestEv.dayChains.test(ch)) continue;
                    bool reachable = false;
                    for (const auto& sp : bi.map.spots)
                        if (sp.chain == ch) { reachable = true; break; }
                    if (reachable) missing.push_back(ch);
                }
                if (!missing.empty()) {
                    Schedule rep = sched;
                    bool changed = false;
                    for (int ch : missing) {
                        int bestA = -1, bestSi = -1;
                        for (int a = 0; a < A; ++a) {
                            if (types[a] != AgentType::PATROL) continue;
                            if (rep.len[a] + 1 > (int)(sizeof(rep.macro[a])/sizeof(rep.macro[a][0]))) continue;
                            for (int si = 0; si < (int)bi.map.spots.size(); ++si) {
                                if (bi.map.spots[si].chain != ch) continue;
                                rep.macro[a][rep.len[a]] = {MacroKind::GOTO_SPOT, (int16_t)si, -1};
                                rep.len[a]++;
                                DayEvaluation rEv = raCov.evalSchedule(day, states, rep, types, w);
                                bool lands = rEv.valid && rEv.dayChains.test(ch);
                                rep.len[a]--;
                                if (lands) { bestA = a; bestSi = si; break; }
                            }
                            if (bestA >= 0) break;
                        }
                        if (bestA >= 0) {
                            rep.macro[bestA][rep.len[bestA]] = {MacroKind::GOTO_SPOT, (int16_t)bestSi, -1};
                            rep.len[bestA]++;
                            changed = true;
                        }
                    }
                    if (changed) {
                        DayEvaluation rEv = raCov.evalSchedule(day, states, rep, types, w);
                        if (rEv.valid && lexBetter(rEv, bestEv)) {
                            printf("[rest] day %d COV-REPAIR: chains %zu -> %zu (portions %d -> %d)\n",
                                   dayDone, bestEv.dayChains.count(), rEv.dayChains.count(),
                                   bestEv.portions, rEv.portions);
                            sched = rep; bestEv = rEv;
                            DayPlan gp;
                            if (finalizeSchedule(sched, gp)) {
                                plan = gp;
                                heldNeedsSubmit = true;
                            }
                        }
                    }
                }
            }
        }
        // Hold-anchor safety net: if the improve pipeline produced no submit
        // (nothing beat greedy lexicographically), the held plan MUST still
        // go out or a submit-paced venue would never advance the day.
        if (heldNeedsSubmit) {
            printf("[rest] day %d no improvement over held plan — submitting final plan\n", dayDone);
            submitPlan(plan);
        }

        // Day pipeline COMPLETE for this day: mark it done so the poll loop
        // waits for the server's day counter to advance instead of re-solving
        // the same day from scratch (live 58924333 wasted 3 full pipelines
        // re-processing day 0 while the server was still on it).
        // Only mark on a CONFIRMED accepted submit (or a deliberate day
        // skip above): an earlier rejected submit stays retryable — the
        // day-gate (server already advanced) still protects against dupes.
        if (daySubmittedOk) submittedDay = dayDone;

        // FLEET-HEALTH TELEMETRY (A7, 2026-12-01 swarm plan step 1):
        // one JSON line per day with the end-of-day fuel distribution +
        // tanker trailing idle — the dry-day precursor signal the collapse
        // forensics (vf5adef6: day-3 min end-fuel=1 → day-4 types=18) needs.
        // Pure observation: no engine behavior change. Analyzer joins these
        // with replay.json per-day types to (a) count dry-day frequency,
        // (b) measure precursor precision before any intervention gate.
        if (daySubmittedOk) {
            CoreSimulator csH;
            SimResult rH = csH.simulate(bi.map, grid, rules, bi.cfg, day, states, plan);
            if (rH.ok) {
                int hMin = INT_MAX, hSum = 0, hLt25 = 0, nPat = 0;
                int tankerTrailingIdle = 0;
                char dawnBuf[128] = "";
                int dawnLen = 0;
                for (int a = 0; a < A; ++a) {
                    if (types[a] == AgentType::PATROL) {
                        int f = rH.endStates[a].fuel;
                        if (f < hMin) hMin = f;
                        hSum += f;
                        if (f < 25) ++hLt25;
                        ++nPat;
                        dawnLen += snprintf(dawnBuf + dawnLen,
                                            sizeof(dawnBuf) - dawnLen,
                                            "%s%d", dawnLen ? "," : "", f);
                    }
                }
                for (int r = 0; r < A; ++r) {
                    if (types[r] != AgentType::REFUEL) continue;
                    // trailing idle = contiguous WAIT at plan tail
                    int idle = 0;
                    const auto& acts = plan.perAgent[r];
                    for (int i = (int)acts.size() - 1; i >= 0; --i) {
                        if (acts[i].kind != Action::WAIT) break;
                        idle += acts[i].k;
                    }
                    tankerTrailingIdle = std::max(tankerTrailingIdle, idle);
                }
                logf("{\"ev\":\"fleet_health\",\"day\":%d,\"h_min\":%d,"
                     "\"h_mean\":%.1f,\"h_lt25\":%d,\"tanker_tail_idle\":%d,"
                     "\"efloor_declines\":%d,\"dawn_fuel\":[%s]}",
                     dayDone, hMin, nPat ? (double)hSum / nPat : 0.0,
                     hLt25, tankerTrailingIdle, efloorDeclinesToday, dawnBuf);
            }
        }

        // research #6: Park-then-Re-SA — from THIS day's final (parked +
        // tail-mined) plan end-states, sketch tomorrow's schedule with a
        // short SA. Parking shaped the dawn positions/fuel; matchMask
        // carries the C1 lock. Next morning the seed competes with the
        // greedy anchor (lexBetter gate). PARK_RESA=1 enables; A/B 15-pair
        // was 8-6-1 (wash) so default OFF per shipping discipline.
        resaWarm.reset();
        if (daySubmittedOk
            && dayDone + 1 < bi.numDays
            && getenv("PARK_RESA") && atoi(getenv("PARK_RESA")) == 1) {
            CoreSimulator csE;
            SimResult rE = csE.simulate(bi.map, grid, rules, bi.cfg, day, states, plan);
            if (rE.ok) {
                DayInfo tmr;
                tmr.steps = (dayDone + 1 < (int)bi.daySteps.size())
                                ? bi.daySteps[dayDone + 1] : day.steps;
                {
                    std::vector<int> knownWin(bi.map.N, 0);
                    if ((int)ownYesterdayStops.size() == bi.map.N)
                        for (int c = 0; c < bi.map.N; ++c)
                            knownWin[c] += ownYesterdayStops[c];
                    tmr.roadState = trafficPred.predictRoadState(knownWin);
                    bool predClr = true;
                    for (RoadState rs : tmr.roadState)
                        if (rs != RoadState::CLEAR) { predClr = false; break; }
                    if (predClr) tmr.roadState = day.roadState;
                }
                // tomorrow's weight profile (mirrors the per-day block)
                EnergyWeights wT = wBase;
                {
                    int dl = bi.numDays - (dayDone + 2);
                    bool eg = egDays > 0 && dl < egDays;
                    bool mid = !eg && egWDaily > 0
                               && (int)matchMask.count() * 10 >= bi.map.numChains * 9;
                    if (eg || mid) {
                        if (egWDaily > 0) wT.wDailyChain = egWDaily;
                    }
                }
                RoleAssigner<CoreSimulator> raT(bi.map, grid, rules, bi.cfg, *apToday);
                raT.setFuelPenalty(scfg.fuelPenalty);
                raT.setViaTable(viaTbl, viaNS);
                raT.setMatchCollected(matchMask);
                Schedule seed = raT.greedyRollout(rE.endStates, tmr, types);
                DayEvaluation evT = raT.evalSchedule(tmr, rE.endStates, seed, types, wT);
                if (evT.valid) {
                    Annealer<CoreSimulator> anT(bi.map, grid, rules, bi.cfg, *apToday);
                    anT.weights_ = wT;
                    anT.setFuelPenalty(scfg.fuelPenalty);
                    anT.setViaTable(viaTbl, viaNS);
                    anT.setMatchCollected(matchMask);
                    anT.setSeed(0xbeefULL + dayDone);
                    int resaMs = getenv("PARK_RESA_MS")
                               ? atoi(getenv("PARK_RESA_MS")) : 1000;
                    TimeManager tmT;
                    tmT.endBy(std::chrono::steady_clock::now()
                              + std::chrono::milliseconds(resaMs));
                    DayEvaluation bestT = evT;
                    Schedule sk = anT.run(rE.endStates, tmr, types, seed, bestT,
                                         800.0, 5.0, tmT);
                    resaWarm = sk;
                    logf("day %d Re-SA: warmed tomorrow schedule", dayDone);
                }
            }
        }

        // wait for the server's day clock to advance before re-polling.
        // SHORT poll (not 0.8*daySeconds): the long blind sleep was measured
        // from OUR finish time, not the day boundary, so each day drifted a
        // few seconds later — after the 15s improve pipeline ran past the day
        // edge (409 on day-6 resubmit), the next 24s sleep blew straight
        // through day 7's 30s window and days 7-9 were never anchored
        // (2dd1ab59: submits=8, rank #1 but 3 lost days). The loop already
        // no-ops on `serverDay == submittedDay`, so a cheap 2s re-poll is safe.
        std::this_thread::sleep_for(std::chrono::milliseconds(2000));
    }
    printf("[rest] match loop finished\n");
    return 0;
}
