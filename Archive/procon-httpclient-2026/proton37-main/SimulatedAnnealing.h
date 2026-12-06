#ifndef SIMULATED_ANNEALING_H
#define SIMULATED_ANNEALING_H
#include <vector>
#include <set>
#include <map>
#include <random>
#include <thread>
#include <chrono>
#include <cmath>
#include <algorithm>
#include <iostream>
#include "Routeallagents.h" // AgentDayPlan / AllDist
#include "Parallel.h"       // 並列処理(OpenMP)

using namespace std;

extern vector<int> maxStocks; // PreMatchInfo.h: 各スポットの在庫の上限

// ============================================================
// 焼きなまし法で、巡回車の「回るスポットの順番」を改良するファイル。
//
// 多試行探索で選んだ計画を出発点にして、
//   ・ある巡回車の順番にスポットを足す / 外す / 入れ替える
//   ・ある巡回車のスポットを、別の巡回車へ移す / 交換する
//   ・ある巡回車の順番の一部を逆にする
// といった小さな変更をくり返し、良くなれば採用、悪くなってもときどき採用する。
// 悪くなる変更を受け入れる確率は「温度」で決め、時間とともに下げていく。
//
// [対象] 全巡回車。ただし「最後に待機したセル」(補給車と合流したセルなど)までは固定し、
//        そこから先だけを改良する(合流の場所と時刻がずれないようにするため)。
//        固定した部分で取るうどんは「すでに取ったもの」として数える。
//
// [良さ] 次の順に重く数える(大会の順位の付け方と同じ順番)。
//   1) 試合全体でまだ取ったことのない系列の数
//   2) 今日の種類数
//   3) 今日の玉数
//   4) 残り燃料(翌日のため。満タンの半分までの分だけ数える。最終日は数えない)
//   玉数は「各スポットを通った巡回車の数」と「在庫」の小さい方の合計で数える。
//
// [複数スレッド] 道の表(読むだけ)を全スレッドで共有し、スレッドごとに別の乱数で
//   焼きなまし法を回して、一番良い結果を採用する。
// ============================================================

namespace SA {

const int INF = 1000000000;

// ---- その日の道の表(全スレッドで共有、読むだけ) ----
struct Tables {
    vector<int> cellOf;                     // 番号 → セル(スポットのあるセルと、巡回車の出発セル)
    map<int,int> idxOf;                     // セル → 番号
    vector<vector<int>> D, F;               // D[a][b] / F[a][b] = a から b へのステップ数 / 燃料
    vector<vector<vector<int>>> pathSpots;  // a から b への道の上(a は除く、b は含む)にあるスポットの番号
    vector<AllDist> from;                   // 道そのもの(計画に戻すときに使う)
    vector<int> spotCells;                  // スポットのあるセルの番号(足すスポットを選ぶとき用)
};

// ---- 巡回車1台分 ----
struct Patrol {
    int planIdx = -1;          // patrols[] の何番目か
    int cut = 0;               // 計画の route のうち、ここまで(この添字まで)は固定。この先を改良する
    int start = -1;            // 改良する部分の出発セルの番号(Tables の番号) = route[cut]
    int maxSteps = 0;          // 改良する部分で使えるステップ数
    int startFuel = 0;         // 改良する部分の出発時の燃料
    vector<int> preSpots;      // 固定した部分で、この巡回車がすでに取ったスポット(もう取れない)
    vector<int> seq;           // 回るセルの番号の順番(出発セルは含まない)
    int steps = 0, fuel = 0;   // seq のとおりに回ったときのステップ数と燃料
    vector<int> coll;          // 改良する部分で取れるスポット(重複なし)
};

// ---- 全体の状態(スレッドごとに1つ) ----
struct State {
    vector<Patrol> pt;
    vector<int> cnt;           // cnt[k] = スポット k を通る巡回車の数
    vector<int> brandEff;      // 系列ごとの「実際に取れる玉数」
    int balls = 0;             // 固定した巡回車以外の玉数
    int brandsNew = 0;         // 固定した巡回車が取らない系列のうち、今日取れるものの数
    int everNew = 0;           // そのうち、試合全体でまだ取ったことのない系列の数
    long long fuelSum = 0;     // 残り燃料の合計
};

// ---- 問題の情報(全スレッドで共有、読むだけ) ----
struct Problem {
    const Tables* T = nullptr;
    vector<int> avail;         // avail[k] = 固定した巡回車が取ったあとの在庫
    vector<int> brandOf;       // brandOf[k] = スポット k の系列の番号(0始まりに詰めたもの)
    vector<char> fixedBrand;   // 固定した巡回車がすでに取る系列か
    vector<char> everBrand;    // 試合全体ですでに取ったことのある系列か(今日より前)
    int nBrand = 0;
    double fuelWeight = 0.0;   // 残り燃料1あたりの価値(玉数で何個分か)
    int fuelCap = 0;           // 残り燃料はこの量までしか価値に数えない(十分残っている車の燃料は数えない)
};

inline double score(const Problem& P, const State& s){
    return (double)s.everNew * 100000.0 + (double)s.brandsNew * 1000.0 + (double)s.balls + P.fuelWeight * (double)s.fuelSum;
}

// 巡回車 p が seq のとおりに回ったときのステップ数・燃料・取れるスポットを計算する。
// 収まらなければ false。
inline bool evalPatrol(const Problem& P, const Patrol& p, const vector<int>& seq,
                       int& steps, int& fuel, vector<int>& coll, vector<int>& mark, int& stamp){
    const Tables& T = *P.T;
    steps = 0; fuel = 0;
    int prev = p.start;
    for(int x : seq){
        int d = T.D[prev][x];
        if(d >= INF) return false;
        steps += d; fuel += T.F[prev][x];
        prev = x;
    }
    if(steps > p.maxSteps || fuel > p.startFuel) return false;
    stamp++;
    coll.clear();
    for(int k : p.preSpots) mark[k] = stamp; // すでに取ったスポットは数えない
    prev = p.start;
    for(int x : seq){
        for(int k : T.pathSpots[prev][x]){ if(mark[k] != stamp){ mark[k] = stamp; coll.push_back(k); } }
        prev = x;
    }
    return true;
}

// スポット k を通る巡回車の数を delta だけ変え、玉数と系列の数を更新する。
inline void addCount(const Problem& P, State& s, int k, int delta){
    int before = min(P.avail[k], s.cnt[k]);
    s.cnt[k] += delta;
    int after = min(P.avail[k], s.cnt[k]);
    int d = after - before;
    if(d == 0) return;
    s.balls += d;
    int b = P.brandOf[k];
    int eb = s.brandEff[b];
    s.brandEff[b] += d;
    if(P.fixedBrand[b]) return;
    if(eb == 0 && s.brandEff[b] > 0){ s.brandsNew++; if(!P.everBrand[b]) s.everNew++; }
    if(eb > 0 && s.brandEff[b] == 0){ s.brandsNew--; if(!P.everBrand[b]) s.everNew--; }
}

// 巡回車 i の順番を seq に置き換える(収まらなければ何もせず false)。
inline bool setSeq(const Problem& P, State& s, int i, const vector<int>& seq,
                   vector<int>& mark, int& stamp, vector<int>& tmp){
    Patrol& p = s.pt[i];
    int steps, fuel;
    if(!evalPatrol(P, p, seq, steps, fuel, tmp, mark, stamp)) return false;
    for(int k : p.coll) addCount(P, s, k, -1);
    for(int k : tmp) addCount(P, s, k, +1);
    s.fuelSum += (long long)min(p.startFuel - fuel, P.fuelCap) - (long long)min(p.startFuel - p.fuel, P.fuelCap);
    p.seq = seq; p.steps = steps; p.fuel = fuel; p.coll = tmp;
    return true;
}

// 1つのスレッドで焼きなまし法を回す。
inline void runAnneal(const Problem& P, State& s, double seconds, unsigned seed, long long& iters){
    const Tables& T = *P.T;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> uni(0.0, 1.0); // ※ "U" という名前は通信ライブラリ(cpprestsdk)のマクロと重なるので使わない
    vector<int> mark(P.avail.size(), 0); int stamp = 0;
    vector<int> tmp, oldA, oldB, na, nb;
    const int np = (int)s.pt.size();
    if(np == 0 || T.spotCells.empty()) return;

    double cur = score(P, s);
    State best = s; double bestScore = cur;
    const double T0 = 2.0, T1 = 0.02;
    auto t0 = std::chrono::steady_clock::now();
    double temp = T0;
    iters = 0;
    while(true){
        if((iters & 255) == 0){
            double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() / seconds;
            if(t >= 1.0) break;
            temp = T0 * pow(T1 / T0, t);
        }
        iters++;
        int op = rng() % 7;
        int a = rng() % np, b = rng() % np;
        Patrol& A = s.pt[a];
        oldA = A.seq;
        bool two = false;
        na = A.seq;
        if(op == 0){ // 足す
            int c = T.spotCells[rng() % T.spotCells.size()];
            if(find(na.begin(), na.end(), c) != na.end()) continue;
            na.insert(na.begin() + (rng() % (na.size() + 1)), c);
        } else if(op == 1){ // 外す
            if(na.empty()) continue;
            na.erase(na.begin() + (rng() % na.size()));
        } else if(op == 2){ // 置き換える
            if(na.empty()) continue;
            int c = T.spotCells[rng() % T.spotCells.size()];
            if(find(na.begin(), na.end(), c) != na.end()) continue;
            na[rng() % na.size()] = c;
        } else if(op == 3){ // 自分の中で1か所を別の位置へ
            if(na.size() < 2) continue;
            int i = rng() % na.size(); int v = na[i]; na.erase(na.begin() + i);
            na.insert(na.begin() + (rng() % (na.size() + 1)), v);
        } else if(op == 4){ // 一部を逆順に
            if(na.size() < 2) continue;
            int i = rng() % na.size(), j = rng() % na.size();
            if(i > j) swap(i, j);
            if(i == j) continue;
            reverse(na.begin() + i, na.begin() + j + 1);
        } else if(op == 5){ // 別の車へ移す
            if(a == b || na.empty()) continue;
            Patrol& B = s.pt[b];
            int i = rng() % na.size(); int v = na[i];
            if(find(B.seq.begin(), B.seq.end(), v) != B.seq.end()) continue;
            na.erase(na.begin() + i);
            nb = B.seq; nb.insert(nb.begin() + (rng() % (nb.size() + 1)), v);
            two = true;
        } else { // 別の車と交換
            if(a == b || na.empty() || s.pt[b].seq.empty()) continue;
            Patrol& B = s.pt[b];
            int i = rng() % na.size(), j = rng() % B.seq.size();
            int va = na[i], vb = B.seq[j];
            if(find(B.seq.begin(), B.seq.end(), va) != B.seq.end()) continue;
            if(find(na.begin(), na.end(), vb) != na.end()) continue;
            nb = B.seq; na[i] = vb; nb[j] = va;
            two = true;
        }
        if(!setSeq(P, s, a, na, mark, stamp, tmp)) continue;
        if(two){
            oldB = s.pt[b].seq;
            if(!setSeq(P, s, b, nb, mark, stamp, tmp)){ setSeq(P, s, a, oldA, mark, stamp, tmp); continue; }
        }
        double sc = score(P, s);
        if(sc >= cur || uni(rng) < exp((sc - cur) / temp)){
            cur = sc;
            if(sc > bestScore){ bestScore = sc; best = s; }
        } else {
            if(two) setSeq(P, s, b, oldB, mark, stamp, tmp);
            setSeq(P, s, a, oldA, mark, stamp, tmp);
        }
    }
    s = best;
}

} // namespace SA

// 焼きなまし法で、巡回車の回る順番を改良する。
//
// 補給車と合流した巡回車も対象にする。その場合は「最後に待機したセル(合流したセルなど)」
// までを固定し、そこから先だけを改良する(合流の場所と時刻は変わらない)。
//
//   patrols    : 採用した計画(補給車を寄せる前)。改良した結果で書き換える。
//   ever0      : 今日より前に取ったことのある系列
//   seconds    : 使ってよい秒数
//   fuelWeight : 残り燃料1あたりの価値(玉数で何個分か)。最終日は 0
//   threads    : 使うスレッドの数
// 改良できたら true。stocks / brandsCollectedEver も計画に合わせて数え直す。
inline bool annealPatrolTours(vector<AgentDayPlan>& patrols, const set<int>& ever0,
                              double seconds, double fuelWeight, int threads){
    using namespace SA;
    if(seconds <= 0.05 || patrols.empty()) return false;
    const int nSpot = (int)pos.size();
    auto moveStep = [&](int c){ return Cost[c / Height_Width][c % Height_Width]; }; // セル c から出る移動のステップ数
    auto moveFuel = [&](int c){ return Fuel[c / Height_Width][c % Height_Width]; }; // セル c から出る移動の燃料

    map<int, vector<int>> spotsAtCell;
    for(int k = 0; k < nSpot; k++) spotsAtCell[pos[k]].push_back(k);

    // ---- 巡回車ごとに「固定する前半」と「改良する後半」に分ける ----
    // 後半の始まり(cut) = 最後に待機したセル、または最後に補給車と合流したセル。どちらもなければ出発地点。
    struct Split { int cut; vector<int> pre; int tailSteps; int tailFuel; };
    vector<Split> sp(patrols.size());
    for(size_t i = 0; i < patrols.size(); i++){
        const AgentDayPlan& p = patrols[i];
        Split& x = sp[i];
        x.cut = 0;
        for(size_t j = 0; j < p.waitLog.size(); j++) if(p.waitLog[j] > 0) x.cut = (int)j;
        // 補給車と合流したセルも固定する(待機なしで合流した場合も、そこで満タンになるため)
        if(p.lastMeetIdx > x.cut) x.cut = p.lastMeetIdx;
        // 前半で通ったセル(cut まで)で取ったスポット
        set<int> preCells(p.route.begin(), p.route.begin() + x.cut + 1);
        for(int k : p.collectedSpots){
            if(!preCells.count(pos[k])) continue;
            // 前半と後半の両方で通るセルの場合、前半で取ったものとして扱う
            x.pre.push_back(k);
        }
        // 後半の移動で使ったステップ数と燃料
        x.tailSteps = 0; x.tailFuel = 0;
        for(size_t j = x.cut + 1; j < p.route.size(); j++){ x.tailSteps += moveStep(p.route[j - 1]); x.tailFuel += moveFuel(p.route[j - 1]); }
    }

    // ---- 道の表を作る(スポットのあるセルと、各巡回車の後半の出発セル) ----
    Tables T;
    auto addCell = [&](int c){ if(!T.idxOf.count(c)){ T.idxOf[c] = (int)T.cellOf.size(); T.cellOf.push_back(c); } };
    for(int k = 0; k < nSpot; k++) addCell(pos[k]);
    for(size_t i = 0; i < patrols.size(); i++) if(!patrols[i].route.empty()) addCell(patrols[i].route[sp[i].cut]);
    const int nc = (int)T.cellOf.size();
    T.from.resize(nc);
    for(int a = 0; a < nc; a++) T.from[a].build(T.cellOf[a], graph, 0);
    T.D.assign(nc, vector<int>(nc, INF));
    T.F.assign(nc, vector<int>(nc, INF));
    T.pathSpots.assign(nc, vector<vector<int>>(nc));
    for(int a = 0; a < nc; a++){
        for(int b = 0; b < nc; b++){
            int cb = T.cellOf[b];
            if(!T.from[a].reach(cb)) continue;
            T.D[a][b] = T.from[a].stepD[cb];
            T.F[a][b] = T.from[a].fuelD[cb];
            vector<int> path = T.from[a].path(cb);
            for(size_t q = 1; q < path.size(); q++){
                auto it = spotsAtCell.find(path[q]);
                if(it != spotsAtCell.end()) for(int k : it->second) T.pathSpots[a][b].push_back(k);
            }
        }
    }
    for(auto& kv : spotsAtCell){
        bool has = false;
        for(int k : kv.second) if(maxStocks[k] > 0) has = true;
        if(has) T.spotCells.push_back(T.idxOf[kv.first]);
    }

    // ---- 問題の情報 ----
    Problem P;
    P.T = &T;
    P.fuelWeight = fuelWeight;
    P.fuelCap = fuelLemit / 2; // 満タンの半分までの燃料に価値をつける
    map<int,int> bmap;
    for(int k = 0; k < nSpot; k++) if(!bmap.count(Brand[k])){ int id = (int)bmap.size(); bmap[Brand[k]] = id; }
    P.nBrand = (int)bmap.size();
    P.brandOf.resize(nSpot);
    for(int k = 0; k < nSpot; k++) P.brandOf[k] = bmap[Brand[k]];
    P.fixedBrand.assign(P.nBrand, 0);
    P.everBrand.assign(P.nBrand, 0);
    for(auto& kv : bmap) if(ever0.count(kv.first)) P.everBrand[kv.second] = 1;
    P.avail.assign(nSpot, 0);
    for(int k = 0; k < nSpot; k++) P.avail[k] = maxStocks[k];
    for(size_t i = 0; i < patrols.size(); i++){
        for(int k : sp[i].pre){ P.avail[k] = max(0, P.avail[k] - 1); P.fixedBrand[P.brandOf[k]] = 1; }
    }

    // ---- 最初の状態(今の計画の後半) ----
    State s0;
    s0.cnt.assign(nSpot, 0);
    s0.brandEff.assign(P.nBrand, 0);
    vector<int> mark(nSpot, 0); int stamp = 0; vector<int> tmp;
    int curBalls = 0; set<int> curBrands; long long curFuel = 0;
    {
        vector<int> cnt(nSpot, 0);
        for(size_t i = 0; i < patrols.size(); i++){
            const AgentDayPlan& ap = patrols[i];
            if(ap.route.empty()) continue;
            Patrol p;
            p.planIdx = (int)i;
            p.cut = sp[i].cut;
            p.start = T.idxOf[ap.route[p.cut]];
            p.maxSteps = ap.remSteps + sp[i].tailSteps;
            p.startFuel = ap.remFuel + sp[i].tailFuel;
            p.preSpots = sp[i].pre;
            // 今の計画の後半で取っているスポットのセルを、回る順に並べる
            set<int> preSet(p.preSpots.begin(), p.preSpots.end());
            set<int> cellsColl;
            for(int k : ap.collectedSpots) if(!preSet.count(k)){ cellsColl.insert(pos[k]); cnt[k]++; }
            set<int> seen;
            for(size_t j = p.cut + 1; j < ap.route.size(); j++){
                int c = ap.route[j];
                if(cellsColl.count(c) && !seen.count(c)){ seen.insert(c); p.seq.push_back(T.idxOf[c]); }
            }
            int steps, fuel;
            if(!evalPatrol(P, p, p.seq, steps, fuel, tmp, mark, stamp)){
                // 道の表で計算し直すと収まらない(燃料を節約する道を使っていた等)ときは、空から始める
                p.seq.clear();
                evalPatrol(P, p, p.seq, steps, fuel, tmp, mark, stamp);
            }
            p.steps = steps; p.fuel = fuel; p.coll = tmp;
            for(int k : p.coll) addCount(P, s0, k, +1);
            s0.fuelSum += min(p.startFuel - p.fuel, P.fuelCap);
            s0.pt.push_back(p);
            curFuel += min(ap.remFuel, P.fuelCap);
        }
        // 比べる基準: 今の計画そのものの良さ(同じ数え方で)
        for(int k = 0; k < nSpot; k++){
            int e = min(P.avail[k], cnt[k]);
            curBalls += e;
            if(e > 0 && !P.fixedBrand[P.brandOf[k]]) curBrands.insert(P.brandOf[k]);
        }
    }
    if(s0.pt.empty()) return false;
    int curEver = 0;
    for(int b : curBrands) if(!P.everBrand[b]) curEver++;
    const double planScoreNow = curEver * 100000.0 + (double)curBrands.size() * 1000.0 + curBalls + fuelWeight * (double)curFuel;

    // ---- 焼きなまし法(複数スレッド) ----
    threads = max(1, threads);
    vector<State> res(threads, s0);
    vector<long long> iters(threads, 0);
    unsigned baseSeed = (unsigned)std::chrono::steady_clock::now().time_since_epoch().count();
    // OpenMP で threads 個のスレッドを立て、スレッドごとに別の乱数で焼きなまし法を回す
    runParallel(threads, [&](int t){ runAnneal(P, res[t], seconds, baseSeed + 7919u * (unsigned)t, iters[t]); });
    int bi = 0;
    for(int t = 1; t < threads; t++) if(score(P, res[t]) > score(P, res[bi])) bi = t;
    const State& best = res[bi];
    double bestScore = score(P, best);
    long long totalIters = 0;
    for(long long x : iters) totalIters += x;

    std::cout << "[SA] threads=" << threads << " iters=" << totalIters
              << " 玉(改良した部分)=" << curBalls << "->" << best.balls
              << " 種類(固定外)=" << curBrands.size() << "->" << best.brandsNew << std::endl;
    if(bestScore <= planScoreNow + 1e-9) return false; // 良くならなかった

    // ---- 計画に戻す ----
    // 在庫を「全巡回車の前半で取ったあと」の状態にしてから、後半の分を数え直す
    stocks = maxStocks;
    brandsCollectedEver = ever0;
    for(size_t i = 0; i < patrols.size(); i++){
        for(int k : sp[i].pre){ stocks[k] = max(0, stocks[k] - 1); brandsCollectedEver.insert(Brand[k]); }
    }
    for(const Patrol& p : best.pt){
        AgentDayPlan& ap = patrols[p.planIdx];
        vector<int> route(ap.route.begin(), ap.route.begin() + p.cut + 1);
        vector<int> waitLog(ap.waitLog.begin(), ap.waitLog.begin() + p.cut + 1);
        int prev = p.start;
        for(int x : p.seq){
            vector<int> path = T.from[prev].path(T.cellOf[x]);
            for(size_t q = 1; q < path.size(); q++){ route.push_back(path[q]); waitLog.push_back(0); }
            prev = x;
        }
        ap.route = route;
        ap.waitLog = waitLog;
        ap.remSteps = p.maxSteps - p.steps;
        ap.remFuel = p.startFuel - p.fuel;
        ap.pos = route.back();
        ap.stuckForFuel = false;
        ap.collectedSpots.clear();
        ap.brandsCollectedToday.clear();
        for(int k : p.preSpots){ ap.collectedSpots.insert(k); ap.brandsCollectedToday.push_back(Brand[k]); }
        for(size_t q = p.cut + 1; q < route.size(); q++){
            auto it = spotsAtCell.find(route[q]);
            if(it == spotsAtCell.end()) continue;
            for(int k : it->second){
                if(stocks[k] <= 0 || ap.collectedSpots.count(k)) continue;
                stocks[k]--; ap.collectedSpots.insert(k); ap.brandsCollectedToday.push_back(Brand[k]); brandsCollectedEver.insert(Brand[k]);
            }
        }
    }
    return true;
}

#endif
