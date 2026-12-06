#ifndef DAILY_INFO_H
#define DAILY_INFO_H
#include <string>
#include <vector>
#include <iostream>
#include "json.hpp" // nlohmann/json 単一ヘッダ版 (https://github.com/nlohmann/json, MITライセンス)
#include "Mapinfomation.h"
#include "PreMatchInfo.h" // maxStocks(在庫の毎日補充)を使うため、先に読み込んでおく前提

using nlohmann::json;
using namespace std;

// ============================================================
// 「第37回大会 競技部門「ヘキサうどん」のフォーマットについて」のうち、
// 各日フォーマット(その日の試合情報。日ごとに受け取る。初日はday=0)を
// パースするファイル。試合開始前フォーマット(PreMatchInfo.h)を
// 先に読み込んでいることが前提です(maxStocksを使うため)。
//
// [重要] JSONの"day"は初日が0から始まる規約ですが、既存コード
// (Routeallagents.h/SupplyRouteAStar.hのdaySteps[day-1]等)は「初日=1」という
// 1始まりの規約で書かれているため、ここで+1して変換しています
// (既存コード側は変更していません)。
//
// [重要・まだ対応していないこと]
// 1. エージェント種別(巡回車/補給車)を「決める・提出する」処理:
//    試合開始前フォーマットの"agents"は座標のみで、種別はチームが試合開始前に
//    決めて別途提出するものです(競技部門のご案内より。指定後は試合終了まで
//    変更不可)。何台を補給車にするか、といった判断はこのファイルの範囲外です。
// 2. 行動計画を提出用の1つの配列にまとめる処理:
//    Routeallagents.h(巡回車)とSupplyRouteAStar.h(補給車)は別々の配列で
//    結果を返しますが、提出時は元の"agents"の並び順(=AgentKindの並び)で
//    1つの配列にする必要があります。PatrolOrigIndex/SupplyOrigIndexに
//    元の位置を記録しているので、並べ替え自体はこれらを使えば可能ですが、
//    その処理(ActionEncoder.hの拡張)はまだ実装していません。
// ============================================================

long long endsAt = 0; // その日の回答受付終了時刻(UNIX TIME)。"endsAt"

// 各日フォーマットの"agents"(自チーム)は、元の"agents"配列と同じ順番・同じ
// 要素数で与えられます。AgentKind[i]はi番目のエージェントの種別
// (0:巡回車, 1:補給車)。
vector<int> AgentKind;
// Agents[i](巡回車、Mapinfomation.h)が元の並び(AgentKind)の何番目だったかを
// 記録する配列。SupplyOrigIndexも同様(補給車側)。行動計画を提出する際、
// Routeallagents.h/SupplyRouteAStar.hが別々に計算した結果を元の順番へ
// 並べ直すために使う想定(この並べ替え自体はまだ実装していません)。
vector<int> PatrolOrigIndex;
vector<int> SupplyOrigIndex;

// 他チームの情報(各日フォーマットの"others")。現在の探索ロジック
// (Routeallagents.h/SupplyRouteAStar.h)では使っていませんが、取りこぼさない
// ように保持しておきます。
struct OtherTeamAgent{ int kind = -1; int pos = -1; int fuel = -1; };
struct OtherTeamInfo{ int id = -1; vector<OtherTeamAgent> agents; };
vector<OtherTeamInfo> others;

// 各日開始時の試合情報フォーマットをパースする(日ごとに呼ぶ)。
inline void loadDailyInfo(const string& jsonText){
    json j = json::parse(jsonText);

    endsAt = j.at("endsAt").get<long long>();
    day    = j.at("day").get<int>() + 1; // 0始まり -> 1始まりに変換

    // その日の開始時点でスポットの在庫を最大値まで補充する
    // (競技部門のご案内: 「スポットの在庫は各日の開始時に最大在庫数まで補充されます」)。
    stocks = maxStocks;

    Agents.clear(); AgentFuel.clear(); PatrolOrigIndex.clear();
    SupplyAgents.clear(); SupplyOrigIndex.clear();
    AgentKind.clear();

    const json& agentsJson = j.at("agents");
    for(size_t i = 0; i < agentsJson.size(); i++){
        int kind = agentsJson[i].at("kind").get<int>();
        int p    = agentsJson[i].at("pos").get<int>();
        int fuel = agentsJson[i].at("fuel").get<int>();
        AgentKind.push_back(kind);
        if(kind == 0){ // 巡回車
            Agents.push_back(p);
            AgentFuel.push_back(fuel);
            PatrolOrigIndex.push_back((int)i);
        } else { // 補給車
            SupplyAgents.push_back(p);
            SupplyOrigIndex.push_back((int)i);
        }
    }

    others.clear();
    if(j.contains("others")){
        for(const auto& o : j.at("others")){
            OtherTeamInfo info;
            info.id = o.at("id").get<int>();
            for(const auto& a : o.at("agents")){
                OtherTeamAgent oa;
                oa.kind = a.at("kind").get<int>();
                oa.pos  = a.at("pos").get<int>();
                oa.fuel = a.at("fuel").get<int>();
                info.agents.push_back(oa);
            }
            others.push_back(info);
        }
    }

    if(j.contains("traffics")){
        for(const auto& t : j.at("traffics")){
            int p = t.at("pos").get<int>();
            int status = t.at("status").get<int>();
            int row = p / Height_Width, col = p % Height_Width;
            if(row >= 0 && row < (int)RoadStatus.size() && col >= 0 && col < (int)RoadStatus[0].size()){
                RoadStatus[row][col] = status;
            }
        }
    }

    // 道路状況が変わった可能性があるので、コストを再計算しておく
    CelltoCost(Cell, Cost, RoadStatus);
    CellFuel(Cell, Fuel);
}

#endif
