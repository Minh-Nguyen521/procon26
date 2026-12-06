#ifndef ROUTE_ALL_AGENTS_H
#define ROUTE_ALL_AGENTS_H
#include <vector>
#include <set>
#include <map>
#include <random>
#include "Graph.h"
#include "Dijkstra.h"
#include "Mapinfomation.h"
using namespace std;

// ============================================================
// 巡回車を1台ずつ処理して、その日1日分のルートを組み立てるファイル。
//
// 既存のDijkstra.hの dijkstra(start, graph, candidates) (=候補の中で最も近い
// 1件を返す関数)をそのまま繰り返し呼び出す形にしています。dijkstra()自体は
// 変更していません。
//
// 系列(Brand)の多様性を優先する(勝敗判定が「系列数→日ごとの系列数→玉数」の
// 優先順位のため)ロジックは、候補スポットを価値の高い順
//   tier3: これまでの試合全体で1回も獲得したことのない系列
//   tier2: 今日はまだ獲得していない系列(前日までには獲得済み)
//   tier1: 今日すでに獲得した系列(玉数稼ぎのみ)
// に分け、tierの高い方から順に dijkstra() で「そのtier内で一番近い、燃料的にも
// 届く候補」を探す、という形で実現しています。1回のスコア計算(価値×大きな数-距離)
// で選ぶのと数学的に同じ結果になりますが、この形の方が「候補の中から最も近い1件を
// 探す」というdijkstra()の役割をそのまま使い回せます。
// ============================================================

// 系列の分担表: brandOwner[brand] = その日にその系列を担当する巡回車の番号(-1なら担当なし)。
// SupplyRouteAStar.h の assignBrandsToPatrols() が毎日最初に作る。空なら分担なし(従来どおり)。
thread_local std::map<int,int> brandOwner;

// 探索の揺らぎ: planNoise の確率で「一番近い候補」を見送り、次に近い候補を選ぶ。
// 0 なら従来どおり(必ず一番近い候補)。SupplyRouteAStar.h の多試行探索が毎回変える。
thread_local std::mt19937 planRng(12345);
thread_local double planNoise = 0.0;

// 燃料の節約度: 経路を選ぶときに「ステップ数×4 + 燃料×planFuelWeight」が小さい道を選ぶ。
// 0 なら従来どおり(ステップ数が最小の道)。大きいほど燃料の少ない道(平地)を選びやすくなる。
// SupplyRouteAStar.h の多試行探索が毎回変える。
thread_local int planFuelWeight = 0;

// dijkstra()(Dijkstra.h)と同じ形で、「ステップ数×4 + 燃料×fw」が最小の候補と経路を返す。
// 戻り値の cost は実際のステップ数、fuel は実際の燃料。
inline Search_result dijkstraW(int start, const vector<vector<Edge>>& graph, const vector<int>& candidates, int fw){
    const long long INF = (long long)4e18;
    const int n = (int)graph.size();
    Search_result result;
    if(start < 0 || start >= n) return result;
    vector<long long> key(n, INF);
    vector<int> prev(n, -1), stepD(n, 0), fuelD(n, 0);
    priority_queue<pair<long long,int>, vector<pair<long long,int>>, greater<pair<long long,int>>> que;
    key[start] = 0; que.push({0, start});
    while(!que.empty()){
        long long d = que.top().first; int u = que.top().second; que.pop();
        if(d > key[u]) continue;
        for(const Edge& e : graph[u]){
            long long nd = d + (long long)e.weight * 4 + (long long)e.fuel * fw;
            if(nd < key[e.to]){
                key[e.to] = nd; prev[e.to] = u;
                stepD[e.to] = stepD[u] + e.weight; fuelD[e.to] = fuelD[u] + e.fuel;
                que.push({nd, e.to});
            }
        }
    }
    int best = -1;
    for(int c : candidates){
        if(c < 0 || c >= n || key[c] >= INF) continue;
        if(best == -1 || key[c] < key[best]) best = c;
    }
    if(best == -1) return result;
    for(int c = best; c != -1; c = prev[c]) result.route.push_back(c);
    reverse(result.route.begin(), result.route.end());
    result.ok = true; result.targetSpot = best;
    result.cost = stepD[best]; result.fuel = fuelD[best];
    return result;
}

// startから全セルへの、「ステップ数×4 + 燃料×fw」が最小の道をまとめて持つ。
struct AllDist {
    bool ready = false;
    vector<long long> key; vector<int> prev, stepD, fuelD;
    void build(int start, const vector<vector<Edge>>& graph, int fw){
        const long long INF = (long long)4e18;
        const int n = (int)graph.size();
        key.assign(n, INF); prev.assign(n, -1); stepD.assign(n, 0); fuelD.assign(n, 0);
        priority_queue<pair<long long,int>, vector<pair<long long,int>>, greater<pair<long long,int>>> que;
        key[start] = 0; que.push({0, start});
        while(!que.empty()){
            long long d = que.top().first; int u = que.top().second; que.pop();
            if(d > key[u]) continue;
            for(const Edge& e : graph[u]){
                long long nd = d + (long long)e.weight * 4 + (long long)e.fuel * fw;
                if(nd < key[e.to]){
                    key[e.to] = nd; prev[e.to] = u;
                    stepD[e.to] = stepD[u] + e.weight; fuelD[e.to] = fuelD[u] + e.fuel;
                    que.push({nd, e.to});
                }
            }
        }
        ready = true;
    }
    bool reach(int c) const { return c >= 0 && c < (int)key.size() && key[c] < (long long)4e18; }
    vector<int> path(int c) const {
        vector<int> r;
        for(; c != -1; c = prev[c]) r.push_back(c);
        reverse(r.begin(), r.end());
        return r;
    }
};

// 寄り道: 目的地へ向かう途中で、遠回りが planDetour ステップ以内で済むスポットがあれば先に寄る。
// 0 なら寄り道なし(従来)。SupplyRouteAStar.h の多試行探索が毎回変える。
thread_local int planDetour = 0;

// 逆向きのグラフ(revGraph[b] に「a→b」の辺を a 行きとして入れたもの)。
// 「各セルから目的地までのステップ数」を1回のダイクストラで求めるために使う。
// (移動コストは移動元のセルで決まるので、行きと帰りでステップ数が違う)
vector<vector<Edge>> revGraph;
inline void buildRevGraph(const vector<vector<Edge>>& g){
    revGraph.assign(g.size(), vector<Edge>());
    for(size_t a = 0; a < g.size(); a++)
        for(const Edge& e : g[a]) revGraph[e.to].push_back(Edge((int)a, e.weight, e.fuel));
}

// 巡回車1台分の、現在までに確定したルートの状態
struct AgentDayPlan {
    int agentIndex = -1;
    int pos = -1;                 // 現在地(まだ確定していない残り時間の出発点)
    int remSteps = 0;             // 今日の残りステップ数
    int remFuel = 0;              // 現在の残り燃料
    bool stuckForFuel = false;    // 「行けそうなスポットはあるが燃料が足りない」状態か
                                   // (補給車のルート探索(SupplyRouteAStar.h)を
                                   //  呼び出すべきかどうかの判断に使う)
    vector<int> route;            // 通過するセル列(出発地点を含む)
    vector<int> waitLog;          // route[i]に到着後、次に動き出すまで何歩待機したか(routeと同じ添字)
    vector<int> brandsCollectedToday; // この日に新たに獲得した系列の記録(重複あり=玉数)
    bool rescued = false;
    int lastMeetIdx = -1;         // 最後に補給車と合流したセルが route の何番目か(合流していなければ -1)         // この日、補給車と合流したことがあるか(回る順番の入れ替えの対象外にする)
    set<int> collectedSpots;      // 今日この巡回車がすでに1玉取ったスポット(pos/stocks/Brandの添字)。
                                   // Q&Aその1 A8/A17: 同じ巡回車が同じ日に同じスポットから取れるのは1玉まで。
};

// 現在地から、在庫のあるスポットのうち系列価値が最も高く(同価値なら最短の)
// 1件へ向けてルートを1件分延長する。進められればtrue、これ以上進められなければfalseを返す。
// [注意] この関数は stocks / brandsCollectedEver / collectedToday を書き換えます
// (複数の巡回車が同じ在庫を取り合う早い者勝ちのルールのため)。
inline bool advanceAgentOneSpot(AgentDayPlan& st, set<int>& collectedToday){
    if(st.remSteps <= 0) return false;
    st.stuckForFuel = false;
    AllDist thrifty; // 今の場所から全セルへの「燃料最小の道」(必要になったときだけ計算)

    // tier4: 試合全体でまだ獲得していない系列
    // tier3: 自分が担当する系列で、今日まだ誰も取っていないもの
    // tier2: ほかの車が担当(または担当なし)の系列で、今日まだ誰も取っていないもの
    // tier1: 今日すでに取った系列(玉数稼ぎ)
    for(int tier = 4; tier >= 1; tier--){
        vector<int> tryIdx; // このtierに属するスポットの添字(pos/stocks/Brandへの添字)
        for(size_t k = 0; k < pos.size(); k++){
            if(stocks[k] <= 0) continue;
            if(st.collectedSpots.count((int)k)) continue; // 同じスポットからは1日1玉まで(A8/A17)
            int v;
            if(brandsCollectedEver.find(Brand[k]) == brandsCollectedEver.end()) v = 4;
            else if(collectedToday.find(Brand[k]) == collectedToday.end()){
                auto it = brandOwner.find(Brand[k]);
                v = (it != brandOwner.end() && it->second == st.agentIndex) ? 3 : 2;
            }
            else                                                                 v = 1;
            if(v == tier) tryIdx.push_back((int)k);
        }
        if(tryIdx.empty()) continue; // このtierには候補が無い→1つ下のtierへ

        // 同tier内で、燃料が足りるものが見つかるまで「一番近い候補」を試し続ける
        while(!tryIdx.empty()){
            vector<int> candPos;
            for(int idx : tryIdx) candPos.push_back(pos[idx]);

            Search_result r = (planFuelWeight > 0) ? dijkstraW(st.pos, graph, candPos, planFuelWeight)
                                                   : dijkstra(st.pos, graph, candPos);
            if(!r.ok) break;                 // このtier内はもうどこにも届かない→1つ下のtierへ
            if(planFuelWeight > 0 && r.cost > st.remSteps){
                // 燃料を節約する道ではステップが足りない→一番速い道でもう一度調べる
                r = dijkstra(st.pos, graph, candPos);
            }
            if(r.cost > st.remSteps) break;   // 一番近い候補でも今日のステップが足りない→1つ下のtierへ

            if(planFuelWeight > 0 && r.fuel > st.remFuel){
                // (節約する試行のときだけ) 燃料が足りない→同じ目的地へ、燃料が一番少ない道なら届くか調べる
                // (全セルへの「燃料最小の道」は、この呼び出しの中で1回だけ計算して使い回す)
                if(!thrifty.ready) thrifty.build(st.pos, graph, 100000);
                int t = r.targetSpot;
                if(thrifty.reach(t) && thrifty.stepD[t] <= st.remSteps && thrifty.fuelD[t] <= st.remFuel){
                    r.cost = thrifty.stepD[t]; r.fuel = thrifty.fuelD[t]; r.route = thrifty.path(t);
                }
            }
            if(r.fuel > st.remFuel){
                st.stuckForFuel = true; // 燃料さえあれば行けた候補があったことを記録
                // 燃料切れの候補(=targetSpotの位置にある全スポット)を除外して同tier内で再挑戦
                for(size_t k = tryIdx.size(); k-- > 0; ){
                    if(pos[tryIdx[k]] == r.targetSpot) tryIdx.erase(tryIdx.begin() + k);
                }
                continue;
            }

            // 揺らぎ: 一定の確率でこの候補を見送り、同じtierの次に近い候補を試す
            if(planNoise > 0.0 && tryIdx.size() > 1 &&
               std::uniform_real_distribution<double>(0.0, 1.0)(planRng) < planNoise){
                for(size_t k = tryIdx.size(); k-- > 0; ){
                    if(pos[tryIdx[k]] == r.targetSpot) tryIdx.erase(tryIdx.begin() + k);
                }
                if(!tryIdx.empty()) continue;
            }

            // 寄り道: 目的地までの間に、少しの遠回りで寄れるスポットがあれば、先にそこへ行く。
            // (目的地にはその後で向かう。目的地に届かなくなる寄り道はしない)
            if(planDetour > 0 && r.route.size() > 1 && revGraph.size() == graph.size()){
                AllDist fwd, rev;
                fwd.build(st.pos, graph, 0);          // 今の場所 → 各セル
                rev.build(r.targetSpot, revGraph, 0); // 各セル → 目的地
                int bestK = -1, bestDetour = 0, bestNear = 0;
                for(size_t k = 0; k < pos.size(); k++){
                    int c = pos[k];
                    if(stocks[k] <= 0 || st.collectedSpots.count((int)k)) continue;
                    if(c == st.pos || c == r.targetSpot) continue;
                    if(!fwd.reach(c) || !rev.reach(c)) continue;
                    int via = fwd.stepD[c] + rev.stepD[c];
                    int detour = via - r.cost;
                    if(detour > planDetour) continue;
                    if(via > st.remSteps) continue;
                    if(fwd.fuelD[c] + rev.fuelD[c] > st.remFuel) continue;
                    if(bestK == -1 || detour < bestDetour || (detour == bestDetour && fwd.stepD[c] < bestNear)){
                        bestK = (int)k; bestDetour = detour; bestNear = fwd.stepD[c];
                    }
                }
                if(bestK != -1){
                    int c = pos[bestK];
                    r.targetSpot = c; r.cost = fwd.stepD[c]; r.fuel = fwd.fuelD[c]; r.route = fwd.path(c);
                }
            }

            // 採用: ルートを確定
            for(size_t i = 1; i < r.route.size(); i++){
                st.route.push_back(r.route[i]);
                st.waitLog.push_back(0);
            }
            st.remSteps -= r.cost;
            st.remFuel  -= r.fuel;
            st.pos = r.targetSpot;

            // 経路上で新規に通過した全セルについて、スポットならボーナス回収する
            // (選んだ目的地だけでなく、通り道にあるスポットも同時に取れるルール)。
            //
            // [修正・重要] 目的地が「今いる場所そのもの」(dijkstraのcost=0。在庫が
            // 複数残っている同じスポットに連続でとどまって少しずつ回収する場合)だと
            // r.route のサイズが1になります。route[1..]から回すこのループは
            // その場合に何も処理しないため、在庫が全く減らないまま同じ候補を
            // 選び続ける無限ループになっていました(実際に発生を確認し、
            // 下記の対応で解消したことも確認済みです)。
            // route.size()==1のときはroute[0]自身も対象に含めるようにしています。
            // 目的地が今いるセルそのもの(まだ取っていないスポットの上にいる)の場合は、
            // 1ステップ待機して取る(獲得は反映フェーズで行われるため、ステップを使わずには取れない)。
            if(r.route.size() == 1){
                if(st.remSteps < 1) return false;
                st.waitLog.back() += 1; // その場で1ステップ待機して1玉取る
                st.remSteps -= 1;
            }
            size_t scanFrom = (r.route.size() == 1) ? 0 : 1;
            for(size_t i = scanFrom; i < r.route.size(); i++){
                int cell = r.route[i];
                for(size_t k = 0; k < pos.size(); k++){
                    if(pos[k] != cell || stocks[k] <= 0) continue;
                    if(st.collectedSpots.count((int)k)) continue; // 同じスポットからは1日1玉まで
                    st.collectedSpots.insert((int)k);
                    stocks[k]--;
                    collectedToday.insert(Brand[k]);
                    brandsCollectedEver.insert(Brand[k]);
                    st.brandsCollectedToday.push_back(Brand[k]);
                }
            }
            return true;
        }
        // このtierでは燃料的に届く候補が無かった→1つ下のtierへ
    }
    return false;
}

// 巡回車agentIndex番の、今日1日分のルートを最初から組み立てる。
// [注意] 呼び出し前に、その日の graph(Move_jodgment)と AgentFuel[agentIndex] を
// 正しく用意しておいてください。補給車による途中補給が発生する場合は、
// このAgentDayPlanを保持したまま SupplyRouteAStar.h 側で remFuel を回復させてから、
// advanceAgentOneSpot() を再度呼び出して続きから再開してください
// (=1から呼び直す必要はありません)。
inline AgentDayPlan planOneAgentDay(int agentIndex, set<int>& collectedToday){
    AgentDayPlan st;
    st.agentIndex = agentIndex;
    st.pos = Agents[agentIndex];
    st.remSteps = daySteps[day - 1];
    st.remFuel = AgentFuel[agentIndex];
    st.route.push_back(st.pos);
    st.waitLog.push_back(0);

    // 出発地がスポットなら、動く前に1歩待機して回収する(Q7/A7: 0ステップ目には
    // 反映フェーズが無いため、居るだけでは獲得できず、必ず1歩以上待機する必要がある)
    for(size_t k = 0; k < pos.size(); k++){
        if(pos[k] == st.pos && stocks[k] > 0 && st.remSteps >= 1){
            st.waitLog.back() += 1;
            st.remSteps -= 1;
            st.collectedSpots.insert((int)k);
            stocks[k]--;
            collectedToday.insert(Brand[k]);
            brandsCollectedEver.insert(Brand[k]);
            st.brandsCollectedToday.push_back(Brand[k]);
        }
    }

    while(advanceAgentOneSpot(st, collectedToday)){
        /* 進められるだけ進める */
    }
    return st;
}

// 全巡回車をまとめて処理したい場合のヘルパー(内部では1台ずつ順番にplanOneAgentDayを呼ぶ)。
// [設計メモ] 「1台ずつ」処理する都合上、先に処理した車が遠くの未獲得系列を
// 先取りしてしまい、後から処理する車の近くにあった系列を奪ってしまう可能性があります
// (逆に言えば、処理順を変えるだけで結果が変わり得ます)。台数が少ない/マップが
// 単純なうちは問題になりにくいですが、これが気になる場合は各車が1手ずつ交互に
// 進める方式(DayPlanner.hで採用した方式)への変更も可能ですので、必要であれば
// お知らせください。
inline vector<AgentDayPlan> planAllAgentsDay(){
    set<int> collectedToday;
    vector<AgentDayPlan> results;
    for(size_t i = 0; i < Agents.size(); i++){
        results.push_back(planOneAgentDay((int)i, collectedToday));
    }
    return results;
}

#endif
