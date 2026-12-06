#ifndef SUPPLY_ROUTE_A_STAR_H
#define SUPPLY_ROUTE_A_STAR_H
#include <vector>
#include <set>
#include <queue>
#include <utility>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <numeric>
#include <thread>
#include <atomic>
#include <functional>
#include "GraphType.h"
#include "Dijkstra.h"        // Search_result構造体を流用するため
#include "Mapinfomation.h"
#include "Routeallagents.h"  // AgentDayPlan / planOneAgentDay / advanceAgentOneSpot を再利用するため
#include "Parallel.h"           // 並列処理(OpenMP)
#include "SimulatedAnnealing.h" // 焼きなまし法(採用した計画の仕上げに使う)

using namespace std;

// ============================================================
// 補給車のルート探索(A*)ファイル。
//
// 巡回車(Routeallagents.h)が燃料切れで足止めされた(stuckForFuel==true)とき、
// 最も早くその地点まで来られる補給車を探して合流させ、満タンまで補給する。
// 補給車自体は燃料制約を受けずに移動できる(Q&A: 補給車は燃料を消費しない)ため、
// このA*探索では燃料は考慮せず、ステップ数のみを最小化する。
//
// マップは最大8x8=64マス程度なのでDijkstraでも実用上は十分速いが、ユーザーから
// 「A*で」という明示的な指定があったため、目的地1件に対して働く本来のA*
// (astarToTarget)をここに実装している。ヒューリスティックには表1のうち
// 最小コストの地形(道路・順調=1ステップ)を根拠にした「実際のコストを
// 絶対に超えない(admissible)」値を使っている。
// ============================================================

// ---- ヘキサ距離ヒューリスティック ----------------------------

// セル番号(row*Height_Width+col)を軸座標(axial座標, q/r)に変換する。
// 「偶数行が右にずれる」座標系(HexGrid.h/Graph.hのneighbor()と同じ前提)向けの
// 標準変換式(q = col - floor((row + row%2)/2), r = row)。
// 行の偶奇によらず隣接6方向の(dq,dr)が一定になることを手計算で確認済みで、
// さらにtest_supplyroute.cppでHexGrid.hのneighbor()と実際に突き合わせて検証している。
struct AxialCoord{ int q; int r; };
inline AxialCoord toAxialCoord(int cell, int Height_Width){
    int row = cell / Height_Width;
    int col = cell % Height_Width;
    int q = col - (row + (row & 1)) / 2;
    return AxialCoord{q, row};
}

inline int hexAxialDistance(int a, int b, int Height_Width){
    AxialCoord ca = toAxialCoord(a, Height_Width);
    AxialCoord cb = toAxialCoord(b, Height_Width);
    int dq = ca.q - cb.q;
    int dr = ca.r - cb.r;
    int adq  = dq < 0 ? -dq : dq;
    int adr  = dr < 0 ? -dr : dr;
    int sum  = dq + dr;
    int adqr = sum < 0 ? -sum : sum;
    return (adq + adr + adqr) / 2;
}

// 表1のうち最小のステップコスト(道路・順調 = 1)。
// A*のヒューリスティックが「実際のコストを絶対に超えない(admissible)」ことを
// 保証するための係数。表1の数値が変わった場合はここも要更新。
const int MIN_TERRAIN_STEP_COST = 1;

inline int astarHeuristic(int cell, int target, int Height_Width){
    return MIN_TERRAIN_STEP_COST * hexAxialDistance(cell, target, Height_Width);
}

// ---- A*本体(単一始点・単一目的地) ----------------------------

// startからtargetまでの最短経路をA*で求める。補給車は燃料を消費しないため
// fuel関連の項目(Search_result.fuel/fuelProgress)は使わず既定値のままにする。
//
// [実装メモ] 優先度付きキューには f=g+h を積む。同じセルに対して古い
// (既により良い経路が見つかった後の)エントリが残っている場合があるので、
// 取り出した時に g = f - h から実際のgを逆算し、dist[]の確定値より
// 悪ければ読み捨てる(dist[]自体にはgだけを保存しているため)。
inline Search_result astarToTarget(int start, int target, const vector<vector<Edge>>& graph, int Height_Width){
    const int INF = 1000000000;
    const int n = (int)graph.size();
    Search_result result;

    if(start < 0 || start >= n || target < 0 || target >= n){
        return result; // result.ok == false のまま
    }

    vector<int> dist(n, INF);
    vector<int> prev(n, -1);
    priority_queue<pair<int,int>, vector<pair<int,int>>, greater<pair<int,int>>> que;

    dist[start] = 0;
    que.push({astarHeuristic(start, target, Height_Width), start});

    while(!que.empty()){
        pair<int,int> cur = que.top(); que.pop();
        int f = cur.first;
        int idx = cur.second;
        int g = f - astarHeuristic(idx, target, Height_Width);
        if(g > dist[idx]) continue; // 古いエントリ(すでにもっと良い経路が見つかっている)
        if(idx == target) break;    // 目的地までの最短距離が確定

        for(const Edge& e : graph[idx]){
            int to = e.to;
            int ng = g + e.weight;
            if(ng < dist[to]){
                dist[to] = ng;
                prev[to] = idx;
                que.push({ng + astarHeuristic(to, target, Height_Width), to});
            }
        }
    }

    if(dist[target] >= INF){
        return result; // 到達不能
    }

    vector<int> route;
    for(int cur = target; cur != -1; cur = prev[cur]){
        route.push_back(cur);
    }
    reverse(route.begin(), route.end());

    result.ok = true;
    result.targetSpot = target;
    result.cost = dist[target];
    result.route = route;
    return result;
}

// ---- 補給車の状態と、巡回車の救助スケジューリング --------------

// 補給車1台分の、現在までに確定したルートの状態(Routeallagents.hのAgentDayPlanと対になる構造)。
struct SupplyDayPlan {
    int supplyIndex = -1;
    int pos = -1;
    int remSteps = 0;
    vector<int> route;    // 通過するセル列(出発地点を含む)
    vector<int> waitLog;  // routeと同じ添字。route[i]到着後、次に動き出すまでの待機ステップ数
};

// 燃料切れで足止め中の巡回車stを、最も早く到着できる補給車で救助できるか試す。
// 救助できればtrueを返し、st(燃料満タンに補給・stuckForFuel解除・待機ログ更新)と
// supplyPlans(往路ルート・待機ログ・残りステップを更新)の両方を書き換える。
// 救助できる補給車が無ければfalseを返し、両者とも変更しない。
//
// [ロジック] 先に納品した一体型プランナー(DayPlanner.h)で検証済みの
// 「合流タイミング」の考え方をそのまま移植している:
//   - 到達できるだけでなく、到着後に「両者が1歩共に待機する」分の余裕(+1)も
//     無ければ、そもそも今日中には間に合わない(候補から除外)。
//   - 巡回車が足止め地点に着いた時刻と、補給車がそこに着く時刻の
//     どちらか遅い方(meetStep)に合わせて、早く着いた側がその分だけ待機する。
//   - 合流が確定したら、補給(1ステップ以上の同一セル滞在が条件)のため、
//     両者ともさらに1ステップぶん、その場に留まる。
inline bool tryRescueStuckAgent(AgentDayPlan& st, vector<SupplyDayPlan>& supplyPlans, const vector<vector<Edge>>& graph, int Height_Width){
    int dayBudget = daySteps[day - 1];
    int patrolArrivedAtStep = dayBudget - st.remSteps; // 足止め地点に着いた時点の消費ステップ

    int bestSupply = -1;
    Search_result bestPath;

    for(size_t s = 0; s < supplyPlans.size(); s++){
        if(supplyPlans[s].remSteps <= 0) continue;
        Search_result r = astarToTarget(supplyPlans[s].pos, st.pos, graph, Height_Width);
        if(!r.ok) continue;
        int supplyArrive = (dayBudget - supplyPlans[s].remSteps) + r.cost;
        int meet = max(patrolArrivedAtStep, supplyArrive);
        int extra = (meet == 0) ? 1 : 0;
        if(r.cost + extra > supplyPlans[s].remSteps) continue;
        if(bestSupply == -1 || r.cost < bestPath.cost){
            bestSupply = (int)s;
            bestPath = r;
        }
    }

    if(bestSupply == -1) return false; // 今日はもう救助できる補給車がいない

    SupplyDayPlan& sp = supplyPlans[bestSupply];
    for(size_t i = 1; i < bestPath.route.size(); i++){
        sp.route.push_back(bestPath.route[i]);
        sp.waitLog.push_back(0);
    }
    sp.remSteps -= bestPath.cost;
    sp.pos = st.pos;

    int supplyArrivesAtStep = dayBudget - sp.remSteps;
    int meetStep = max(patrolArrivedAtStep, supplyArrivesAtStep);
    int patrolWait = meetStep - patrolArrivedAtStep;
    int supplyWait = meetStep - supplyArrivesAtStep;

    if(patrolWait > 0){
        st.waitLog.back() += patrolWait;
        st.remSteps -= patrolWait;
    }
    if(supplyWait > 0){
        sp.waitLog.back() += supplyWait;
        sp.remSteps -= supplyWait;
    }
    if(meetStep == 0){
        st.waitLog.back() += 1;
        sp.waitLog.back() += 1;
        st.remSteps -= 1;
        sp.remSteps -= 1;
    }
    st.remFuel = fuelLemit; // 満タンに補給
    st.stuckForFuel = false;
    return true;
}

// ---- 途中で落ち合う合流 ------------------------------------------------
// 上の tryRescueStuckAgent() は「補給車が巡回車のところまで行く」方式で、巡回車は
// 補給車が着くまでその場で待つ。こちらは巡回車も残りの燃料で動き、
// 両者が一番早く落ち合えるセルで合流する(待ち時間と補給車の移動が短くなる)。
// 巡回車が燃料の残りで動ける範囲のうち、補給車と一番早く落ち合えるセルを選んで合流する。
//   合流時刻 = max(巡回車の到着時刻, 補給車の到着時刻) が最小のセル
//   同じ時刻なら、巡回車の移動が少ないセル(=なるべく今の場所の近く)
inline bool tryRescueAtMeetingCell(AgentDayPlan& st, vector<SupplyDayPlan>& supplyPlans, set<int>& collectedToday,
                                   const vector<vector<Edge>>& graph, int Height_Width){
    const int dayBudget = daySteps[day - 1];
    const int tp = dayBudget - st.remSteps;

    // 巡回車: 速い道と、燃料の少ない道の2通りを調べる
    AllDist fast, thrifty;
    fast.build(st.pos, graph, 0);
    thrifty.build(st.pos, graph, 100000);

    int bestS = -1, bestCell = -1, bestMeet = 0, bestPStep = 0; bool bestThrifty = false;
    for(size_t s = 0; s < supplyPlans.size(); s++){
        if(supplyPlans[s].remSteps <= 0) continue;
        const int ts = dayBudget - supplyPlans[s].remSteps;
        AllDist sd; sd.build(supplyPlans[s].pos, graph, 0);
        for(int c = 0; c < (int)graph.size(); c++){
            if(!sd.reach(c) || !fast.reach(c)) continue;
            int pStep; bool useThrifty;
            if(fast.fuelD[c] <= st.remFuel){ pStep = fast.stepD[c]; useThrifty = false; }
            else if(thrifty.fuelD[c] <= st.remFuel){ pStep = thrifty.stepD[c]; useThrifty = true; }
            else continue; // 燃料が足りず、このセルまでは行けない
            int meet = max(tp + pStep, ts + sd.stepD[c]);
            if(meet == 0) meet = 1; // 0ステップ目には反映フェーズがないので1ステップ待つ
            if(meet > dayBudget) continue;
            if(bestS == -1 || meet < bestMeet || (meet == bestMeet && pStep < bestPStep)){
                bestS = (int)s; bestCell = c; bestMeet = meet; bestPStep = pStep; bestThrifty = useThrifty;
            }
        }
    }
    if(bestS == -1) return false;

    // 巡回車を合流セルまで動かす(途中のスポットで取れる分は取る)
    vector<int> ppath = bestThrifty ? thrifty.path(bestCell) : fast.path(bestCell);
    for(size_t i = 1; i < ppath.size(); i++){
        st.route.push_back(ppath[i]);
        st.waitLog.push_back(0);
        for(size_t k = 0; k < pos.size(); k++){
            if(pos[k] != ppath[i] || stocks[k] <= 0 || st.collectedSpots.count((int)k)) continue;
            st.collectedSpots.insert((int)k);
            stocks[k]--;
            collectedToday.insert(Brand[k]);
            brandsCollectedEver.insert(Brand[k]);
            st.brandsCollectedToday.push_back(Brand[k]);
        }
    }
    st.pos = bestCell;
    int pArrive = tp + bestPStep;
    st.waitLog.back() += bestMeet - pArrive;
    st.remSteps = dayBudget - bestMeet;

    // 補給車を合流セルまで動かす(経路はA*)
    SupplyDayPlan& sp = supplyPlans[bestS];
    Search_result r = astarToTarget(sp.pos, bestCell, graph, Height_Width);
    for(size_t i = 1; i < r.route.size(); i++){
        sp.route.push_back(r.route[i]);
        sp.waitLog.push_back(0);
    }
    int sArrive = (dayBudget - sp.remSteps) + r.cost;
    sp.waitLog.back() += bestMeet - sArrive;
    sp.remSteps = dayBudget - bestMeet;
    sp.pos = bestCell;

    st.remFuel = fuelLemit;
    st.stuckForFuel = false;
    st.rescued = true;
    st.lastMeetIdx = (int)st.route.size() - 1;
    return true;
}

// ---- 回る順番の入れ替え(局所探索) ----------------------------------------
//
// 「一番近いスポットへ行く」を繰り返して作った順番は、遠回りになっていることが多い。
// 同じ日のうちなら、どの順番で回っても取れるうどんは同じなので、
//   1) その巡回車が回るスポットの順番を入れ替えて、移動が一番短くなる順番を探す
//      (1か所を別の位置へ移す / ある区間を逆順にする、を良くならなくなるまで繰り返す)
//   2) 短くなって余ったステップで、さらに先のスポットへ進む
// 補給車と合流した巡回車は、合流の場所と時刻がずれてしまうので対象外。
thread_local bool planTourOpt = false; // この試行で順番の入れ替えを行うか(多試行探索が毎回決める)
// 燃料が厳しい日か(多試行探索が決める)。燃料が厳しい日は、スポットの差し込みで燃料を
// 使いすぎると翌日の種類数が落ちるので、差し込みを行わない。
thread_local bool planFuelTight = false;

// あるセルから全セルへの道(その日の道路状況で1回だけ計算して使い回す)。キーは(セル, 燃料の節約度)
thread_local map<pair<int,int>, AllDist> tourDistCache;
inline const AllDist& tourDistFrom(int cell){
    pair<int,int> key(cell, planFuelWeight);
    auto it = tourDistCache.find(key);
    if(it == tourDistCache.end()){
        AllDist d; d.build(cell, graph, planFuelWeight);
        it = tourDistCache.emplace(key, std::move(d)).first;
    }
    return it->second;
}

inline bool tryRescueAtMeetingCell(AgentDayPlan& st, vector<SupplyDayPlan>& supplyPlans, set<int>& collectedToday,
                                   const vector<vector<Edge>>& graph, int Height_Width);

inline void improvePatrolTour(AgentDayPlan& st, set<int>& collectedToday, vector<SupplyDayPlan>& supplyPlans){
    if(st.rescued || st.route.size() < 2) return;
    for(size_t i = 1; i < st.waitLog.size(); i++) if(st.waitLog[i] != 0) return; // 途中で待機している計画は対象外
    const int N = daySteps[day - 1];
    const int start = st.route[0];
    const int w0 = st.waitLog[0];
    const int startFuel = AgentFuel[st.agentIndex];

    // 今の計画で回っているスポットのセルを、回る順に並べる(出発地点は除く)
    set<int> spotCells;
    for(int k : st.collectedSpots) spotCells.insert(pos[k]);
    vector<int> seq; set<int> seen;
    for(size_t i = 1; i < st.route.size(); i++){
        int c = st.route[i];
        if(c != start && spotCells.count(c) && !seen.count(c)){ seq.push_back(c); seen.insert(c); }
    }
    const int k = (int)seq.size();
    if(k < 3) return;

    // 道の長さは「ステップ数×4 + 燃料×節約度」で比べる(節約する試行では燃料も考える)
    auto legKey = [&](int a, int b) -> long long { return tourDistFrom(a).key[b]; };
    auto total = [&](const vector<int>& s) -> long long {
        long long t = legKey(start, s[0]);
        for(int i = 0; i + 1 < (int)s.size(); i++) t += legKey(s[i], s[i + 1]);
        return t;
    };
    const long long origKey = (long long)(N - st.remSteps - w0) * 4 + (long long)(startFuel - st.remFuel) * planFuelWeight;
    long long best = total(seq);

    bool improved = true;
    int guard = 0;
    while(improved && guard++ < 50){
        improved = false;
        // 1か所を別の位置へ移す
        for(int i = 0; i < k && !improved; i++){
            for(int j = 0; j < k && !improved; j++){
                if(i == j) continue;
                vector<int> t = seq;
                int v = t[i]; t.erase(t.begin() + i); t.insert(t.begin() + j, v);
                long long c = total(t);
                if(c < best){ best = c; seq = t; improved = true; }
            }
        }
        // ある区間を逆順にする
        for(int i = 0; i < k && !improved; i++){
            for(int j = i + 1; j < k && !improved; j++){
                vector<int> t = seq;
                reverse(t.begin() + i, t.begin() + j + 1);
                long long c = total(t);
                if(c < best){ best = c; seq = t; improved = true; }
            }
        }
    }
    // 新しい順番でのステップ数と燃料
    int steps = 0, fuel = 0, prevCell = start;
    for(int c : seq){ const AllDist& d = tourDistFrom(prevCell); steps += d.stepD[c]; fuel += d.fuelD[c]; prevCell = c; }
    if(steps > N - w0 || fuel > startFuel) return;

    // まだ取っていないスポットを、回る順番の「一番遠回りが少ない位置」に差し込む(最安挿入)。
    // 今日まだ誰も取っていない系列のスポットを優先し、その中では遠回りが少ないものから入れる。
    // ステップ数と燃料が収まる限りくり返す。
    int inserted = 0;
    if(!planFuelTight){
        set<int> seqCells(seq.begin(), seq.end());
        while(true){
            int bestQ = -1, bestPos = -1, bestD = 0, bestF = 0; bool bestNew = false;
            for(size_t q = 0; q < pos.size(); q++){
                int c = pos[q];
                if(stocks[q] <= 0 || st.collectedSpots.count((int)q)) continue;
                if(c == start || seqCells.count(c)) continue;
                bool isNew = !collectedToday.count(Brand[q]);
                if(bestQ != -1 && bestNew && !isNew) continue;
                const AllDist& fromC = tourDistFrom(c);
                for(int i = 0; i <= (int)seq.size(); i++){
                    int prv = (i == 0) ? start : seq[i - 1];
                    const AllDist& dp = tourDistFrom(prv);
                    if(!dp.reach(c)) continue;
                    int dS = dp.stepD[c], dF = dp.fuelD[c];
                    if(i < (int)seq.size()){
                        int nxt = seq[i];
                        if(!fromC.reach(nxt)) continue;
                        dS += fromC.stepD[nxt] - dp.stepD[nxt];
                        dF += fromC.fuelD[nxt] - dp.fuelD[nxt];
                    }
                    if(steps + dS > N - w0 || fuel + dF > startFuel) continue;
                    bool better = (bestQ == -1) || (isNew && !bestNew) || (isNew == bestNew && dS < bestD);
                    if(better){ bestQ = (int)q; bestPos = i; bestD = dS; bestF = dF; bestNew = isNew; }
                }
            }
            if(bestQ == -1) break;
            seq.insert(seq.begin() + bestPos, pos[bestQ]);
            seqCells.insert(pos[bestQ]);
            steps += bestD; fuel += bestF;
            inserted++;
        }
    }
    if(best >= origKey && inserted == 0) return; // 短くもならず、差し込めるスポットもなかった

    // 計画を作り直す
    vector<int> route; route.push_back(start);
    prevCell = start;
    for(int c : seq){
        vector<int> pth = tourDistFrom(prevCell).path(c);
        for(size_t i = 1; i < pth.size(); i++) route.push_back(pth[i]);
        prevCell = c;
    }
    st.route = route;
    st.waitLog.assign(route.size(), 0);
    st.waitLog[0] = w0;
    st.remSteps = N - w0 - steps;
    st.remFuel = startFuel - fuel;
    st.pos = seq.back();
    st.stuckForFuel = false;

    // 新しい道の途中にあるスポットで、まだ取っていないものがあれば取る
    for(size_t i = 1; i < route.size(); i++){
        for(size_t q = 0; q < pos.size(); q++){
            if(pos[q] != route[i] || stocks[q] <= 0 || st.collectedSpots.count((int)q)) continue;
            st.collectedSpots.insert((int)q);
            stocks[q]--;
            collectedToday.insert(Brand[q]);
            brandsCollectedEver.insert(Brand[q]);
            st.brandsCollectedToday.push_back(Brand[q]);
        }
    }

    // 余ったステップで、さらに先へ進む(燃料が切れたら補給車を呼ぶ)
    while(advanceAgentOneSpot(st, collectedToday)){ }
    while(st.stuckForFuel && st.remSteps > 0){
        if(!tryRescueAtMeetingCell(st, supplyPlans, collectedToday, graph, Height_Width)) break;
        bool progressed = false;
        while(advanceAgentOneSpot(st, collectedToday)) progressed = true;
        if(!progressed) break;
    }
}

// ---- 巡回車1台ぶんを、補給車による救助込みで最後まで計画する ------------

// planOneAgentDay(Routeallagents.h)で燃料切れになるところまで進めた後、
// 救助できる限り補給車を呼んで満タンにし、advanceAgentOneSpot(Routeallagents.h)で
// 続きを進める、を繰り返す。Routeallagents.h側の関数は一切変更していない。
inline AgentDayPlan planOneAgentDayWithSupply(int agentIndex, set<int>& collectedToday, vector<SupplyDayPlan>& supplyPlans, const vector<vector<Edge>>& graph, int Height_Width){
    AgentDayPlan st = planOneAgentDay(agentIndex, collectedToday);

    while(st.stuckForFuel && st.remSteps > 0){
        bool rescued = tryRescueAtMeetingCell(st, supplyPlans, collectedToday, graph, Height_Width);
        if(!rescued) break; // 今日はもう救助できない
        bool progressed = false;
        while(advanceAgentOneSpot(st, collectedToday)){
            progressed = true; /* 補給後、進められるだけ進める */
        }
        // 満タンにしても1か所も進めなかった(満タンでも届かない候補しか残っていない)なら終わり。
        // これが無いと、時間が進まないまま「補給→進めない」を繰り返して止まらなくなる。
        if(!progressed) break;
    }
    return st;
}

// ---- 系列の分担: その日の最初に「どの系列を誰が取るか」を決める --------------
//
// 1台ずつ「一番近い系列」から取っていくと、遠い角にしかない系列が最後まで
// 残り、誰も取りに行かないまま日が終わることがある(日別系列数が1減る)。
// そこで日の最初に、各系列を「その系列のスポットに一番近い巡回車」に割り当てる。
//   ・取りに行きにくい系列(一番近い車からでも遠い系列)から先に割り当てる
//   ・1台に偏らないよう、1台あたりの担当数に上限(系列数÷台数の切り上げ+1)を設ける
//   ・今日のステップ数か今の燃料で届かない車には割り当てない
// 割り当てられた系列は、その車の探索でtier3(他の車の担当より優先)になる。
inline void assignBrandsToPatrols(const vector<vector<Edge>>& graph){
    brandOwner.clear();
    const int INF = 1000000000;
    const int n = (int)Agents.size();
    if(n == 0) return;
    int dayBudget = daySteps[day - 1];

    // 各巡回車の出発地点から全セルへの最短ステップ数と燃料
    vector<vector<int>> dist(n), fuelD(n);
    for(int i = 0; i < n; i++){
        dist[i].assign(graph.size(), INF);
        fuelD[i].assign(graph.size(), 0);
        priority_queue<pair<int,int>, vector<pair<int,int>>, greater<pair<int,int>>> que;
        dist[i][Agents[i]] = 0; que.push({0, Agents[i]});
        while(!que.empty()){
            int d = que.top().first, u = que.top().second; que.pop();
            if(d > dist[i][u]) continue;
            for(const Edge& e : graph[u]){
                if(d + e.weight < dist[i][e.to]){
                    dist[i][e.to] = d + e.weight;
                    fuelD[i][e.to] = fuelD[i][u] + e.fuel;
                    que.push({dist[i][e.to], e.to});
                }
            }
        }
    }

    // 系列ごとに、各車からその系列のスポットまでの最短ステップ数(届かなければINF)
    map<int, vector<int>> brandDist;
    for(size_t k = 0; k < pos.size(); k++){
        if(stocks[k] <= 0) continue;
        vector<int>& bd = brandDist[Brand[k]];
        if(bd.empty()) bd.assign(n, INF);
        for(int i = 0; i < n; i++){
            int d = dist[i][pos[k]];
            if(d > dayBudget || fuelD[i][pos[k]] > AgentFuel[i]) continue;
            bd[i] = min(bd[i], d);
        }
    }

    // 取りに行きにくい系列(一番近い車でも遠い)から順に割り当てる
    vector<pair<int,int>> order; // (一番近い車までの距離, 系列)
    for(auto& kv : brandDist){
        int best = *min_element(kv.second.begin(), kv.second.end());
        if(best < INF) order.push_back({best, kv.first});
    }
    sort(order.rbegin(), order.rend());

    int cap = ((int)order.size() + n - 1) / n + 1;
    vector<int> load(n, 0);
    for(auto& ob : order){
        const vector<int>& bd = brandDist[ob.second];
        int who = -1;
        for(int i = 0; i < n; i++){
            if(bd[i] >= INF || load[i] >= cap) continue;
            if(who == -1 || bd[i] < bd[who]) who = i;
        }
        if(who == -1) continue;
        brandOwner[ob.second] = who;
        load[who]++;
    }
}

// ---- 日の終わりに、補給車を燃料の少ない巡回車のところへ寄せる ------------
//
// 補足資料A6より、最終ステップにも反映フェーズ(補給)がある。巡回車はその日の
// 行動を終えた位置で最後まで待機するので、補給車がその日のうちに同じセルへ
// 着けば、日の終わりまでに満タンになり、翌朝は満タンで出発できる。
// 燃料の少ない巡回車から順に、その日のうちに着ける補給車のうち一番近い1台を割り当てる。
inline void moveSuppliesToLowFuelPatrols(vector<AgentDayPlan>& patrols,
                                         vector<SupplyDayPlan>& supplyPlans,
                                         const vector<vector<Edge>>& graph,
                                         int Height_Width,
                                         int firstTarget = -1){
    // firstTarget: 最優先で補給する巡回車の番号(agentIndex)。-1 なら燃料の少ない順。
    if(day >= (int)daySteps.size()) return; // 最終日は翌日がないので何もしない

    // 燃料の少ない順に並べる(満タンの車は対象外)
    vector<int> order;
    for(size_t i = 0; i < patrols.size(); i++){
        if(patrols[i].remFuel < fuelLemit) order.push_back((int)i);
    }
    sort(order.begin(), order.end(), [&](int a, int b){
        bool fa = (patrols[a].agentIndex == firstTarget), fb = (patrols[b].agentIndex == firstTarget);
        if(fa != fb) return fa;
        return patrols[a].remFuel < patrols[b].remFuel;
    });

    vector<bool> used(supplyPlans.size(), false);
    for(int pi : order){
        AgentDayPlan& st = patrols[pi];
        int best = -1;
        Search_result bestPath;
        for(size_t s = 0; s < supplyPlans.size(); s++){
            if(used[s]) continue;
            Search_result r = astarToTarget(supplyPlans[s].pos, st.pos, graph, Height_Width);
            if(!r.ok) continue;
            if(r.cost > supplyPlans[s].remSteps) continue; // 今日中に着けない
            if(best == -1 || r.cost < bestPath.cost){ best = (int)s; bestPath = r; }
        }
        if(best == -1) continue;

        SupplyDayPlan& sp = supplyPlans[best];
        for(size_t i = 1; i < bestPath.route.size(); i++){
            sp.route.push_back(bestPath.route[i]);
            sp.waitLog.push_back(0);
        }
        sp.remSteps -= bestPath.cost;
        sp.pos = st.pos;
        used[best] = true;
        st.remFuel = fuelLemit; // 日の終わりまでに満タンになる(翌日の燃料)
    }
}

// 全巡回車をまとめて処理する(補給車込み版)。戻り値は{巡回車の計画一覧, 補給車の計画一覧}。
//
// [設計] Routeallagents.hのplanAllAgentsDayと同じく「1台ずつ」処理する。
// 補給車が複数いる場合、その時点でまだ使い切っていない(前の救助の余りがある)
// 補給車の中から、足止め地点に最も早く着ける1台が選ばれる。
// 先に処理された巡回車が補給車の残りステップを多く使ってしまい、後の巡回車が
// 救助されにくくなる可能性がある点は、Routeallagents.hの系列多様性のくだりと
// 同じ「1台ずつ処理する」ことによるトレードオフです(気になる場合はお知らせください)。
// 巡回車を計画する順番。planAllAgentsDayWithSupply() の多試行探索が設定する。
thread_local vector<int> patrolOrder;

inline pair<vector<AgentDayPlan>, vector<SupplyDayPlan>> planAllAgentsDayCore(bool useBrandAssign){
    set<int> collectedToday;
    vector<AgentDayPlan> patrolResults;
    vector<SupplyDayPlan> supplyPlans;

    supplyPlans.reserve(SupplyAgents.size());
    for(size_t i = 0; i < SupplyAgents.size(); i++){
        SupplyDayPlan sp;
        sp.supplyIndex = (int)i;
        sp.pos = SupplyAgents[i];
        sp.remSteps = daySteps[day - 1];
        sp.route.push_back(sp.pos);
        sp.waitLog.push_back(0);
        supplyPlans.push_back(sp);
    }

    // その日の最初に、どの系列を誰が取るかを決める(useBrandAssign=false なら分担なし)
    if(useBrandAssign) assignBrandsToPatrols(graph);
    else brandOwner.clear();

    // 巡回車を計画する順番(空なら 0,1,2,... の順)。多試行探索が毎回入れ替える。
    vector<int> order = patrolOrder;
    if(order.size() != Agents.size()){
        order.resize(Agents.size());
        iota(order.begin(), order.end(), 0);
    }
    for(int i : order){
        patrolResults.push_back(planOneAgentDayWithSupply(i, collectedToday, supplyPlans, graph, Height_Width));
    }

    // 回る順番を入れ替えて移動を短くし、余ったステップでさらに進む(2周まで)
    if(planTourOpt){
        for(int pass = 0; pass < 2; pass++)
            for(auto& st : patrolResults) improvePatrolTour(st, collectedToday, supplyPlans);
    }

    // [変更] 日の終わりの補給車の移動は、呼び出し側(多試行探索)で行う
    // (翌日の見積もりでも同じ処理を使うため)。
    return make_pair(patrolResults, supplyPlans);
}


// ============================================================
// 余った回答時間を使って、たくさんの計画を試して一番良いものを採用する(多試行探索)
//
// 1回の計画は数ミリ秒で終わるので、1日の回答時間(60秒)のうち PLAN_TIME_LIMIT_SEC 秒だけ、
//   ・巡回車を計画する順番(ランダムに入れ替え)
//   ・系列の分担を使うかどうか
//   ・揺らぎ(一番近い候補をときどき見送る確率)
//   ・燃料の節約度(速い道を選ぶか、燃料の少ない道を選ぶか)
// を変えながら計画を作り直し、計画の良さが一番高いものを採用する。
// 計画の良さは (今日取れる系列数, 玉数, 巡回車の残り燃料の合計) の順で比べる。
// 回答受付の終了時刻(endsAt)が近いときは、その PLAN_SAFETY_SEC 秒前で打ち切る。
// ============================================================
// ROUTE-MINING PATCH (Nov-28): P37_TIME_SCALE env multiplies the plan time
// limit for offline deep-search runs (mine near-optimal routes on the 5
// live boards with ~2min/day). Live default unchanged (40s). endsAt clamp
// stays active so the real deadline is still honored.
const double PLAN_TIME_LIMIT_SEC = 40.0; // 1日に計画に使う最大の秒数
const double PLAN_SAFETY_SEC     = 10.0; // 回答受付の終了時刻の何秒前までに必ず終えるか
inline double planTimeLimitScaled(){
    const char* e = getenv("P37_TIME_SCALE");
    double s = e ? atof(e) : 1.0;
    if (s <= 0) s = 1.0;
    return PLAN_TIME_LIMIT_SEC * s;
}
inline double planSafetyScaled(){
    const char* e = getenv("P37_TIME_SCALE");
    double s = e ? atof(e) : 1.0;
    if (s <= 0) s = 1.0;
    return PLAN_SAFETY_SEC * s;
}
extern long long endsAt;                 // DailyInfo.h: その日の回答受付終了時刻(UNIX時間)

struct PlanScore {
    int brands = 0, balls = 0, fuel = 0;
    bool operator>(const PlanScore& o) const {
        if(brands != o.brands) return brands > o.brands;
        if(balls  != o.balls)  return balls  > o.balls;
        return fuel > o.fuel;
    }
};

inline PlanScore planScore(const vector<AgentDayPlan>& plans){
    PlanScore sc;
    set<int> brands;
    for(const auto& p : plans){
        for(int b : p.brandsCollectedToday) brands.insert(b);
        sc.balls += (int)p.brandsCollectedToday.size();
        sc.fuel  += p.remFuel;
    }
    sc.brands = (int)brands.size();
    return sc;
}

// ============================================================
// 翌日の見積もり
//
// 今日の終了状態(巡回車・補給車の位置と燃料)から、翌日の計画を何通りか試しに作り、
// 一番良いものの良さを返す。「今日は少し損でも燃料を残した方が翌日たくさん取れる」
// かどうかを比べるために使う。翌日の道路状況はまだ分からないので、今日のままと仮定する。
// ============================================================
extern vector<int> maxStocks;        // PreMatchInfo.h: 各スポットの在庫の上限(毎日ここまで戻る)
const int ESTIMATE_TRIALS = 16;      // 翌日の見積もりで試す計画の数

// [UPGRADE R4a] next-day road-status overlay (TrafficPredictP37.h).
// Empty = disabled (legacy "tomorrow = today" behavior). When non-empty it
// holds the PREDICTED status per cell id for day+1; estimateNextDay rebuilds
// Cost/graph from it for the rollout so fuel/step estimates stop freezing
// today's traffic.
vector<int> predictedRoadOverlay; // [cell] predicted status, or empty

inline PlanScore estimateNextDay(vector<AgentDayPlan> patrols, vector<SupplyDayPlan> supplies, int fw, int firstTarget = -1){
    // 日の終わりの補給車の移動も含めて見積もる
    moveSuppliesToLowFuelPatrols(patrols, supplies, graph, Height_Width, firstTarget);

    // 書き換える変数を覚えておす(最後に元に戻す)
    const vector<int> sAgents = Agents, sFuel = AgentFuel, sSupply = SupplyAgents, sStocks = stocks, sOrder = patrolOrder;
    const set<int> sEver = brandsCollectedEver;
    const map<int,int> sOwner = brandOwner;
    const double sNoise = planNoise;
    const int sFw = planFuelWeight;

    for(const auto& p : patrols){ Agents[p.agentIndex] = p.pos; AgentFuel[p.agentIndex] = p.remFuel; }
    for(const auto& sp : supplies) SupplyAgents[sp.supplyIndex] = sp.pos;
    day += 1;
    planNoise = 0.0; patrolOrder.clear();
    // [UPGRADE R4a] NOTE: the PREDICTED next-day road overlay is applied by
    // the caller (planAllAgentsDayWithSupply) ONCE, single-threaded, around
    // the parallel estimateWorker fan-out. Swapping the global
    // RoadStatus/Cost/graph INSIDE this function raced the other worker
    // threads (heap corruption) — this function runs concurrently.

    PlanScore best; bool has = false;
    vector<int> ord(Agents.size());
    iota(ord.begin(), ord.end(), 0);
    for(int t = 0; t < ESTIMATE_TRIALS; t++){
        stocks = maxStocks;
        brandsCollectedEver = sEver;
        planFuelWeight = (fw > 0 && (t & 2)) ? fw : 0;
        if(t >= 4){
            const double noises[] = {0.0, 0.1, 0.2};
            planNoise = noises[planRng() % 3];
            std::shuffle(ord.begin(), ord.end(), planRng);
            patrolOrder = ord;
        }
        auto plan = planAllAgentsDayCore(t % 2 == 0);
        PlanScore sc = planScore(plan.first);
        if(!has || sc > best){ best = sc; has = true; }
    }

    day -= 1;
    planFuelWeight = sFw;
    Agents = sAgents; AgentFuel = sFuel; SupplyAgents = sSupply; stocks = sStocks; patrolOrder = sOrder;
    brandsCollectedEver = sEver; brandOwner = sOwner; planNoise = sNoise;
    return best;
}

// その計画で補給車が必要になったか(補給車が動いた、または燃料切れで止まった巡回車がいる)。
// 補給車を日の終わりに寄せる前の計画で調べること。
inline bool planNeededSupply(const vector<AgentDayPlan>& patrols, const vector<SupplyDayPlan>& supplies){
    for(const auto& p : patrols) if(p.stuckForFuel) return true;
    for(const auto& sp : supplies) if(sp.route.size() > 1) return true;
    return false;
}

inline pair<vector<AgentDayPlan>, vector<SupplyDayPlan>> planAllAgentsDayWithSupply(){
    using clock = std::chrono::steady_clock;
    const auto start = clock::now();
    double limit = planTimeLimitScaled();
    if(endsAt > 0){
        double remain = (double)(endsAt - (long long)std::time(nullptr)) - planSafetyScaled();
        limit = std::min(limit, std::max(0.0, remain));
    }
    const bool lastDay = (day >= (int)daySteps.size());
    // 最終日以外は、最後に翌日の見積もりをする時間を残しておく
    // 時間の配分: 多試行探索(〜65%。最終日は〜70%)→ 翌日の見積もりで選ぶ(〜78%)→ 焼きなまし法(残り)
    const double searchLimit = lastDay ? limit * 0.7 : limit * 0.65;
    const double chooseLimit = limit * 0.78;

    const vector<int> stocks0 = stocks;
    const set<int> ever0 = brandsCollectedEver;
    const int n = (int)Agents.size();
    buildRevGraph(graph); // 寄り道の計算用(その日の道路状況で1回だけ作る)
    tourDistCache.clear(); // 順番の入れ替え用の道の表(道路状況が変わるので毎日作り直す)

    // 燃料の節約度ごとに「今日一番良い計画」を取っておく。
    //   0 = 速い道を選ぶ(従来)  2,4,8 = 大きいほど燃料の少ない道を選ぶ
    const int NCLASS = 4;
    const int fwClass[NCLASS] = {0, 2, 4, 8};
    struct ClassBest {
        bool has = false;
        pair<vector<AgentDayPlan>, vector<SupplyDayPlan>> plan; // 補給車を寄せる前の計画
        vector<int> st; set<int> ever; PlanScore sc;
    };
    ClassBest cls[NCLASS];
    // 翌日の種類数を比べるために、節約度ごとに「今日の良さが上位の計画」を何個か残しておく
    const size_t POOL_MAX = 6;
    vector<ClassBest> pool[NCLASS];
    bool fuelTight = false;
    int trials = 0;

    // ---- 使うスレッドの数(Parallel.h。OpenMP ならコアの数か OMP_NUM_THREADS の値) ----
    const int nThreads = planThreadCount();

    // ---- 今日の状態を写しておく(各スレッドは、これを自分の変数に写してから計画を作る) ----
    const int day0 = day;
    const vector<int> agents0 = Agents, fuel0 = AgentFuel, supply0 = SupplyAgents;
    auto loadToday = [&](){
        day = day0; Agents = agents0; AgentFuel = fuel0; SupplyAgents = supply0;
        stocks = stocks0; brandsCollectedEver = ever0;
        brandOwner.clear(); patrolOrder.clear(); tourDistCache.clear();
        planNoise = 0.0; planFuelWeight = 0; planDetour = 0; planTourOpt = false; planFuelTight = false;
    };
    const unsigned seedBase = (unsigned)std::time(nullptr) ^ (unsigned)(day * 7919);

    // ---- 多試行探索(スレッドごとに同時に動かす) ----
    struct WorkerOut { ClassBest cls[NCLASS]; vector<ClassBest> pool[NCLASS]; int trials = 0; };
    vector<WorkerOut> outs(nThreads);
    auto searchWorker = [&](int tid){
        loadToday();
        planRng.seed(seedBase + 1000003u * (unsigned)tid);
        WorkerOut& out = outs[tid];
        bool tight = false;
        vector<int> order(n);
        iota(order.begin(), order.end(), 0);
        for(int t = 0; ; t++){
            // スレッド0の1回目・2回目は従来どおり(順番そのまま・揺らぎなし・速い道、分担あり/なし)。
            // それ以外はランダムに条件を変える。
            const bool basic = (tid == 0 && t < 2);
            bool useAssign;
            int c = 0;
            if(basic){ useAssign = (t == 0); planNoise = 0.0; iota(order.begin(), order.end(), 0); }
            else{
                useAssign = (planRng() & 1) != 0;
                const double noises[] = {0.0, 0.1, 0.2, 0.35};
                planNoise = noises[planRng() % 4];
                std::shuffle(order.begin(), order.end(), planRng);
                // 燃料が足りているマップでは節約する意味がないので、速い道(0)だけを試す。
                // 燃料が厳しいときは、半分を速い道(0)、残り半分を節約度 2・4・8 で分ける。
                if(tight) c = (t % 2 == 0) ? 0 : 1 + (t / 2) % (NCLASS - 1);
            }
            patrolOrder = order;
            planFuelWeight = fwClass[c];
            // 寄り道の大きさ(ステップ数)と、回る順番の入れ替え。基本の試行では行わない。
            { const int ds[] = {0, 0, 2, 4, 6, 10}; planDetour = basic ? 0 : ds[planRng() % 6]; }
            planTourOpt = !basic && (planRng() % 4 != 0);

            stocks = stocks0;
            brandsCollectedEver = ever0;
            auto plan = planAllAgentsDayCore(useAssign);

            // 良さは「日の終わりに補給車を寄せたあと」の状態で比べる
            PlanScore sc;
            {
                auto moved = plan;
                moveSuppliesToLowFuelPatrols(moved.first, moved.second, graph, Height_Width);
                sc = planScore(moved.first);
            }
            if(!lastDay){
                // 上位 POOL_MAX 個を残す(良さがまったく同じものは入れない)
                vector<ClassBest>& pl = out.pool[c];
                bool dup = false;
                for(const auto& e : pl) if(e.sc.brands == sc.brands && e.sc.balls == sc.balls && e.sc.fuel == sc.fuel) dup = true;
                if(!dup && (pl.size() < POOL_MAX || sc > pl.back().sc)){
                    ClassBest e; e.has = true; e.plan = plan; e.sc = sc; e.st = stocks; e.ever = brandsCollectedEver;
                    size_t at = 0;
                    while(at < pl.size() && pl[at].sc > sc) at++;
                    pl.insert(pl.begin() + at, e);
                    if(pl.size() > POOL_MAX) pl.pop_back();
                }
            }
            if(!out.cls[c].has || sc > out.cls[c].sc){
                out.cls[c].has = true; out.cls[c].plan = plan; out.cls[c].sc = sc;
                out.cls[c].st = stocks; out.cls[c].ever = brandsCollectedEver;
                // 速い道での一番良い計画が、補給車を必要としたか(=燃料が厳しいか)
                if(c == 0){ tight = planNeededSupply(plan.first, plan.second); planFuelTight = tight; }
            }
            out.trials++;

            double elapsed = std::chrono::duration<double>(clock::now() - start).count();
            if(out.trials >= 2 && elapsed >= searchLimit) break;
        }
    };
    // OpenMP で nThreads 個のスレッドを立て、それぞれが searchWorker(スレッド番号) を実行する
    runParallel(nThreads, searchWorker);
    // 各スレッドの結果をまとめる
    for(int t = 0; t < nThreads; t++){
        trials += outs[t].trials;
        for(int c = 0; c < NCLASS; c++){
            const ClassBest& b = outs[t].cls[c];
            if(b.has && (!cls[c].has || b.sc > cls[c].sc)) cls[c] = b;
            for(const auto& e : outs[t].pool[c]){
                vector<ClassBest>& pl = pool[c];
                bool dup = false;
                for(const auto& f : pl) if(f.sc.brands == e.sc.brands && f.sc.balls == e.sc.balls && f.sc.fuel == e.sc.fuel) dup = true;
                if(dup) continue;
                size_t at = 0;
                while(at < pl.size() && pl[at].sc > e.sc) at++;
                pl.insert(pl.begin() + at, e);
                if(pl.size() > POOL_MAX) pl.pop_back();
            }
        }
    }
    if(cls[0].has) fuelTight = planNeededSupply(cls[0].plan.first, cls[0].plan.second);
    // このスレッド(メイン)の変数を今日の状態に戻す
    loadToday();
    planFuelTight = fuelTight;

    // 採用する計画を選ぶ。
    //   まず、今日の種類数が一番多いものだけを残す(今日の種類数は絶対に落とさない)。
    //   最終日      : 今日の玉数(同じなら残り燃料)で選ぶ。燃料を残しても意味がないため。
    //   それ以外の日: 候補ごとに翌日の計画を試しに作り、
    //                   1) 翌日の種類数の見積もりが多いもの
    //                   2) 同じなら「今日+翌日の玉数」が多いもの(2玉以上の差があるときだけ替える)
    //                 を選ぶ。候補は「今日の良さ」が高い順に、時間が許すかぎり調べる。
    //                 翌日の種類数がすでに全種類なら、それ以上は調べない。
    auto elapsedSec = [&](){ return std::chrono::duration<double>(clock::now() - start).count(); };
    int topBrands = 0;
    for(int c = 0; c < NCLASS; c++) if(cls[c].has) topBrands = max(topBrands, cls[c].sc.brands);

    ClassBest chosen; int chosenClass = 0; int checked = 0; int nextBrands = -1;
    if(lastDay){
        int bi = -1;
        for(int c = 0; c < NCLASS; c++){
            if(!cls[c].has || cls[c].sc.brands < topBrands) continue;
            if(bi == -1 || cls[c].sc > cls[bi].sc) bi = c;
        }
        chosen = cls[bi]; chosenClass = bi;
    } else {
        // 候補を1列に並べる: 各節約度の1位 → 2位 → 3位 … の順(同じ順位なら節約度の小さい方から)
        vector<pair<int,int>> cand; // (節約度の番号, 順位)
        for(size_t rank = 0; rank < POOL_MAX; rank++)
            for(int c = 0; c < NCLASS; c++)
                if(rank < pool[c].size() && pool[c][rank].sc.brands == topBrands) cand.push_back({c, (int)rank});
        int bNB = 0, bU = 0; bool has = false;
        // 候補ごとの翌日の見積もりを、スレッドごとに同時に計算する。
        // 各節約度の1位は必ず調べる。2位以下は時間が残っているときだけ。
        vector<PlanScore> nsOf(cand.size());
        vector<char> done(cand.size(), 0);
        std::atomic<size_t> nextCand(0);
        // [UPGRADE R4a] apply the PREDICTED next-day road status ONCE, here,
        // single-threaded, around the parallel fan-out (workers all see the
        // same swapped globals; no races). Restore the real today-state right
        // after the join, before any other stage reads them.
        bool predSwap = (predictedRoadOverlay.size() == graph.size());
        vector<vector<int>> savedRoad, savedCost;
        if(predSwap){
            savedRoad = RoadStatus; savedCost = Cost;
            for(int c = 0; c < (int)predictedRoadOverlay.size(); ++c){
                int row = c / Height_Width, col = c % Height_Width;
                if(row >= 0 && row < (int)RoadStatus.size()
                    && col >= 0 && col < (int)RoadStatus[row].size())
                    RoadStatus[row][col] = predictedRoadOverlay[c];
            }
            CelltoCost(Cell, Cost, RoadStatus);
            Move_jodgment(Cost, Height_Width, graph, Fuel);
            buildRevGraph(graph);
        }
        auto estimateWorker = [&](int tid){
            loadToday();
            planRng.seed(seedBase ^ (2654435761u * (unsigned)(tid + 1)));
            while(true){
                size_t i = nextCand.fetch_add(1);
                if(i >= cand.size()) break;
                if(cand[i].second > 0 && elapsedSec() >= chooseLimit) break;
                const ClassBest& e = pool[cand[i].first][cand[i].second];
                stocks = e.st; brandsCollectedEver = e.ever;
                nsOf[i] = estimateNextDay(e.plan.first, e.plan.second, fwClass[cand[i].first]);
                done[i] = 1;
            }
        };
        runParallel(nThreads, estimateWorker);
        if(predSwap){
            RoadStatus = savedRoad; Cost = savedCost;
            CelltoCost(Cell, Cost, RoadStatus);
            Move_jodgment(Cost, Height_Width, graph, Fuel);
            buildRevGraph(graph);
        }
        loadToday();
        planFuelTight = fuelTight;
        for(size_t i = 0; i < cand.size(); i++){
            if(!done[i]) continue;
            const auto& cr = cand[i];
            const ClassBest& e = pool[cr.first][cr.second];
            const PlanScore& ns = nsOf[i];
            int U = e.sc.balls + ns.balls;
            checked++;
            // 各節約度の1位どうしは、翌日の種類数 → 今日+翌日の玉数(2玉以上の差)で比べる。
            // 2位以下の候補は、翌日の種類数が増えるときだけ採用する
            // (見積もりには誤差があり、候補を増やすほど「たまたま良く見えた計画」を選びやすくなるため)。
            bool better = !has || ns.brands > bNB || (cr.second == 0 && ns.brands == bNB && U >= bU + 2);
            if(better){ chosen = e; chosenClass = cr.first; bNB = ns.brands; bU = U; has = true; }
        }
        nextBrands = bNB;
    }

    // 採用した計画の状態に合わせる(後で使う変数を元に戻しておく)
    pair<vector<AgentDayPlan>, vector<SupplyDayPlan>> best = chosen.plan;
    stocks = chosen.st;
    brandsCollectedEver = chosen.ever;

    // 焼きなまし法で、巡回車の回る順番を改良する(残りの時間を使う。補給車と合流した車は合流後の部分だけ)。
    // 最終日以外は、残り燃料(満タンの半分まで)にも少し価値をつける(燃料が少ない車が翌日動けなくなるのを防ぐ)。
    {
        double saSec = limit * (lastDay ? 0.97 : 0.93) - elapsedSec();
        double fuelW = lastDay ? 0.0 : 0.05;
        int threads = nThreads;
        if(const char* e = getenv("SA_THREADS")) threads = max(1, atoi(e)); // テスト用の上書き
        if(annealPatrolTours(best.first, ever0, saSec, fuelW, threads)){
            PlanScore after = planScore(best.first);
            chosen.sc.balls = after.balls; chosen.sc.brands = after.brands; chosen.sc.fuel = after.fuel;
        }
    }

    // 日の終わりに補給車をどの巡回車へ寄せるかを選ぶ。
    // 基本は「燃料の一番少ない車」。ただし、ほかの車を満タンにした方が
    // 「翌日に余裕を持って取りに行ける系列の数」が増えるなら、その車を優先する。
    //   余裕を持って取りに行ける = どれかの巡回車が、翌日のステップ数の8割以内、
    //   かつ燃料に15%の余裕を残して、その系列のスポットまで行ける
    // (遠い角にしかない系列を、近くにいるのに燃料が少し足りない、という理由で落とすのを防ぐ)
    int firstTarget = -1;
    int safeBrands = -1;
    if(!lastDay && !best.second.empty()){
        const int N2 = daySteps[day]; // 翌日のステップ数
        vector<AllDist> fastD(best.first.size()), thriftD(best.first.size());
        for(size_t i = 0; i < best.first.size(); i++){
            fastD[i].build(best.first[i].pos, graph, 0);
            thriftD[i].build(best.first[i].pos, graph, 100000);
        }
        auto coverage = [&](int target) -> int {
            auto pc = best.first; auto sc2 = best.second;
            moveSuppliesToLowFuelPatrols(pc, sc2, graph, Height_Width, target);
            set<int> ok;
            for(size_t k = 0; k < pos.size(); k++){
                if(maxStocks[k] <= 0 || ok.count(Brand[k])) continue;
                for(size_t i = 0; i < pc.size(); i++){
                    int c = pos[k];
                    bool a = fastD[i].reach(c)   && fastD[i].stepD[c]   * 10 <= N2 * 8 && fastD[i].fuelD[c]   * 115 <= pc[i].remFuel * 100;
                    bool b = thriftD[i].reach(c) && thriftD[i].stepD[c] * 10 <= N2 * 8 && thriftD[i].fuelD[c] * 115 <= pc[i].remFuel * 100;
                    if(a || b){ ok.insert(Brand[k]); break; }
                }
            }
            return (int)ok.size();
        };
        safeBrands = coverage(-1);
        for(const auto& p : best.first){
            if(p.remFuel >= fuelLemit) continue;
            int cv = coverage(p.agentIndex);
            if(cv > safeBrands){ safeBrands = cv; firstTarget = p.agentIndex; }
        }
    }
    moveSuppliesToLowFuelPatrols(best.first, best.second, graph, Height_Width, firstTarget);

    std::cout << "[PLAN] threads=" << nThreads << "(" << parallelBackendName() << ") trials=" << trials
              << " best: brands=" << chosen.sc.brands
              << " balls=" << chosen.sc.balls
              << " fuel=" << chosen.sc.fuel
              << " (燃料の節約度=" << fwClass[chosenClass]
              << " 翌日の種類数の見積もり=" << nextBrands
              << " 翌日に余裕で届く系列=" << safeBrands
              << " 調べた候補=" << checked << ")" << std::endl;
    return best;
}

#endif
