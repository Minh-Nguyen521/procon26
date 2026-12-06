#ifndef Mapinfomation_HPP
#define Mapinfomation_HPP
#include <iostream>
#include <vector>
#include <set>
using namespace std;

/*プロコンのサーバから与えられるデータをどこかで受けとってここでプログラムで使えるデータに変換できたらいいな*/
/*日が変わるごとにサーバから地形タイプが道路の場合日毎に道路に対応するデータが与えられるため呼び出し*/
/*マップの縦と横の大きさを定義*/
// [修正] "int const Height_Width" だと、Graph.h側の "extern int Height_Width;"
// (constが付いていない)と型が食い違ってしまうため const を外した。
// (constのままにしたい場合は、Graph.h側の宣言も extern const int に合わせる必要がある)
int Height_Width = 8;
// [並列化] 計画づくりの途中で書き換える変数には thread_local を付けている。
// thread_local を付けた変数は、スレッドごとに別々の値を持つ(多試行探索を複数スレッドで
// 同時に動かしても、お互いの在庫や燃料の計算が混ざらないようにするため)。
// 新しいスレッドでは初期値から始まるので、使う前に必ず今日の値を写すこと
// (SupplyRouteAStar.h の planAllAgentsDayWithSupply() が行っている)。
thread_local int day = 1;/*日にちを記録(本当は別のところ)*/
vector<int> dayseconds = {5,5,5,10};
vector<int> daySteps = {50,100,150,200};

/*マップの各セルの地形タイプを記憶するための配列*/
/*値を設定(0：平地 1：道路 2：山地 3：池)とする*/
vector<vector<int>> Cell = {
    {1, 1, 1, 1, 2, 2, 2, 2},
    {1, 1, 1, 1, 2, 2, 2, 2},
    {1, 1, 1, 1, 2, 2, 2, 2},
    {1, 1, 1, 1, 2, 2, 2, 2},
    {1, 1, 1, 1, 2, 2, 2, 2},
    {1, 1, 1, 1, 2, 2, 2, 2},
    {1, 1, 1, 1, 2, 2, 2, 2},
    {1, 1, 1, 1, 2, 2, 2, 2}
};

// サーバから道路状況が送られてきたら、この配列を毎日更新してからCelltoCostを呼び直す想定。
vector<vector<int>> RoadStatus(Height_Width, vector<int>(Height_Width, 0)); // 0=順調で初期化

/*マップのコストを保存するための配列を初期化*/
vector<vector<int>> Cost(Height_Width, vector<int> (Height_Width,0));
/*マップの地形タイプの配列からコストに変換して配列に保存する関数*/
// [UPGRADE R1b] non-square maps: iterate the ACTUAL array extents (rows=
// map height, cols = map width), never the shared Height_Width scalar —
// the old loops silently skipped rows (H>W) or ran off the end (H<W).
inline void CelltoCost(vector<vector<int>>& Cell, vector<vector<int>>& Cost, const vector<vector<int>>& RoadStatus){
    for(size_t i = 0; i < Cell.size(); i++){
        for(size_t j = 0; j < Cell[i].size(); j++){
           if(Cell[i][j] == 0){        // 平地
            Cost[i][j] = 2;
           }
           else if(Cell[i][j] == 1){ 
                switch(RoadStatus[i][j]){
                    case 0: Cost[i][j] = 1; break; // 順調
                    case 1: Cost[i][j] = 2; break; // 混雑
                    case 2: Cost[i][j] = 4; break; // 渋滞
                    default: Cost[i][j] = 1; break;
                }
           }
           else if(Cell[i][j] == 2){   // 山地
                Cost[i][j] = 3;
           }
           else {                       // 池など進入不可
                Cost[i][j] = -1;
           }
        }
    }
}

vector<vector<int>> Fuel(Height_Width, vector<int> (Height_Width,0));/*マップの燃料を保存する*/
inline void CellFuel(vector<vector<int>>& Cell, vector<vector<int>>& Fuel){
    // [UPGRADE R1b] non-square maps: actual extents (see CelltoCost).
    for(size_t i = 0; i < Cell.size(); i++){
        for(size_t j = 0; j < Cell[i].size(); j++){
            if(Cell[i][j] == 0){
                Fuel[i][j] = 1;
            }
            else if(Cell[i][j] == 1){
                Fuel[i][j] = 2;
            }
            else if(Cell[i][j] == 2){
                Fuel[i][j] = 2;
            }
            else{
                Fuel[i][j] = -1;
            }
        }
    }
}

/*エージェントの与えられる1次元の座標を2次元に変換&記憶*/
thread_local vector<int> Agents = {4,12,20,28}; // 巡回車の開始位置(1次元座標)
vector<vector<int>> AgentsPoint(Height_Width, vector<int> (Height_Width,0));
inline void Agent_coordinate(vector<int>& Agents, vector<vector<int>>& AgentsPoint){
    for(size_t i = 0; i < Agents.size(); i++){ // [修正] int同士の符号なし比較警告を解消(size_tに変更)
        int row = Agents[i] / Height_Width;
        int col = Agents[i] % Height_Width; // [RECT-FIX] stride = width (matches server cell ids)

        AgentsPoint[row][col] = 1;
    }
}

// [注記] 紛らわしいので明記: "pos" は巡回車ではなく、うどんスポット側の座標です。
// pos[k] / Brand[k] / stocks[k] の3つが同じ添字kで1つのスポットの
// (位置・系列・在庫)を表します(巡回車の座標は上の "Agents" の方)。
vector<int> Brand = {0,1,0,1};
vector<int> pos = {1,9,17,25};
thread_local vector<int> stocks = {4,1,1,3};

/*巡回車の燃料上限を定義*/
int fuelLemit = 20;

// [追加] 以下はまだこのファイルに存在しなかったが、Routeallagents.h/SupplyRouteAStar.hで
// 必要になるため、わかりやすいプレースホルダーとして追加しました。実際の値に置き換えてください。

// 補給車の開始位置。Agentsは巡回車専用にしたので、補給車は別配列にしています
// (現状は仮の値です。台数・位置ともに実際のデータに差し替えてください)。
thread_local vector<int> SupplyAgents = {0};

// 巡回車ごとの「その日の開始時点での残り燃料」。dayが2以降は前日終了時点の値を
// 別途保存しておいて、ここに反映する想定(このファイル単体では日をまたいだ保持はできない)。
// 初期値としてはとりあえず全車fuelLemit(満タン)にしている。
thread_local vector<int> AgentFuel(Agents.size(), fuelLemit);

// これまでの試合全体で1回でも獲得した系列(Brand)の集合。dayをまたいで呼び出し側が
// 保持し続ける必要がある値(dayと同じく「本当は別のところ」で管理すべきもの)。
thread_local set<int> brandsCollectedEver;

#endif
