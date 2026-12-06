#ifndef DIJKSTRA_H
#define DIJKSTRA_H
#include <iostream>
#include <vector>
#include <queue>
#include <algorithm>
#include <utility>
#include "GraphType.h" 

using namespace std;

// [修正] std::を明示。元コードは "using namespace std;" より前に
// "pair<int,int>" を使っていたため、単体では pair が解決できず
// コンパイルエラーになっていた(実際にビルドして再現・確認済み)。
using cr_pair = std::pair<int,int>;

extern vector<vector<Edge>> graph;
extern vector<int> pos;
extern thread_local vector<int> stocks;
extern vector<int> agents;

struct Search_result{
    bool ok = false;
    int targetSpot = -1;
    int cost = -1;
    int fuel = -1;
    vector<int> fuelProgress;
    vector<int> route;
};

// startから、candidates内で最もコストが小さいノードまでの最短経路を求める。
// 到達可能な候補地が一つも無い場合は result.ok == false を返す
// (この場合 targetSpot/cost/fuel/route/fuelProgress は初期値のまま)。
inline Search_result dijkstra(int start, const vector<vector<Edge>>& graph, const vector<int>& candidates){
    const int INF = 1000000000;
    const int n = (int)graph.size();

    Search_result result;

    if(start < 0 || start >= n){/*startが範囲外なら即座に失敗を返す*/
        return result;/*result.ok == false のまま*/
    }

    vector<int> prev(n, -1);/*最短経路を記録*/
    vector<int> dist(n, INF);/*スタート地点からの各節点までの最短距離を表す配列(非常に大きな値で初期化)*/
    vector<int> fueldist(n, 0);/*最短経路上での累積燃料消費量を記録*/
    priority_queue<cr_pair, vector<cr_pair>, greater<cr_pair>> que;/*優先度付きキュー*/
    dist[start] = 0;/*スタート地点からスタート地点の最速距離は0で固定*/
    fueldist[start] = 0;/*スタート地点からスタート地点の燃料消費量は0で固定*/
    que.push({0,start});

    while(!que.empty()){
        cr_pair c = que.top();/*キューから現在地を取り出す*/
        int d = c.first;/*スタート地点から現在地までの距離*/
        int idx = c.second;/*現在地のノード番号*/
        que.pop();

        if(d > dist[idx]){
            continue;/*最短距離を更新できないのなら意味がないので打ち切り*/
        }
        for(const Edge& e : graph[idx]){
            int to = e.to;
            int cost = e.weight;
            if(d + cost < dist[to]){
                dist[to] = d + cost;/*新たな最速距離として更新*/
                prev[to] = idx;
                fueldist[to] = fueldist[idx] + e.fuel;
                que.push({dist[to],to});/*次の探索地点をキューに追加*/
            }
        }
    }

    int Bestspot = -1;
    int Bestcost = INF;

    for(int spot : candidates){
        if(spot < 0 || spot >= n){/*範囲外は無視*/
            continue;
        }
        if(dist[spot] < Bestcost){
            Bestcost = dist[spot];
            Bestspot = spot;
        }
    }

    if(Bestspot == -1){
        /*候補地が空、またはどの候補地にも到達できなかった*/
        return result;/*result.ok == false のまま返す*/
    }

    /*スポットまでの経路を復元*/
    vector<int> route;
    for(int current = Bestspot; current != -1; current = prev[current]){
        route.push_back(current);
    }
    reverse(route.begin(),route.end());/*逆向きなので反転*/

    /*累積燃料消費量を記録する(startを除く各ノード到達時点での累積値)*/
    vector<int> fuelProgress;
    for(size_t i = 1; i < route.size(); i++){
        fuelProgress.push_back(fueldist[route[i]]);
    }

    result.ok = true;
    result.targetSpot = Bestspot;
    result.cost = Bestcost;
    result.fuel = fueldist[Bestspot];
    result.fuelProgress = fuelProgress;
    result.route = route;
    return result;
}

#endif
