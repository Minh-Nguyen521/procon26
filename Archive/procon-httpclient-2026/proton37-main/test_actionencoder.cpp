#include <iostream>
#include <vector>
#include <set>
#include "GraphType.h"
#include "Mapinfomation.h"
#include "Graph.h"
#include "Dijkstra.h"
#include "SupplyRouteAStar.h"
#include "ActionEncoder.h"

using namespace std;

vector<vector<Edge>> graph; // extern実体(Graph.h/Dijkstra.hがexternで宣言しているもの)

int main(){
    int failCount = 0;

    cout << "=== 検証1: directionBetween が Move_jodgment の生成したグラフと矛盾しないか ===" << endl;
    cout << "(全マス平地・池なしの盤面。内側のセル(行・列とも端でない)は"
            "6方向すべてに辺があるはずで、directionBetweenで求めた方向が"
            "0〜5の重複無い6通りになるはずと確認する)" << endl;
    {
        for(int i = 0; i < Height_Width; i++){
            for(int j = 0; j < Height_Width; j++){
                Cell[i][j] = 0; // 平地
                RoadStatus[i][j] = 0;
            }
        }
        CelltoCost(Cell, Cost, RoadStatus);
        CellFuel(Cell, Fuel);
        Move_jodgment(Cost, Height_Width, graph, Fuel);

        int badDir = 0, dupDir = 0, interiorCountMismatch = 0, interiorChecked = 0;
        for(int cell = 0; cell < Height_Width * Height_Width; cell++){
            int row = cell / Height_Width, col = cell % Height_Width;
            set<int> dirsSeen;
            for(const Edge& e : graph[cell]){
                int d = directionBetween(cell, e.to, Height_Width);
                if(d == -1){
                    badDir++;
                    cout << "  NG: cell=" << cell << " -> " << e.to << " の方向が計算できない(-1)" << endl;
                    continue;
                }
                if(dirsSeen.count(d)){
                    dupDir++;
                    cout << "  NG: cell=" << cell << " で方向" << d << "が重複" << endl;
                }
                dirsSeen.insert(d);
            }
            // 行・列とも端でなければ、6方向の隣接セルは必ず盤内(全マス平地・池なしのため)
            bool guaranteedInterior = (row >= 1 && row <= Height_Width - 2 && col >= 1 && col <= Height_Width - 2);
            if(guaranteedInterior){
                interiorChecked++;
                if(dirsSeen.size() != 6){
                    interiorCountMismatch++;
                    cout << "  NG: 内側セル cell=" << cell << " の辺の数が6ではない(実際=" << dirsSeen.size() << ")" << endl;
                }
            }
        }
        cout << "badDir=" << badDir << " dupDir=" << dupDir
             << " interiorChecked=" << interiorChecked << " interiorCountMismatch=" << interiorCountMismatch << endl;
        if(badDir != 0 || dupDir != 0 || interiorCountMismatch != 0) failCount++;
    }

    cout << "\n=== 検証2: hexAxialDistance が実際の最短ステップ数(全マス道路順調=コスト1)と一致するか ===" << endl;
    {
        for(int i = 0; i < Height_Width; i++){
            for(int j = 0; j < Height_Width; j++){
                Cell[i][j] = 1;       // 道路
                RoadStatus[i][j] = 0; // 順調
            }
        }
        CelltoCost(Cell, Cost, RoadStatus);
        CellFuel(Cell, Fuel);
        Move_jodgment(Cost, Height_Width, graph, Fuel);

        int mismatches = 0, checkedPairs = 0;
        for(int a = 0; a < Height_Width * Height_Width; a++){
            for(int b = 0; b < Height_Width * Height_Width; b++){
                if(a == b) continue;
                vector<int> cand = {b};
                Search_result r = dijkstra(a, graph, cand);
                if(!r.ok){
                    cout << "  NG: " << a << "->" << b << " 到達不可(全マス道路のはずなのに)" << endl;
                    mismatches++;
                    continue;
                }
                int h = hexAxialDistance(a, b, Height_Width);
                checkedPairs++;
                if(h != r.cost){
                    mismatches++;
                    cout << "  NG: " << a << "->" << b << " dijkstra.cost=" << r.cost
                         << " but hexAxialDistance=" << h << endl;
                }
            }
        }
        cout << "checkedPairs=" << checkedPairs << " mismatches=" << mismatches << endl;
        if(mismatches != 0) failCount++;
    }

    cout << "\n=== 検証3: astarToTarget が dijkstra と同じ最短コストを返すか(地形混在・池あり) ===" << endl;
    {
        for(int i = 0; i < Height_Width; i++){
            for(int j = 0; j < Height_Width; j++){
                Cell[i][j] = (j < 4) ? 0 : 2; // 左半分=平地, 右半分=山地
                RoadStatus[i][j] = 0;
            }
        }
        Cell[3][3] = 3; // 池を1つ混ぜて迂回が必要な状況を作る
        CelltoCost(Cell, Cost, RoadStatus);
        CellFuel(Cell, Fuel);
        Move_jodgment(Cost, Height_Width, graph, Fuel);

        int mismatches = 0, checkedPairs = 0, unreachableBoth = 0;
        for(int a = 0; a < Height_Width * Height_Width; a++){
            if(Cost[a / Height_Width][a % Height_Width] == -1) continue; // 池からは出発しない
            for(int b = 0; b < Height_Width * Height_Width; b++){
                if(a == b) continue;
                if(Cost[b / Height_Width][b % Height_Width] == -1) continue; // 池には行かない
                vector<int> cand = {b};
                Search_result rd = dijkstra(a, graph, cand);
                Search_result ra = astarToTarget(a, b, graph, Height_Width);
                if(rd.ok != ra.ok){
                    mismatches++;
                    cout << "  NG: " << a << "->" << b << " ok不一致 dijkstra=" << rd.ok << " astar=" << ra.ok << endl;
                    continue;
                }
                if(!rd.ok){ unreachableBoth++; continue; }
                checkedPairs++;
                if(rd.cost != ra.cost){
                    mismatches++;
                    cout << "  NG: " << a << "->" << b << " dijkstra.cost=" << rd.cost << " astar.cost=" << ra.cost << endl;
                }
            }
        }
        cout << "checkedPairs=" << checkedPairs << " unreachableBoth(池で遮断)=" << unreachableBoth
             << " mismatches=" << mismatches << endl;
        if(mismatches != 0) failCount++;
    }

    cout << "\n=== 検証4: encodeActions の待機配置・末尾埋め合わせロジック確認 ===" << endl;
    {
        // route[0]=1, route[1]=2 は検証1で「隣接なら必ず方向が求まる」ことを確認済みなので、
        // ここではdirectionBetween自体を「正解」として使い、waitLog配置・remSteps埋め合わせの
        // ロジックだけをチェックする。
        vector<int> route = {1, 2, 10};      // 1->2->10 (2の左下(dir4)が10であることは検証1の対象範囲内)
        vector<int> waitLog = {2, 0, 0};     // route[0]で2ステップ待機してから出発
        int remSteps = 3;                    // 最後に3ステップぶん余っている想定

        int dir1 = directionBetween(route[0], route[1], Height_Width);
        int dir2 = directionBetween(route[1], route[2], Height_Width);
        if(dir1 == -1 || dir2 == -1){
            cout << "  NG: routeの隣接関係がおかしい(dir1=" << dir1 << " dir2=" << dir2 << ")" << endl;
            failCount++;
        }
        vector<int> actions = encodeActions(route, waitLog, remSteps, Height_Width);
        vector<int> expected = {-2, dir1, dir2, -3};

        cout << "actions = "; for(int a : actions) cout << a << " "; cout << endl;
        cout << "期待値  = "; for(int a : expected) cout << a << " "; cout << endl;
        bool ok = (actions == expected);
        cout << (ok ? "-> 一致" : "-> 不一致!") << endl;
        if(!ok) failCount++;

        int total = totalStepsOf(route, actions, Cost, Height_Width);
        int expectedTotal = 2 + Cost[0][1] + Cost[0][2] + 3;
        cout << "totalStepsOf=" << total << " 期待値=" << expectedTotal
             << (total == expectedTotal ? " -> 一致" : " -> 不一致!") << endl;
        if(total != expectedTotal) failCount++;
    }

    cout << "\n======================================================" << endl;
    cout << (failCount == 0 ? "全テスト成功" : "テスト失敗あり") << " (fail=" << failCount << ")" << endl;
    cout << "======================================================" << endl;
    return failCount == 0 ? 0 : 1;
}
