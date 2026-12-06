#ifndef PRE_MATCH_INFO_H
#define PRE_MATCH_INFO_H
#include <string>
#include <vector>
#include <iostream>
#include "json.hpp" // nlohmann/json 単一ヘッダ版 (https://github.com/nlohmann/json, MITライセンス)
#include "Mapinfomation.h"

using nlohmann::json;
using namespace std;

// ============================================================
// 「第37回大会 競技部門「ヘキサうどん」のフォーマットについて」のうち、
// 試合開始前フォーマット(マップ構成。試合を通じて1回だけ受け取る)を
// パースするファイル。
//
// このフォーマット特有の値(Mapinfomation.hには元々無かったもの)は
// Mapinfomation.h自体を書き換えず、このファイルの中だけに持たせています。
// 各日フォーマット(DailyInfo.h)は、ここで読み込んだ値(maxStocks等)に
// 依存するため、必ずこのファイルを先に読み込んでください
// (DailyInfo.hはこのファイルをincludeしています)。
//
// [重要・まだ対応していないこと]
// 正方形でないマップ: Graph.h(Move_jodgment)をはじめ、SupplyRouteAStar.h/
// ActionEncoder.h/Routeallagents.hはHeight_Widthという1つの値を縦・横共通で
// 使っており、正方形のマップしか正しく扱えません。実際のフォーマットでは
// height/widthは別々の値になり得るため(8〜32セルの範囲で個別に決まる)、
// height!=widthのマップが来るとこれらのファイルは正しく動作しません。
// loadPreMatchInfoは、その場合にその場でわかるよう警告を出すだけに
// 留めています。正しく対応するには、Height_Widthに依存している箇所すべてを
// 縦(Height)・横(Width)別々の値に直す必要があります。
// ============================================================

long long startsAt = 0;   // 試合開始時刻(UNIX TIME)。"startsAt"
int players         = 0;  // 参加プレイヤー(チーム)数。"players"
int busyThreshold   = 0;  // 混雑基準値。"busyThreshold"
int jammedThreshold = 0;  // 渋滞基準値。"jammedThreshold"

// マップの縦(height)・横(width)。既存のHeight_Width(Mapinfomation.h)は
// 「正方形のマップ」を前提に縦・横共通で使っている値なので、別に保持する。
int MapHeight = 8;
int MapWidth  = 8;

// 各スポットの「最大在庫数」。スポットの在庫は毎日開始時にこの値まで補充される
// (競技部門のご案内より)ため、日々のプランニングで減っていくstocks(Mapinfomation.h)
// とは別に保持しておく必要がある(補充自体はDailyInfo.hのloadDailyInfoが行う)。
vector<int> maxStocks;

// 試合開始前フォーマットの"agents"は座標のみで、種別(巡回車/補給車)はまだ
// 決まっていません(種別はチームが決めて別途提出するもので、このファイル単体では
// 決定できません)。決定するまではこちらに座標だけ保持します。
vector<int> InitialAgentPositions;

// Cell/RoadStatus/Cost/Fuel/AgentsPoint(すべてMapinfomation.h)を、
// 実際のマップサイズに合わせて作り直す。
// (デフォルトの8x8のままだと、それより大きい/小さいマップで範囲外アクセスになる)
inline void resizeMapArrays(int height, int width){
    Cell.assign(height, vector<int>(width, 0));
    RoadStatus.assign(height, vector<int>(width, 0));
    Cost.assign(height, vector<int>(width, 0));
    Fuel.assign(height, vector<int>(width, 0));
    AgentsPoint.assign(height, vector<int>(width, 0));
}

// 試合開始前のマップ構成フォーマットをパースする(試合を通じて1回だけ呼ぶ)。
inline void loadPreMatchInfo(const string& jsonText){
    json j = json::parse(jsonText);

    startsAt   = j.at("startsAt").get<long long>();
    dayseconds = j.at("daySeconds").get<vector<int>>();
    daySteps   = j.at("daySteps").get<vector<int>>();

    MapHeight = j.at("map").at("height").get<int>();
    MapWidth  = j.at("map").at("width").get<int>();
    if(MapHeight != MapWidth){
        cerr << "[PreMatchInfo] 警告: マップが正方形ではありません(height=" << MapHeight
             << ", width=" << MapWidth << ")。Graph.h等はHeight_Widthという1つの値で"
             << "縦・横を共有しているため、このままでは正しく動作しません。" << endl;
    }
    Height_Width = MapWidth;  // [RECT-FIX] stride for cell ids = WIDTH
                              // (server cell id = row*width + col)
    resizeMapArrays(MapHeight, MapWidth);

    vector<vector<int>> cellsJson = j.at("map").at("cells").get<vector<vector<int>>>();
    for(int i = 0; i < MapHeight; i++){
        for(int k = 0; k < MapWidth; k++){
            Cell[i][k] = cellsJson[i][k];
        }
    }

    pos.clear(); Brand.clear(); stocks.clear(); maxStocks.clear();
    for(const auto& s : j.at("spots")){
        Brand.push_back(s.at("brand").get<int>());
        pos.push_back(s.at("pos").get<int>());
        int st = s.at("stocks").get<int>();
        stocks.push_back(st);
        maxStocks.push_back(st);
    }

    // [注意] 種別(巡回車/補給車)はまだ決まっていないため、Agents/SupplyAgentsは
    // ここでは更新しない。種別を決めて提出した後、その内容に応じて
    // 別途Agents/SupplyAgentsへ振り分けてください。
    InitialAgentPositions = j.at("agents").get<vector<int>>();

    fuelLemit       = j.at("fuelLimits").get<int>();
    players         = j.value("players", 0);
    busyThreshold   = j.value("busyThreshold", 0);
    jammedThreshold = j.value("jammedThreshold", 0);

    CelltoCost(Cell, Cost, RoadStatus);
    CellFuel(Cell, Fuel);
}

#endif
