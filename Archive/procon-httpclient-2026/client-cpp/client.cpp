#include <iostream>
#include <memory>
#include <vector>
#include <thread>
#include <chrono>
#include <string>
#include <cstdint>
#include <cstdlib>
#include <fstream>

#include "CppRestOpenAPIClient/api/Class1Api.h"
#include "CppRestOpenAPIClient/api/Class2Api.h"
#include "CppRestOpenAPIClient/api/Class3Api.h"
#include "CppRestOpenAPIClient/api/Class4Api.h"
#include "CppRestOpenAPIClient/ApiClient.h"
#include "CppRestOpenAPIClient/ApiConfiguration.h"

#include "../proton37-main/PreMatchInfo.h"
#include "../proton37-main/DailyInfo.h"
#include "../proton37-main/Graph.h"
#include "../proton37-main/SupplyRouteAStar.h"
#include "../proton37-main/ActionEncoder.h"
#include "../proton37-main/AgentKindPlanner.h"
#include "../proton37-main/TrafficPredictP37.h"

using namespace std;

// ============================================================
// 表示設定
// ============================================================

// false:
//   通常運用向け。必要最低限のログのみ表示。
//
// true:
//   Patrol / Supply の詳細なアルゴリズム情報を表示。
constexpr bool VERBOSE = false;

// ============================================================
// アルゴリズム側で使用するグラフ
// ============================================================

vector<vector<Edge>> graph;

// ============================================================
// MatchState / MatchSetting JSON → std::string
// ============================================================

std::string modelJsonToString(
    const web::json::value &json)
{
    return utility::conversions::to_utf8string(
        json.serialize());
}

// ============================================================
// 試合開始待機
// ============================================================

std::shared_ptr<
    org::openapitools::client::model::MatchState>
waitForMatchStart(
    const std::shared_ptr<
        org::openapitools::client::api::Class3Api> &class3,
    const utility::string_t &token)
{
    std::cout
        << "[WAIT] Waiting for match to start..."
        << std::endl;

    while (true)
    {
        try
        {
            auto state =
                class3->proconApiGetMatchState(
                          token,
                          boost::none)
                    .get();

            if (state)
            {
                std::cout
                    << "[WAIT] Match started. Day "
                    << state->getDay()
                    << std::endl;

                return state;
            }
        }
        catch (
            const std::exception &)
        {
            // 試合開始前は何も表示せずリトライ
        }

        std::this_thread::sleep_for(
            std::chrono::seconds(1));
    }
}

// ============================================================
// 次のDayまで待機
// ============================================================

std::shared_ptr<
    org::openapitools::client::model::MatchState>
waitForNextDay(
    const std::shared_ptr<
        org::openapitools::client::api::Class3Api> &class3,
    const utility::string_t &token,
    int currentDay)
{
    int nextDay = currentDay + 1;

    std::cout
        << "[WAIT] Waiting for Day "
        << nextDay
        << "..."
        << std::endl;

    while (true)
    {
        try
        {
            auto state =
                class3->proconApiGetMatchState(
                          token,
                          boost::none)
                    .get();

            if (!state)
            {
                std::this_thread::sleep_for(
                    std::chrono::seconds(1));

                continue;
            }

            int newDay =
                state->getDay();

            if (newDay != currentDay)
            {
                std::cout
                    << "[WAIT] Day "
                    << newDay
                    << " started."
                    << std::endl;

                return state;
            }
        }
        catch (
            const std::exception &)
        {
            // 次のDayまでリトライ
        }

        std::this_thread::sleep_for(
            std::chrono::seconds(1));
    }
}

// ============================================================
// 接続先・トークンの決定
// ============================================================
//
// 優先順位: コマンドライン引数 > 環境変数 > ソースに書いた既定値
//
//   ./client                         … 既定値で接続
//   ./client <BASE_URL> <TOKEN>      … 引数で指定
//   PROCON_URL=... PROCON_TOKEN=... ./client
//                                    … 環境変数で指定
//
// .deb でインストールした場合は /etc/procon-client.conf と
// ~/.config/procon-client.conf の値が環境変数として渡される。

static const char *DEFAULT_BASE_URL = "https://procon37arena.online";
static const char *DEFAULT_TOKEN =
    "";

static std::string pickSetting(
    int argc, char *argv[], int argIndex,
    const char *envName, const char *fallback)
{
    if (argc > argIndex && argv[argIndex][0] != '\0')
        return argv[argIndex];

    const char *env = std::getenv(envName);
    if (env != nullptr && env[0] != '\0')
        return env;

    return fallback;
}

// HTTP のステータスコード(401 など)を取り出す。取れなければ 0。
static int httpStatusOf(const std::exception &e)
{
    auto api =
        dynamic_cast<const org::openapitools::client::api::ApiException *>(&e);
    if (api != nullptr)
        return api->error_code().value();
    return 0;
}

// ============================================================
// main
// ============================================================

// [UPGRADE R4a] global traffic predictor + road-status flattening helper
static TrafficPredictorP37 trafficPred;

static std::vector<int> flattenRoadStatus(){
    std::vector<int> out;
    out.reserve(RoadStatus.size() * Height_Width);
    for(const auto& row : RoadStatus)
        for(int s : row)
            out.push_back(s);
    return out;
}

int main(int argc, char *argv[])
{
    if (argc > 1 &&
        (std::string(argv[1]) == "-h" || std::string(argv[1]) == "--help"))
    {
        std::cout
            << "Usage: " << argv[0] << " [BASE_URL] [TOKEN]" << std::endl
            << "  BASE_URL / TOKEN は環境変数 PROCON_URL / PROCON_TOKEN でも指定できます。" << std::endl
            << "  既定値: " << DEFAULT_BASE_URL << std::endl
            << std::endl
            << "複数同時実行 (multi-instance) オプション:" << std::endl
            << "  PROCON_INSTANCE_TAG=NAME  stdout/stderr を pcon-NAME.log に分離" << std::endl
            << "  PROCON_THREADS=N          このインスタンスのスレッド数上限" << std::endl
            << "                          (PLAN_THREADS より優先。K 実行時は cores/K 目安)" << std::endl;
        return 0;
    }

    // ========================================================
    // 2026-12-07 MULTI-INSTANCE SUPPORT
    // 同一マシンで複数クライアントを同時実行できるようにする拡張。
    //
    //  1) PROCON_INSTANCE_TAG=NAME
    //     stdout/stderr をカレントディレクトリの pcon-NAME.log に
    //     リダイレクトする(インスタンスごとに別ファイル → 出力の
    //     混在が起きない。起動側は `tail -f pcon-NAME.log` で監視)。
    //
    //  2) PROCON_THREADS=N
    //     このインスタンスだけのスレッド数上限(PLAN_THREADS より優先)。
    //     K 個同時実行するときは 合計スレッド数 <= 論理コア数 に
    //     配分すること(例: M2 8コアで 4 実行なら PROCON_THREADS=2)。
    //
    // 安全性: プラン状態はすべて thread_local(プロセスローカル)で
    // 共有ファイルへの書き込みは行わないため、プロセスを分ければ
    // 競合は原理的に発生しない。サーバー側は TOKEN ごとに独立した
    // チームとして扱われる(token=盤面インスタンスの分離)。
    // ========================================================
    std::string instanceTag;
    if (const char *t = std::getenv("PROCON_INSTANCE_TAG"))
        if (*t) instanceTag = t;

    std::streambuf *savedCout = nullptr, *savedCerr = nullptr;
    std::ofstream teeFile;
    if (!instanceTag.empty())
    {
        std::string fname = "pcon-" + instanceTag + ".log";
        teeFile.open(fname, std::ios::app);
        if (teeFile.is_open())
        {
            savedCout = std::cout.rdbuf();
            savedCerr = std::cerr.rdbuf();
            std::cout.rdbuf(teeFile.rdbuf());
            std::cerr.rdbuf(teeFile.rdbuf());
        }
    }

    const std::string baseUrl =
        pickSetting(argc, argv, 1, "PROCON_URL", DEFAULT_BASE_URL);
    const std::string tokenText =
        pickSetting(argc, argv, 2, "PROCON_TOKEN", DEFAULT_TOKEN);

    // ========================================================
    // ヘッダー
    // ========================================================

    std::cout
        << "========================================"
        << std::endl
        << "        PROCON 37 CLIENT"
        << std::endl
        << "========================================"
        << std::endl
        << std::endl;

    // ========================================================
    // API設定
    // ========================================================

    auto config =
        std::make_shared<
            org::openapitools::client::api::ApiConfiguration>();

    // 練習場(procon37arena)。手元の動作確認用サーバーに戻すときは
    // U("http://localhost:8080") に書き換えて make し直す
    config->setBaseUrl(
        utility::conversions::to_string_t(baseUrl));

    std::cout
        << "[INIT] Server: "
        << baseUrl
        << std::endl;

    auto client =
        std::make_shared<
            org::openapitools::client::api::ApiClient>(
            config);

    auto class1 =
        std::make_shared<
            org::openapitools::client::api::Class1Api>(
            client);

    auto class2 =
        std::make_shared<
            org::openapitools::client::api::Class2Api>(
            client);

    auto class3 =
        std::make_shared<
            org::openapitools::client::api::Class3Api>(
            client);

    auto class4 =
        std::make_shared<
            org::openapitools::client::api::Class4Api>(
            client);

    // ========================================================
    // 認証
    // ========================================================

    utility::string_t token =
        utility::conversions::to_string_t(tokenText);

    // ========================================================
    // MatchSetting取得
    // ========================================================

    std::cout
        << "[INIT] Getting match setting..."
        << std::endl;

    std::shared_ptr<
        org::openapitools::client::model::MatchSetting>
        setting;

    // サーバーが起動するまで 0.2 秒ごとに問い合わせ続ける。
    // 先に起動しておけば、サーバー起動直後の短い受付時間にも間に合う。
    bool announcedWaiting = false;

    while (true)
    {
        try
        {
            setting =
                class1->proconApiGetMatchSetting(
                          token,
                          boost::none)
                    .get();

            if (setting)
                break;
        }
        catch (const std::exception &e)
        {
            if (httpStatusOf(e) == 401)
            {
                std::cerr
                    << "[ERROR] Token rejected (401 Unauthorized). "
                    << "PROCON_TOKEN を確認してください。"
                    << std::endl;

                return 1;
            }

            if (!announcedWaiting)
            {
                std::cerr
                    << "[WAIT] Server not ready, retrying: "
                    << e.what()
                    << std::endl;

                announcedWaiting = true;
            }
        }

        std::this_thread::sleep_for(
            std::chrono::milliseconds(200));
    }

    if (!setting)
    {
        std::cerr
            << "[ERROR] Failed to get match setting."
            << std::endl;

        return 1;
    }

    std::cout
        << "[INIT] Match setting received."
        << std::endl;

    // ========================================================
    // アルゴリズム側へ事前情報を渡す
    // ========================================================

    std::string settingJson =
        modelJsonToString(
            setting->toJson());

    loadPreMatchInfo(settingJson);

    // ========================================================
    // 試合設定
    // ========================================================

    auto daySeconds =
        setting->getDaySeconds();

    auto daySteps =
        setting->getDaySteps();

    (void)daySeconds;

    std::cout
        << "[INIT] Days: "
        << daySteps.size()
        << std::endl;

    std::cout
        << "[INIT] Starts at: "
        << setting->getStartsAt()
        << std::endl;

    // ========================================================
    // Agent情報
    // ========================================================

    auto agents =
        setting->getAgents();

    std::cout
        << "[INIT] Agents: "
        << agents.size()
        << std::endl;

    // ========================================================
    // Agent登録用配列
    // ========================================================
    //
    // [修正] 以前はここで全Agentを一律で巡回車(_0)にしていたため、
    // 補給車が0台になり、燃料切れした巡回車がその後ずっと足止め
    // されたままになる不具合があった(AgentKindPlanner.hのdecideAgentKinds
    // 自体はincludeされていたが、呼び出されていなかった)。
    // ここでdecideAgentKindsを実際に呼び出し、その結果を提出する。

    std::vector<int> agentKindValues =
        decideAgentKindsByDemand(
            (int)agents.size(),
            fuelLemit,
            Cell,        // loadPreMatchInfo で読み込んだマップ
            daySteps);   // すぐ上で setting から取得したもの

    // [UPGRADE R3] POSITION-AWARE TANKER IDENTITY: rewrite WHICH agents are
    // tankers by geometry (nearest to the spot centroid), keeping the DEMAND-
    // driven COUNT from decideAgentKindsByDemand. The old code blindly used
    // the last-K indices regardless of start positions.
    // NOTE: setting->getAgents() = vector<int32_t> of START CELLS.
    {
        int numSupply = 0;
        for(int k : agentKindValues) if(k == 1) ++numSupply;

        const std::vector<int32_t>& startCells =
            agents; // start cells (row-major ids)

        if(numSupply > 0
            && startCells.size() == agentKindValues.size()
            && !pos.empty())
        {
            std::vector<int> geo =
                chooseTankerIndices(
                    (int)agents.size(),
                    numSupply,
                    std::vector<int>(startCells.begin(), startCells.end()),
                    pos,
                    Height_Width);

            if((int)geo.size() == (int)agents.size())
            {
                int geoCnt = 0;
                for(int k : geo) if(k == 1) ++geoCnt;

                if(geoCnt == numSupply)
                {
                    std::cout
                        << "[INIT] Position-aware tanker selection active"
                        << std::endl;

                    agentKindValues = geo;
                }
            }
        }
    }
    std::cout
        << "[INIT] Agent kinds: ";

    for (size_t i = 0;
         i < agentKindValues.size();
         ++i)
    {
        std::cout
            << (agentKindValues[i] == 1
                    ? "S"
                    : "P");
    }

    std::cout
        << " (P=巡回車 / S=補給車)"
        << std::endl;

    std::vector<
        std::shared_ptr<
            org::openapitools::client::model::AgentKind>>
        agentKinds;

    for (size_t i = 0;
         i < agents.size();
         ++i)
    {
        auto kind0 =
            std::make_shared<
                org::openapitools::client::model::AgentKind>();

        kind0->setValue(
            agentKindValues[i] == 1
                ? org::openapitools::client::model::AgentKind::eAgentKind::_1
                : org::openapitools::client::model::AgentKind::eAgentKind::_0);

        agentKinds.push_back(
            kind0);
    }

    // ========================================================
    // /agent に提出 — [UPGRADE R2a] RETRY LOOP
    // The kind window closes seconds after match activation: a lost kinds
    // POST forces server-default kinds (all-patrol) — usually fatal on
    // fuel-tight boards (client plans its own split, server runs another).
    // Old code WARNed once and continued. Retry aggressively within a short
    // bounded window, then fall back to a SAFE all-patrol plan acknowledgement.
    // ========================================================

    bool kindsOk = false;
    {
        const int KIND_RETRY_MAX = 5;
        for (int attempt = 1;
             attempt <= KIND_RETRY_MAX && !kindsOk;
             ++attempt)
        {
            try
            {
                class2->proconApiSubmitAgentKinds(
                          agentKinds,
                          token,
                          boost::none)
                    .get();

                std::cout
                    << "[INIT] Agent registration: OK (attempt "
                    << attempt
                    << ")"
                    << std::endl;

                kindsOk = true;
            }
            catch (const std::exception &e)
            {
                std::cerr
                    << "[WARN] Agent submission attempt "
                    << attempt
                    << " failed: "
                    << e.what()
                    << std::endl;

                if (attempt < KIND_RETRY_MAX)
                {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(
                            500 * attempt));
                }
            }
        }

        if (!kindsOk)
        {
            std::cerr
                << "[ERROR] Agent kinds NOT registered after "
                << KIND_RETRY_MAX
                << " attempts — server defaults may apply"
                << std::endl;
        }
    }

    // ========================================================
    // 試合開始待機
    // ========================================================

    auto state =
        waitForMatchStart(
            class3,
            token);

    if (!state)
    {
        std::cerr
            << "[ERROR] Failed to wait for match start."
            << std::endl;

        return 1;
    }

    int currentDay =
        state->getDay();

    // ========================================================
    // Dayループ
    // ========================================================

    while (
        currentDay >= 0 &&
        currentDay <
            static_cast<int>(
                daySteps.size()))
    {
        // ====================================================
        // Day表示
        // ====================================================

        std::cout
            << std::endl
            << "----------------------------------------"
            << std::endl
            << " Day "
            << currentDay
            << std::endl
            << "----------------------------------------"
            << std::endl;

        // ====================================================
        // 最新MatchState取得
        // ====================================================

        std::cout
            << "[STATE] Getting match state..."
            << std::endl;

        for (int attempt = 1;; ++attempt)
        {
            try
            {
                state =
                    class3->proconApiGetMatchState(
                              token,
                              boost::none)
                        .get();

                if (state)
                    break;
            }
            catch (const std::exception &e)
            {
                std::cerr
                    << "[RETRY] Match state failed ("
                    << attempt
                    << "): "
                    << e.what()
                    << std::endl;
            }

            if (attempt >= 50)
                break;

            std::this_thread::sleep_for(
                std::chrono::milliseconds(200));
        }

        if (!state)
        {
            std::cerr
                << "[ERROR] Failed to get match state."
                << std::endl;

            return 1;
        }

        // ====================================================
        // Day番号確認
        // ====================================================

        currentDay =
            state->getDay();

        // ====================================================
        // MatchState → DailyInfo
        // ====================================================

        std::string stateJson =
            modelJsonToString(
                state->toJson());

        loadDailyInfo(
            stateJson);

        // ====================================================
        // グラフ再構築
        // ====================================================

        Move_jodgment(
            Cost,
            Height_Width,
            graph,
            Fuel);

        // ====================================================
        // 行動計画作成
        // ====================================================

        std::cout
            << "[PLAN] Planning..."
            << std::endl;

        auto planResult =
            planAllAgentsDayWithSupply();

        std::cout
            << "[PLAN] Planning completed."
            << std::endl;

        int collectedToday = 0;
        int totalStocks = 0;

        for (size_t i = 0; i < stocks.size(); ++i)
        {
            collectedToday += (maxStocks[i] - stocks[i]);
            totalStocks += maxStocks[i];
        }

        std::cout
            << "[INFO] Day "
            << currentDay
            << ": うどん回収数(計画上) = "
            << collectedToday
            << " / "
            << totalStocks
            << " 個中"
            << " (これまでに一度でも獲得した系列数 = "
            << brandsCollectedEver.size()
            << ")"
            << std::endl;

        auto patrolPlans =
            planResult.first;

        auto supplyPlans =
            planResult.second;

        // ====================================================
        // API用Action配列
        // ====================================================

        /*
         * actions[i]
         *
         *   API上の元のAgent番号 i に対応するAction
         *
         * actionRoutes[i]
         *
         *   actions[i]を生成したroute
         *
         * Patrol / Supply のアルゴリズム上のAgent番号と
         * API上のAgent番号は異なる可能性があるため、
         * originalIndexで管理する。
         */

        std::vector<
            std::vector<int32_t>>
            actions(
                agents.size());

        std::vector<
            std::vector<int>>
            actionRoutes(
                agents.size());

        // ====================================================
        // 巡回Agent
        // ====================================================

        for (const auto &plan :
             patrolPlans)
        {
            int algorithmIndex =
                plan.agentIndex;

            int originalIndex =
                PatrolOrigIndex[algorithmIndex];

            std::vector<int> encoded =
                encodeActions(
                    plan.route,
                    plan.waitLog,
                    plan.remSteps,
                    Height_Width);

            // ------------------------------------------------
            // 詳細ログ
            // ------------------------------------------------

            if (VERBOSE)
            {
                std::cout
                    << "[Patrol] "
                    << "algorithmIndex="
                    << algorithmIndex
                    << " originalIndex="
                    << originalIndex
                    << " route="
                    << plan.route.size()
                    << " waitLog="
                    << plan.waitLog.size()
                    << " remSteps="
                    << plan.remSteps
                    << " encoded="
                    << encoded.size()
                    << std::endl;
            }

            std::cout
                << "[FUEL] Patrol originalIndex="
                << originalIndex
                << " pos "
                << Agents[algorithmIndex]
                << " -> "
                << plan.pos
                << " / fuel "
                << AgentFuel[algorithmIndex]
                << " -> "
                << plan.remFuel
                << (plan.stuckForFuel
                        ? " [STUCK-FOR-FUEL]"
                        : "")
                << std::endl;

            actions[originalIndex] =
                std::vector<int32_t>(
                    encoded.begin(),
                    encoded.end());

            actionRoutes[originalIndex] =
                plan.route;
        }

        // ====================================================
        // 補給Agent
        // ====================================================

        for (const auto &plan :
             supplyPlans)
        {
            int algorithmIndex =
                plan.supplyIndex;

            int originalIndex =
                SupplyOrigIndex[algorithmIndex];

            std::vector<int> encoded =
                encodeActions(
                    plan.route,
                    plan.waitLog,
                    plan.remSteps,
                    Height_Width);

            // ------------------------------------------------
            // 詳細ログ
            // ------------------------------------------------

            if (VERBOSE)
            {
                std::cout
                    << "[Supply] "
                    << "algorithmIndex="
                    << algorithmIndex
                    << " originalIndex="
                    << originalIndex
                    << " route="
                    << plan.route.size()
                    << " waitLog="
                    << plan.waitLog.size()
                    << " remSteps="
                    << plan.remSteps
                    << " encoded="
                    << encoded.size()
                    << std::endl;
            }

            std::cout
                << "[FUEL] Supply originalIndex="
                << originalIndex
                << " pos "
                << SupplyAgents[algorithmIndex]
                << " -> "
                << plan.pos
                << " / remSteps残り = "
                << plan.remSteps
                << std::endl;

            actions[originalIndex] =
                std::vector<int32_t>(
                    encoded.begin(),
                    encoded.end());

            actionRoutes[originalIndex] =
                plan.route;
        }

        // ====================================================
        // Action実消費ステップ数確認
        // [UPGRADE R1a] salvage instead of fail-hard
        // ====================================================

        for (size_t i = 0;
             i < actions.size();
             ++i)
        {
            // ------------------------------------------------
            // route存在確認
            // ------------------------------------------------

            if (actionRoutes[i].empty())
            {
                std::cerr
                    << "[WARN] Agent "
                    << i
                    << " has no route — salvaging to full-day wait"
                    << std::endl;

                // [UPGRADE R1a] empty route = full-day WAIT (legal, preserves
                // fuel/position). Old code failed the ENTIRE team.
                actions[i] =
                    std::vector<int32_t>{
                        (int32_t)(-daySteps[currentDay])};

                continue;
            }

            // ------------------------------------------------
            // 実消費ステップ数計算
            // ------------------------------------------------

            int totalSteps =
                totalStepsOf(
                    actionRoutes[i],
                    actions[i],
                    Cost,
                    Height_Width);

            // ------------------------------------------------
            // dayStepsとの比較 → SALVAGE on mismatch
            // ------------------------------------------------

            if (
                totalSteps !=
                daySteps[currentDay])
            {
                std::cerr
                    << "[WARN] Agent "
                    << i
                    << " uses "
                    << totalSteps
                    << " steps, expected "
                    << daySteps[currentDay]
                    << " — salvaging (truncate+pad)"
                    << std::endl;

                // [UPGRADE R1a] truncate the action prefix that fits within
                // daySteps, pad the remainder with one wait, submit an
                // exactly-daySteps body. Old code failed the entire team
                // (fail-hard return 1 => plan reject => day freeze).
                vector<int> salv =
                    salvageToExactSteps(
                        actionRoutes[i],
                        vector<int>(actions[i].begin(), actions[i].end()),
                        daySteps[currentDay],
                        Cost,
                        Height_Width);

                actions[i] =
                    std::vector<int32_t>(
                        salv.begin(),
                        salv.end());

                totalSteps =
                    totalStepsOf(
                        actionRoutes[i],
                        salv,
                        Cost,
                        Height_Width);
            }

            std::cout
                << "[AGENT "
                << i
                << "] "
                << actions[i].size()
                << " actions / "
                << totalSteps
                << " steps"
                << std::endl;
        }

        // ====================================================
        // Action検証失敗 →不再 fail-hard: every agent now sums to
        // daySteps exactly (post-salvage). Recheck once defensively.
        // ====================================================

        for (size_t i = 0;
             i < actions.size();
             ++i)
        {
            int totalSteps =
                totalStepsOf(
                    actionRoutes[i],
                    actions[i],
                    Cost,
                    Height_Width);

            if (totalSteps !=
                daySteps[currentDay])
            {
                std::cerr
                    << "[ERROR] Agent "
                    << i
                    << " still invalid after salvage ("
                    << totalSteps
                    << " vs "
                    << daySteps[currentDay]
                    << ") — forcing full-day wait"
                    << std::endl;

                actions[i] =
                    std::vector<int32_t>{
                        (int32_t)(-daySteps[currentDay])};
            }
        }

        // ====================================================
        // Action送信 — [UPGRADE R2b] RETRY, then all-WAIT fallback
        // Practice/self-paced servers only advance a day after a VALID
        // submit lands; a dropped POST strand the client at "Waiting for
        // Day N+1" forever. Retry, and if the network keeps failing, send
        // an all-WAIT body (legal: preserves fuel/positions, frees the day).
        // ====================================================
        bool sentOk = false;
        for (int attempt = 1; attempt <= 3 && !sentOk; ++attempt)
        {
            try
            {
                    class4->proconApiSubmitActions(
                              actions,
                              boost::none,
                              token)
                        .get();
                std::cout
                    << "[SEND] Actions submitted successfully (attempt "
                    << attempt
                    << ")"
                    << std::endl;
                sentOk = true;
            }
            catch (const std::exception &e)
            {
                std::cerr
                    << "[WARN] Actions submission attempt "
                    << attempt
                    << " failed: "
                    << e.what()
                    << std::endl;

                if (attempt == 3)
                {
                    // final fallback: all-WAIT for every agent
                    std::cerr
                        << "[WARN] Falling back to all-WAIT body"
                        << std::endl;

                    std::vector<
                        std::vector<int32_t>>
                        waits(
                            agents.size());

                    for (size_t w = 0;
                         w < waits.size();
                         ++w)
                        waits[w] =
                            {(int32_t)(-daySteps[currentDay])};

                    try
                    {
                        class4->proconApiSubmitActions(
                                  waits,
                                  boost::none,
                                  token)
                            .get();
                        std::cout
                            << "[SEND] all-WAIT fallback submitted"
                            << std::endl;
                    }
                    catch (const std::exception &e2)
                    {
                        std::cerr
                            << "[ERROR] all-WAIT fallback also failed: "
                            << e2.what()
                            << std::endl;
                    }
                }
                else
                {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds(
                            1000 * attempt));
                }
            }
        }

        // ====================================================
        // [UPGRADE R4a] Traffic observation & next-day prediction
        // (see proton37-main/TrafficPredictP37.h). Count OUR road stops
        // from the submitted body (WAIT steps on road cells + road legs),
        // record opponents' parked positions, then predict tomorrow's
        // road status for estimateNextDay's rollout graph.
        // ====================================================
        {
            const int mapN =
                (int)Cost.size() * Height_Width;

            std::vector<long long> ownStops(
                mapN, 0);

            for (size_t i = 0;
                 i < actions.size();
                 ++i)
            {
                size_t routeIdx = 0;

                for (int32_t a : actions[i])
                {
                    if (a < 0)
                    {
                        // WAIT on the current route cell
                        if (!actionRoutes[i].empty()
                            && routeIdx < actionRoutes[i].size())
                        {
                            int cell =
                                actionRoutes[i][routeIdx];

                            if (cell >= 0
                                && cell < mapN)
                                ownStops[cell] +=
                                    (-a);
                        }
                    }
                    else
                    {
                        if (routeIdx + 1 >= actionRoutes[i].size())
                            break;

                        int from =
                            actionRoutes[i][routeIdx];

                        if (from >= 0 && from < mapN)
                        {
                            int row =
                                from / Height_Width;
                            int col =
                                from % Height_Width;

                            // moving OFF a road cell contributes a stop
                            // step under the traffic rule
                            if (row >= 0
                                && row < (int)Cost.size()
                                && col < (int)Cost[row].size()
                                && Cell[row][col] == 1)
                                ownStops[from] += 1;
                        }

                        ++routeIdx;
                    }
                }
            }

            // opponents parked today (positions from the last state)
            std::map<int, long long> oppStops;

            for (const auto& o : others)
            {
                for (const auto& ag : o.agents)
                {
                    if (ag.pos >= 0
                        && ag.pos < mapN)
                        oppStops[ag.pos] += 1;
                }

                trafficPred.noteTeams(
                    1 + (int)others.size());
            }

            trafficPred.observeToday(
                currentDay,
                ownStops,
                oppStops,
                mapN);

            std::vector<int> overlay =
                trafficPred.predictAll(
                    flattenRoadStatus(),
                    mapN);

            predictedRoadOverlay =
                overlay;

            int changed = 0;

            for (int c = 0;
                 c < mapN && c < (int)overlay.size();
                 ++c)
            {
                int cur =
                    flattenRoadStatus()[c];

                if (cur != overlay[c])
                    ++changed;
            }

            std::cout
                << "[TRAFFIC] next-day overlay: "
                << changed
                << "/"
                << mapN
                << " cells re-predicted"
                << std::endl;
        }

        // ====================================================
        // 最終Day判定
        // ====================================================

        if (
            currentDay ==
            static_cast<int>(
                daySteps.size()) -
                1)
        {
            break;
        }

        // ====================================================
        // 次のDayまで待機
        // ====================================================

        state =
            waitForNextDay(
                class3,
                token,
                currentDay);

        if (!state)
        {
            std::cerr
                << "[ERROR] Failed to wait for next day."
                << std::endl;

            return 1;
        }

        currentDay =
            state->getDay();
    }

    // ========================================================
    // 試合終了
    // ========================================================

    std::cout
        << std::endl
        << "========================================"
        << std::endl
        << "        MATCH FINISHED"
        << std::endl
        << "========================================"
        << std::endl;

    return 0;
}
