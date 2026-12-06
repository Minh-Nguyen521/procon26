// 5ファイル(Mapinfomation.h / Graph.h / Dijkstra.h / Routeallagents.h /
// SupplyRouteAStar.h / ActionEncoder.h)を実際に連携させて動かす統合テストです。
//
// 検証していること:
//   1. 燃料切れ(stuckForFuel)が実際に発生し、A*による補給車の救助で
//      復帰できること(シナリオ1: 極端に燃料が少ない巡回車を用意して強制発生させる)
//   2. 複数の巡回車・複数のスポット・複数の補給車が絡む、やや複雑な状況でも
//      壊れずに動き、行動計画配列がルール通り(daySteps分ちょうど、隣接セルのみ移動)
//      になること(シナリオ2)
//
// ビルド例:
//   g++ -std=c++14 -pedantic-errors -Wall -Wextra -Werror=return-type test_integration.cpp -o test_integration
#include <iostream>
#include <vector>
#include "GraphType.h"
#include "Mapinfomation.h"
#include "Graph.h"
#include "Dijkstra.h"
#include "Routeallagents.h"
#include "SupplyRouteAStar.h"
#include "ActionEncoder.h"

using namespace std;

vector<vector<Edge>> graph; // extern実体

void printRoute(const vector<int>& route){
    for(size_t i = 0; i < route.size(); i++){
        cout << route[i];
        if(i + 1 < route.size()) cout << "->";
    }
}

int main(){
    int failCount = 0;

    // 盤面は毎シナリオ共通(デフォルトのCellレイアウト: 列0-3=道路・順調, 列4-7=山地)。
    for(int i = 0; i < Height_Width; i++){
        for(int j = 0; j < Height_Width; j++){
            Cell[i][j] = (j < 4) ? 1 : 2;
            RoadStatus[i][j] = 0;
        }
    }
    CelltoCost(Cell, Cost, RoadStatus);
    CellFuel(Cell, Fuel);
    Move_jodgment(Cost, Height_Width, graph, Fuel);

    cout << "=== シナリオ1: 燃料切れ->A*補給車による救助->再開 を強制的に発生させる ===" << endl;
    {
        Agents = {4};              // 巡回車1台。row0,col4(山地)からスタート
        pos = {1};                 // スポット1件。row0,col1(道路)
        stocks = {5};
        Brand = {0};
        SupplyAgents = {0};        // 補給車1台。row0,col0(道路)からスタート
        AgentFuel.assign(Agents.size(), 1); // [重要] 山地からの移動は燃料2必要 -> 燃料1では1歩も動けない
        daySteps = {30};
        day = 1;
        brandsCollectedEver.clear();

        set<int> collectedToday;
        vector<SupplyDayPlan> supplyPlans;
        for(size_t i = 0; i < SupplyAgents.size(); i++){
            SupplyDayPlan sp;
            sp.supplyIndex = (int)i;
            sp.pos = SupplyAgents[i];
            sp.remSteps = daySteps[day - 1];
            sp.route.push_back(sp.pos);
            sp.waitLog.push_back(0);
            supplyPlans.push_back(sp);
        }

        AgentDayPlan st = planOneAgentDayWithSupply(0, collectedToday, supplyPlans, graph, Height_Width);

        cout << "巡回車: stuckForFuel=" << st.stuckForFuel << " remFuel=" << st.remFuel
             << " remSteps=" << st.remSteps << " route="; printRoute(st.route); cout << endl;
        cout << "  獲得数=" << st.brandsCollectedToday.size() << " (在庫5だったので5全部獲得できるはず)" << endl;
        cout << "  残り在庫stocks[0]=" << stocks[0] << endl;
        cout << "補給車: route="; printRoute(supplyPlans[0].route);
        cout << " remSteps=" << supplyPlans[0].remSteps << endl;

        bool ok = true;
        if(st.stuckForFuel){ cout << "  NG: 最終的にまだ燃料切れのまま(救助に失敗)" << endl; ok = false; }
        if(st.brandsCollectedToday.size() != 5){ cout << "  NG: 獲得数が5ではない" << endl; ok = false; }
        if(stocks[0] != 0){ cout << "  NG: 在庫が0になっていない" << endl; ok = false; }
        if(st.remFuel < 0 || st.remFuel > fuelLemit){ cout << "  NG: remFuelが範囲外" << endl; ok = false; }
        if(supplyPlans[0].route.front() != SupplyAgents[0]){ cout << "  NG: 補給車ルートの先頭が出発地でない" << endl; ok = false; }
        if(supplyPlans[0].route.back() != 4){ cout << "  NG: 補給車が巡回車の足止め地点(4)まで来ていない" << endl; ok = false; }

        // 行動計画へのエンコード + daySteps丁度になっているかの検算
        vector<int> patrolActions = encodeActions(st.route, st.waitLog, st.remSteps, Height_Width);
        vector<int> supplyActions = encodeActions(supplyPlans[0].route, supplyPlans[0].waitLog, supplyPlans[0].remSteps, Height_Width);
        int patrolTotal = totalStepsOf(st.route, patrolActions, Cost, Height_Width);
        int supplyTotal = totalStepsOf(supplyPlans[0].route, supplyActions, Cost, Height_Width);
        cout << "  巡回車 actions="; for(int a : patrolActions) cout << a << " "; cout << " total=" << patrolTotal << endl;
        cout << "  補給車 actions="; for(int a : supplyActions) cout << a << " "; cout << " total=" << supplyTotal << endl;
        if(patrolTotal != daySteps[day-1]){ cout << "  NG: 巡回車のtotalStepsがdayStepsと一致しない" << endl; ok = false; }
        if(supplyTotal != daySteps[day-1]){ cout << "  NG: 補給車のtotalStepsがdaySteps と一致しない" << endl; ok = false; }

        // route内の全隣接ペアが本当に隣接しているか(直前に離れたセルへワープしていないか)
        for(size_t i = 0; i + 1 < st.route.size(); i++){
            if(directionBetween(st.route[i], st.route[i+1], Height_Width) == -1){
                cout << "  NG: 巡回車routeに非隣接な移動がある(" << st.route[i] << "->" << st.route[i+1] << ")" << endl;
                ok = false;
            }
        }
        for(size_t i = 0; i + 1 < supplyPlans[0].route.size(); i++){
            if(directionBetween(supplyPlans[0].route[i], supplyPlans[0].route[i+1], Height_Width) == -1){
                cout << "  NG: 補給車routeに非隣接な移動がある" << endl;
                ok = false;
            }
        }

        cout << (ok ? "-> シナリオ1 成功" : "-> シナリオ1 失敗") << endl;
        if(!ok) failCount++;
    }

    cout << "\n=== シナリオ2: 巡回車3台・スポット5件・補給車2台の複合ケース ===" << endl;
    {
        Agents = {4, 12, 36};                    // 3台とも山地スタート
        pos     = {1,  9, 43, 51,  6};           // スポット5件(4件は道路、1件(6)は山地)
        stocks  = {2,  1,  3,  1,  2};
        Brand   = {0,  1,  0,  2,  1};
        SupplyAgents = {0, 56};                  // 補給車2台
        AgentFuel.assign(Agents.size(), fuelLemit);
        AgentFuel[0] = 3;                        // agent#0・#1の燃料を絞り、複数台が絡む救助を発生させる
        AgentFuel[1] = 3;
        daySteps = {40};
        day = 1;
        brandsCollectedEver.clear();

        int stockSumBefore = 0;
        for(int s : stocks) stockSumBefore += s;

        pair<vector<AgentDayPlan>, vector<SupplyDayPlan>> planResult = planAllAgentsDayWithSupply();
        vector<AgentDayPlan>& patrolResults = planResult.first;
        vector<SupplyDayPlan>& supplyResults = planResult.second;

        bool ok = true;
        int stockSumAfter = 0;
        for(int s : stocks){
            if(s < 0){ cout << "  NG: stocksが負" << endl; ok = false; }
            stockSumAfter += s;
        }

        int collectedTotal = 0;
        for(size_t i = 0; i < patrolResults.size(); i++){
            AgentDayPlan& ap = patrolResults[i];
            collectedTotal += (int)ap.brandsCollectedToday.size();
            cout << "巡回車#" << i << " route="; printRoute(ap.route);
            cout << " remFuel=" << ap.remFuel << " remSteps(未使用)=" << ap.remSteps
                 << " 獲得数=" << ap.brandsCollectedToday.size() << " stuckForFuel=" << ap.stuckForFuel << endl;

            if(ap.route.front() != Agents[i]){ cout << "  NG: 出発地点が違う" << endl; ok = false; }
            if(ap.remFuel < 0 || ap.remFuel > fuelLemit){ cout << "  NG: remFuelが範囲外" << endl; ok = false; }
            for(size_t j = 0; j + 1 < ap.route.size(); j++){
                if(directionBetween(ap.route[j], ap.route[j+1], Height_Width) == -1){
                    cout << "  NG: 巡回車#" << i << " のrouteに非隣接な移動がある" << endl;
                    ok = false;
                }
            }
            vector<int> actions = encodeActions(ap.route, ap.waitLog, ap.remSteps, Height_Width);
            int total = totalStepsOf(ap.route, actions, Cost, Height_Width);
            if(total != daySteps[day-1]){
                cout << "  NG: 巡回車#" << i << " のtotalSteps(" << total << ")がdaySteps(" << daySteps[day-1] << ")と不一致" << endl;
                ok = false;
            }
        }
        // agent#0は燃料3(山地からの1歩で燃料2消費するため、そのままでは2歩目で
        // 確実に燃料切れになる)でスタートしたが、獲得数=9(全スポット分)まで到達しており、
        // A*補給による救助(下記補給車#0のroute参照)が実際に機能した証拠になる。
        // agent#1・#2が0件なのは救助の失敗ではなく、在庫が9個しか無い状況で
        // 先に処理されるagent#0が(救助を受けて)全在庫を使い切ってしまったため
        // ([設計]で明記した「1台ずつ処理する」ことによる既知のトレードオフ)。
        if(!patrolResults.empty() && (int)patrolResults[0].brandsCollectedToday.size() != stockSumBefore){
            cout << "  参考: agent#0の獲得数が在庫合計と異なる(" << patrolResults[0].brandsCollectedToday.size()
                 << "/" << stockSumBefore << ") -> このケースでは他のagentにも在庫が残った可能性" << endl;
        }

        for(size_t i = 0; i < supplyResults.size(); i++){
            SupplyDayPlan& sp = supplyResults[i];
            cout << "補給車#" << i << " route="; printRoute(sp.route);
            cout << " remSteps(未使用)=" << sp.remSteps << endl;
            if(sp.route.front() != SupplyAgents[i]){ cout << "  NG: 補給車の出発地点が違う" << endl; ok = false; }
            for(size_t j = 0; j + 1 < sp.route.size(); j++){
                if(directionBetween(sp.route[j], sp.route[j+1], Height_Width) == -1){
                    cout << "  NG: 補給車#" << i << " のrouteに非隣接な移動がある" << endl;
                    ok = false;
                }
            }
            vector<int> actions = encodeActions(sp.route, sp.waitLog, sp.remSteps, Height_Width);
            int total = totalStepsOf(sp.route, actions, Cost, Height_Width);
            if(total != daySteps[day-1]){
                cout << "  NG: 補給車#" << i << " のtotalSteps(" << total << ")がdaySteps(" << daySteps[day-1] << ")と不一致" << endl;
                ok = false;
            }
        }

        // agent#0・#1とも燃料3(山地を1歩動くと即座に燃料切れ)でスタートしたにもかかわらず
        // 何か獲得できていれば、A*補給車による救助が実際に発動した証拠。
        // (少なくともどちらか一方が救助されるはず。両方0件なら救助が機能していない=失敗)
        bool anyLowFuelAgentCollected = false;
        for(int idx : {0, 1}){
            if((size_t)idx < patrolResults.size() && !patrolResults[idx].brandsCollectedToday.empty()){
                anyLowFuelAgentCollected = true;
            }
        }
        if(!anyLowFuelAgentCollected){
            cout << "  NG: 燃料3でスタートしたagent#0・#1がどちらも何も獲得できていない(救助が機能していない疑い)" << endl;
            ok = false;
        }
        bool anySupplyDispatched = false;
        for(const SupplyDayPlan& sp : supplyResults){
            if(sp.route.size() > 1) anySupplyDispatched = true;
        }
        if(!anySupplyDispatched){
            cout << "  NG: 補給車が1台も出動していない(救助が発生していないはず)" << endl;
            ok = false;
        }

        cout << "在庫合計: 開始前=" << stockSumBefore << " 終了後=" << stockSumAfter
             << " (差分=" << (stockSumBefore - stockSumAfter) << ") / 総獲得数=" << collectedTotal << endl;
        if(stockSumBefore - stockSumAfter != collectedTotal){
            cout << "  NG: 在庫減少数と獲得数の合計が一致しない" << endl;
            ok = false;
        }

        cout << (ok ? "-> シナリオ2 成功" : "-> シナリオ2 失敗") << endl;
        if(!ok) failCount++;
    }

    cout << "\n======================================================" << endl;
    cout << (failCount == 0 ? "全テスト成功" : "テスト失敗あり") << " (fail=" << failCount << ")" << endl;
    cout << "======================================================" << endl;
    return failCount == 0 ? 0 : 1;
}
