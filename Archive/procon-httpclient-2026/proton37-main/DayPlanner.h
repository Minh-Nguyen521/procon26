#ifndef DAY_PLANNER_H
#define DAY_PLANNER_H
#include <vector>
#include <set>
#include <unordered_map>
#include <queue>
#include <utility>
#include <algorithm>
#include "GraphType.h" 
#include "HexGrid.h"
#include "Dijkstra.h"

using namespace std;

// ============================================================
// 厳密な最適化(巡回セールスマン問題的な全探索など)は行わず、高速に動く
// ことを優先している。
// ============================================================

// ---- 入力 -------------------------------------------------

struct SpotInfo {
    int pos;
    int brand;
    int stock; // その日の開始時点の在庫(呼び出し側で毎日最大在庫数にリセットしてから渡す)
};

struct PatrolInput {
    int agentIndex; // 元のagents配列でのインデックス(行動計画の出力順に対応)
    int pos;
    int fuel;       // 前日終了時点(初日は上限)の残り燃料
};

struct SupplyInput {
    int agentIndex;
    int pos;
};

struct DayPlanInput {
    HexMap map;
    vector<SpotInfo> spots;
    vector<PatrolInput> patrols;
    vector<SupplyInput> supplies;
    int daySteps = 0;   // その日のステップ数(daySteps[day])
    int fuelLimit = 0;  // 巡回車の燃料積載量上限(fuelLimits、全チーム共通)
    set<int> brandsCollectedEver; // これまでの試合全体で1回でも獲得した系列(呼び出し側で日をまたいで保持)
};

// ---- 出力 -------------------------------------------------

struct AgentPlan {
    int agentIndex = -1;
    vector<int> route;        // 通過するセル列(出発地点を含む)
    vector<int> actions;      // 回答フォーマット通り: 0-5=移動方向, -N=Nステップ待機
    int totalSteps = 0;       // 検算用。daySteps と必ず一致する
    int finalFuel = 0;        // その日の終了時点の燃料(巡回車のみ意味を持つ)
    vector<int> brandsCollectedToday; // この日に新たに獲得した(スポットに到着した)系列の記録
};

struct DayPlanResult {
    vector<AgentPlan> patrolPlans;
    vector<AgentPlan> supplyPlans;
    set<int> brandsCollectedEverAfter; // 呼び出し側は翌日以降、この値を brandsCollectedEver として渡す
};

// ---- 内部ヘルパー ------------------------------------------

namespace HexudonDetail {

// dijkstra()は「最も近い1候補」しか返さないため、全ノードへの距離が
// 必要な貪欲割当では、1回の実行で全ノードの距離を得られるこちらを使う。
// (Dijkstra.hは変更せず、ここに追加する形にしている)
struct AllDist {
    vector<int> dist;
    vector<int> fuelDist;
    vector<int> prev;
};

inline AllDist dijkstraAll(int start, const vector<vector<Edge>>& graph){
    const int INF = 1000000000;
    int n = (int)graph.size();
    AllDist r;
    r.dist.assign(n, INF);
    r.fuelDist.assign(n, 0);
    r.prev.assign(n, -1);
    if(start < 0 || start >= n) return r;

    priority_queue<pair<int,int>, vector<pair<int,int>>, greater<pair<int,int>>> que;
    r.dist[start] = 0;
    que.push(make_pair(0, start));
    while(!que.empty()){
        pair<int,int> c = que.top(); que.pop();
        int d = c.first, idx = c.second;
        if(d > r.dist[idx]) continue;
        for(size_t k = 0; k < graph[idx].size(); k++){
            const Edge& e = graph[idx][k];
            if(d + e.weight < r.dist[e.to]){
                r.dist[e.to] = d + e.weight;
                r.prev[e.to] = idx;
                r.fuelDist[e.to] = r.fuelDist[idx] + e.fuel;
                que.push(make_pair(r.dist[e.to], e.to));
            }
        }
    }
    return r;
}

inline vector<int> reconstructRoute(const vector<int>& prev, int target){
    vector<int> route;
    for(int cur = target; cur != -1; cur = prev[cur]) route.push_back(cur);
    reverse(route.begin(), route.end());
    return route;
}

// 巡回車1台分の作業状態
struct PatrolState {
    int agentIndex;
    int pos;
    int remSteps;
    int remFuel;
    vector<int> route;   // これまでに確定した通過セル列(出発地点含む)
    vector<int> waitLog; // route[i]に到着した直後、その場でN歩待機したか(0なら待機なし)。routeと同じ添字。
    vector<int> brandsToday;
    bool stuckForFuel = false; // 「行けるスポットはあるが燃料が足りない」状態か
};

struct SupplyState {
    int agentIndex;
    int pos;
    int remSteps;
    vector<int> route;
    vector<int> waitLog;
};

// 現在地から到達可能な在庫ありスポットの中から、系列の価値が最も高く
// (同価値なら最短の)1件を選び、pの状態を1件分だけ前進させる。
// 見つかれば true、これ以上進められなければ false を返す。
// fuel切れが理由で進められない候補がある場合は p.stuckForFuel = true にする。
inline bool advanceOneSpot(PatrolState& p,const vector<vector<Edge>>& graph,vector<SpotInfo>& spots,unordered_map<int,int>& spotIndexAtPos,set<int>& collectedToday,set<int>& collectedEver){
    if(p.remSteps <= 0) return false;

    AllDist all = dijkstraAll(p.pos, graph);

    int bestSpotIdx = -1;
    long long bestScore = -1;
    bool fuelBlockedExists = false;

    for(size_t si = 0; si < spots.size(); si++){
        if(spots[si].stock <= 0) continue;
        int d = all.dist[spots[si].pos];
        if(d >= 1000000000) continue;          // 到達不可
        if(d > p.remSteps) continue;            // 今日のステップ予算を超える

        if(all.fuelDist[spots[si].pos] > p.remFuel){
            fuelBlockedExists = true;           // 燃料さえあれば行ける候補が存在する
            continue;
        }

        int brand = spots[si].brand;
        long long value;
        if(collectedEver.find(brand) == collectedEver.end())      value = 3; // 試合全体で初
        else if(collectedToday.find(brand) == collectedToday.end()) value = 2; // 今日はまだ
        else                                                        value = 1; // 玉数稼ぎのみ

        long long score = value * 1000000LL - d;
        if(score > bestScore){
            bestScore = score;
            bestSpotIdx = (int)si;
        }
    }

    p.stuckForFuel = (bestSpotIdx == -1) && fuelBlockedExists;

    if(bestSpotIdx == -1) return false;

    vector<int> path = reconstructRoute(all.prev, spots[bestSpotIdx].pos);
    // path[0] == p.pos (現在地) なので、新規に通過するのは path[1..]。
    for(size_t i = 1; i < path.size(); i++){
        p.route.push_back(path[i]);
        p.waitLog.push_back(0);
    }
    p.remSteps -= all.dist[spots[bestSpotIdx].pos];
    p.remFuel  -= all.fuelDist[spots[bestSpotIdx].pos];
    p.pos = spots[bestSpotIdx].pos;

    // 経路上で新規に通過した全セルについて、スポットならボーナス回収する
    // (ちょうど選んだ目的地だけでなく、通り道にあるスポットも同時に取れるルール)。
    //
    // [修正・重要] 目的地が「今いる場所そのもの」(distance=0。在庫が複数残っている
    // 同じスポットに連続でとどまって少しずつ回収する場合)だと path のサイズが1になり
    // (path[0]==p.pos自身のみ)、path[1..]から回すこのループは何も処理しないため、
    // 在庫が全く減らないまま同じ候補を選び続ける無限ループになっていました
    // (在庫stockが2以上のスポットで実際に発生することを確認し、下記の対応で
    //  解消したことも確認済みです)。path.size()==1のときはpath[0]自身も対象に含めます。
    size_t scanFrom = (path.size() == 1) ? 0 : 1;
    for(size_t i = scanFrom; i < path.size(); i++){
        int cell = path[i];
        unordered_map<int,int>::iterator it = spotIndexAtPos.find(cell);
        if(it == spotIndexAtPos.end()) continue;
        int si = it->second;
        if(spots[si].stock <= 0) continue;
        spots[si].stock--;
        int brand = spots[si].brand;
        collectedToday.insert(brand);
        collectedEver.insert(brand);
        p.brandsToday.push_back(brand);
    }

    return true;
}

} // namespace HexudonDetail

// ---- メイン: 1日分の行動計画を決定する -----------------------

inline DayPlanResult planDay(const DayPlanInput& in){
    using namespace HexudonDetail;

    DayPlanResult result;
    result.brandsCollectedEverAfter = in.brandsCollectedEver;

    vector<vector<Edge>> graph = buildDayGraph(in.map);

    vector<SpotInfo> spots = in.spots; // 在庫を減らしていくのでコピー
    unordered_map<int,int> spotIndexAtPos;
    for(size_t i = 0; i < spots.size(); i++) spotIndexAtPos[spots[i].pos] = (int)i;

    set<int> collectedToday;
    set<int>& collectedEver = result.brandsCollectedEverAfter;

    // 巡回車の初期状態
    vector<PatrolState> pats(in.patrols.size());
    for(size_t i = 0; i < in.patrols.size(); i++){
        pats[i].agentIndex = in.patrols[i].agentIndex;
        pats[i].pos = in.patrols[i].pos;
        pats[i].remSteps = in.daySteps;
        pats[i].remFuel = in.patrols[i].fuel;
        pats[i].route.push_back(pats[i].pos);
        pats[i].waitLog.push_back(0);
    }

    // 補給車の初期状態(燃料制約なし。Q&A: 補給車は燃料を使わず移動できる)
    vector<SupplyState> sups(in.supplies.size());
    for(size_t i = 0; i < in.supplies.size(); i++){
        sups[i].agentIndex = in.supplies[i].agentIndex;
        sups[i].pos = in.supplies[i].pos;
        sups[i].remSteps = in.daySteps;
        sups[i].route.push_back(sups[i].pos);
        sups[i].waitLog.push_back(0);
    }

    // 0ステップ目の無料獲得(Q7/A7): 出発地がスポットなら、動く前に1歩待機して回収する。
    // (0ステップ目自体には反映フェーズが無いので、必ず1歩以上そこに留まる必要がある)
    for(size_t i = 0; i < pats.size(); i++){
        PatrolState& p = pats[i];
        unordered_map<int,int>::iterator it = spotIndexAtPos.find(p.pos);
        if(it == spotIndexAtPos.end()) continue;
        int si = it->second;
        if(spots[si].stock <= 0) continue;
        if(p.remSteps < 1) continue;
        p.waitLog.back() += 1; // 出発地点で1歩待機
        p.remSteps -= 1;
        spots[si].stock--;
        int brand = spots[si].brand;
        collectedToday.insert(brand);
        collectedEver.insert(brand);
        p.brandsToday.push_back(brand);
    }

    // 貪欲フェーズ + 燃料切れ時の補給車スケジューリングを、進展が無くなるまで繰り返す。
    const int MAX_ROUNDS = 8;
    for(int round = 0; round < MAX_ROUNDS; round++){
        // [修正] 以前は「1台が完全に行き詰まるまで」を1台ずつ順番に処理していたため、
        // 先に処理される巡回車が遠くの未獲得系列まで独占してしまい、後から処理される
        // 巡回車の近くにあった系列を奪ってしまう恐れがあった。
        // 「全員が1回ずつ前進を試みる」パスを、誰も前進できなくなるまで繰り返すことで、
        // 各巡回車がまず自分の近くの系列を優先的に拾えるようにする(公平な分担)。
        bool progressed = true;
        while(progressed){
            progressed = false;
            for(size_t i = 0; i < pats.size(); i++){
                if(advanceOneSpot(pats[i], graph, spots, spotIndexAtPos, collectedToday, collectedEver)){
                    progressed = true;
                }
            }
        }

        // 燃料切れで足止めされている巡回車を集める
        vector<int> stuckIdx;
        for(size_t i = 0; i < pats.size(); i++){
            if(pats[i].stuckForFuel && pats[i].remSteps > 0) stuckIdx.push_back((int)i);
        }
        if(stuckIdx.empty()) break; // これ以上、補給で救える巡回車はいない

        bool anyRefueled = false;
        vector<bool> supplyUsedThisRound(sups.size(), false);

        for(size_t k = 0; k < stuckIdx.size(); k++){
            PatrolState& p = pats[stuckIdx[k]];

            // 巡回車が今いる場所(足止め地点)に、最も早く着ける未使用の補給車を探す。
            int bestSupply = -1, bestDist = -1;
            AllDist bestAll;
            for(size_t s = 0; s < sups.size(); s++){
                if(supplyUsedThisRound[s]) continue;
                if(sups[s].remSteps <= 0) continue;
                AllDist all = dijkstraAll(sups[s].pos, graph);
                int d = all.dist[p.pos];
                if(d >= 1000000000) continue;
                // [修正] 到着できるだけでなく、合流後に「両者とも1歩共に待機する」
                // 分の余裕(+1)も無いと、後段でremStepsが負になり日計の合計歩数が
                // daySteps を超えてしまう(1歩オーバーするとチーム全体の提出が
                // 無効になるルールのため、これは必ず避ける)。
                if(d + 1 > sups[s].remSteps) continue;
                if(bestSupply == -1 || d < bestDist){
                    bestSupply = (int)s; bestDist = d; bestAll = all;
                }
            }
            if(bestSupply == -1) continue; // このターンは救えなかった(来週...ではなく今日はもう無理)

            SupplyState& sp = sups[bestSupply];
            vector<int> path = reconstructRoute(bestAll.prev, p.pos);
            for(size_t i = 1; i < path.size(); i++){
                sp.route.push_back(path[i]);
                sp.waitLog.push_back(0);
            }
            sp.remSteps -= bestDist;
            sp.pos = p.pos;
            supplyUsedThisRound[bestSupply] = true;

            // 補給車が巡回車と同じセルに1ステップ以上いれば燃料は満タンに補給される。
            // 巡回車側は補給車が来るまでその場で待機する(=待機ステップ数だけ日程を消費)。
            int patrolArrivedAtStep = in.daySteps - p.remSteps;      // 足止め地点に着いた時点の消費ステップ
            int supplyArrivesAtStep = in.daySteps - sups[bestSupply].remSteps; // 補給車がそこに着く時点の消費ステップ
            int meetStep = max(patrolArrivedAtStep, supplyArrivesAtStep);
            int patrolWait = meetStep - patrolArrivedAtStep;
            int supplyWait = meetStep - supplyArrivesAtStep;

            if(patrolWait > 0){
                p.waitLog.back() += patrolWait;
                p.remSteps -= patrolWait;
            }
            if(supplyWait > 0){
                sp.waitLog.back() += supplyWait;
                sp.remSteps -= supplyWait;
            }
            // 合流1ステップ分、両者ともその場に留まって補給を確定させる
            // (補給は「1ステップ以上同一セル」が条件のため)。
            p.waitLog.back() += 1;
            sp.waitLog.back() += 1;
            p.remSteps -= 1;
            sp.remSteps -= 1;

            p.remFuel = in.fuelLimit; // 満タンに補給
            p.stuckForFuel = false;
            anyRefueled = true;
        }

        if(!anyRefueled) break; // 誰も救えなかった -> これ以上ラウンドを回しても意味が無い
    }

    // 残りステップを待機で埋める(行動計画は必ずdaySteps分ぴったりにする必要がある)
    for(size_t i = 0; i < pats.size(); i++){
        if(pats[i].remSteps > 0){
            pats[i].waitLog.back() += pats[i].remSteps;
            pats[i].remSteps = 0;
        }
    }
    for(size_t i = 0; i < sups.size(); i++){
        if(sups[i].remSteps > 0){
            sups[i].waitLog.back() += sups[i].remSteps;
            sups[i].remSteps = 0;
        }
    }

    // ---- route+waitLog を 行動計画(方向0-5 / 待機-N) にエンコードする ----
    for(size_t i = 0; i < pats.size(); i++){
        AgentPlan ap;
        ap.agentIndex = pats[i].agentIndex;
        ap.route = pats[i].route;
        ap.brandsCollectedToday = pats[i].brandsToday;
        ap.finalFuel = pats[i].remFuel;
        int total = 0;
        for(size_t j = 0; j + 1 < pats[i].route.size(); j++){
            int from = pats[i].route[j];
            int to   = pats[i].route[j+1];
            // [修正] route[j]での待機は、route[j]から離れる移動の"前"に
            // 実行しなければならない。waitLog[j]は「route[j]に到着した後、
            // 次の移動を始めるまでの間の待機」を表すため、移動を先に出力すると
            // スポット獲得や補給車との合流が実際とは別のセルで起きたことに
            // なってしまう(内部の在庫/燃料計算とズレる)。
            if(pats[i].waitLog[j] > 0){
                ap.actions.push_back(-pats[i].waitLog[j]);
                total += pats[i].waitLog[j];
            }
            int dir = in.map.directionTo(from, to);
            ap.actions.push_back(dir);
            CellCost c = in.map.costOf(from);
            total += c.step;
        }
        // 最後のセルでの待機(移動せず終日そこにいる/最後に待機、の分もここでまとめて処理)
        if(!pats[i].waitLog.empty() && pats[i].waitLog.back() > 0){
            ap.actions.push_back(-pats[i].waitLog.back());
            total += pats[i].waitLog.back();
        }
        ap.totalSteps = total;
        result.patrolPlans.push_back(ap);
    }
    for(size_t i = 0; i < sups.size(); i++){
        AgentPlan ap;
        ap.agentIndex = sups[i].agentIndex;
        ap.route = sups[i].route;
        int total = 0;
        for(size_t j = 0; j + 1 < sups[i].route.size(); j++){
            int from = sups[i].route[j];
            int to   = sups[i].route[j+1];
            // [修正] 巡回車側と同じ理由で、待機は移動より前に出力する。
            if(sups[i].waitLog[j] > 0){
                ap.actions.push_back(-sups[i].waitLog[j]);
                total += sups[i].waitLog[j];
            }
            int dir = in.map.directionTo(from, to);
            ap.actions.push_back(dir);
            CellCost c = in.map.costOf(from);
            total += c.step;
        }
        if(!sups[i].waitLog.empty() && sups[i].waitLog.back() > 0){
            ap.actions.push_back(-sups[i].waitLog.back());
            total += sups[i].waitLog.back();
        }
        ap.totalSteps = total;
        result.supplyPlans.push_back(ap);
    }

    return result;
}

#endif
