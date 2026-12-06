#ifndef ACTION_ENCODER_H
#define ACTION_ENCODER_H
#include <vector>
#include "Mapinfomation.h" // Height_Width, Cost を使うため

using namespace std;

// ============================================================
// Routeallagents.h(巡回車)・SupplyRouteAStar.h(補給車)で求めた
// route(通過セル列)・waitLog(各セルでの待機ステップ数)を、
// 提出用の行動計画配列(0〜5=移動方向, -N=Nステップ待機)に変換するファイル。
//
// AgentDayPlan(Routeallagents.h)・SupplyDayPlan(SupplyRouteAStar.h)は
// どちらも route/waitLog/remSteps という同じ形の情報を持っているため、
// 巡回車・補給車のどちらの結果にも同じ関数を使い回せる。
// ============================================================

// セルfromから見て、セルtoが方向0〜5のどれにあたるかを求める。
// 隣接していなければ-1を返す(routeが正しければ本来起こらない)。
// Graph.hのMove_jodgment関数が生成する隣接関係(修正済み: 偶数行が右にずれる、
// 移動元セル基準のコスト)と全く同じ座標計算を使っている。
// 方向番号は 0=左上,1=右上,2=右,3=右下,4=左下,5=左
// (行動計画の回答フォーマット、および「2は右移動、5は左移動」の記載と整合)。
inline int directionBetween(int from, int to, int Height_Width){
    int row = from / Height_Width;
    int col = from % Height_Width;
    bool evenRow = (row % 2 == 0);

    int nr[6], nc[6];
    nr[0] = row - 1; nc[0] = evenRow ? col     : col - 1; // 左上
    nr[1] = row - 1; nc[1] = evenRow ? col + 1 : col;     // 右上
    nr[2] = row;     nc[2] = col + 1;                     // 右
    nr[3] = row + 1; nc[3] = evenRow ? col + 1 : col;     // 右下
    nr[4] = row + 1; nc[4] = evenRow ? col     : col - 1; // 左下
    nr[5] = row;     nc[5] = col - 1;                     // 左

    int trow = to / Height_Width;
    int tcol = to % Height_Width;
    for(int d = 0; d < 6; d++){
        if(nr[d] == trow && nc[d] == tcol) return d;
    }
    return -1; // routeが隣接していないセルを含んでいる場合(本来は異常値)
}

// route/waitLogの組を、提出用の行動計画配列(0〜5=移動方向, -N=Nステップ待機)に変換する。
//
// remStepsには「まだ使っていない残りステップ数」を渡してください
// (AgentDayPlan.remSteps / SupplyDayPlan.remSteps がそのまま使えます)。
// 提出フォーマットは「その日のdaySteps分ちょうど」でなければならない
// (1ステップでもずれるとチーム全体の提出が無効になる)ため、余ったremStepsは
// 最後にその場で待機したものとして自動的に埋め合わせる。
//
// [設計] 待機は「そのセルを離れる直前」に出力する必要がある。waitLog[j]は
// route[j]に到着後、次の移動を始めるまでの待機を表すため、移動を先に出力すると
// スポット獲得や補給車との合流が実際とは別のセルで起きたことになってしまう
// (内部の在庫/燃料計算とズレる)。これは先に納品したDayPlanner.hのエンコード
// 処理と全く同じ考え方で、検証済みのロジックをそのまま移植している。
inline vector<int> encodeActions(const vector<int>& route, vector<int> waitLog, int remSteps, int Height_Width){
    vector<int> actions;
    if(route.empty()) return actions;

    if(!waitLog.empty() && remSteps > 0){
        waitLog.back() += remSteps; // 使い切れなかった分を最後の待機として埋める
    }

    for(size_t j = 0; j + 1 < route.size(); j++){
        if(waitLog[j] > 0){
            actions.push_back(-waitLog[j]);
        }
        int dir = directionBetween(route[j], route[j + 1], Height_Width);
        actions.push_back(dir);
    }
    if(!waitLog.empty() && waitLog.back() > 0){
        actions.push_back(-waitLog.back());
    }
    return actions;
}

// actionsが実際に地形コストと合わせてdaySteps分ちょうどになっているかを
// 確認するための検算ヘルパー(提出前のセルフチェック用)。
// Costは「セルの地形コスト」の2次元配列(Mapinfomation.hのCost)を渡す。
inline int totalStepsOf(const vector<int>& route, const vector<int>& actions, const vector<vector<int>>& Cost, int Height_Width){
    int total = 0;
    size_t routeIdx = 0;
    for(int a : actions){
        if(a < 0){
            total += -a;
        } else {
            if(routeIdx >= route.size()) break; // malformed: no departure cell left
            int from = route[routeIdx];
            int row = from / Height_Width;
            int col = from % Height_Width;
            if(row < 0 || row >= (int)Cost.size() || col < 0 || col >= (int)Cost[row].size()) break;
            total += Cost[row][col];
            routeIdx++;
        }
    }
    return total;
}

// [UPGRADE R1a] SALVAGE: when an agent's actions sum != daySteps (or its
// route is broken), do NOT fail the whole team (the original fail-hard
// return-1 froze the team for the entire day — a plan reject freezes state).
// Truncate the action list to the longest prefix whose step total stays
// within daySteps, then pad the remainder with a single wait so the total
// equals daySteps EXACTLY (the format requires it). An empty route becomes
// a full-day wait (legal: preserves fuel and position).
inline vector<int> salvageToExactSteps(const vector<int>& route, const vector<int>& actions,
                                       int daySteps, const vector<vector<int>>& Cost,
                                       int Height_Width){
    vector<int> out;
    int total = 0;
    size_t routeIdx = 0;
    if(route.empty()){
        if(daySteps > 0) out.push_back(-daySteps);
        return out;
    }
    for(int a : actions){
        if(a < 0){
            if(total + (-a) > daySteps) break;
            out.push_back(a);
            total += -a;
        } else {
            if(routeIdx >= route.size()) break;
            int from = route[routeIdx];
            int row = from / Height_Width;
            int col = from % Height_Width;
            if(row < 0 || row >= (int)Cost.size() || col < 0 || col >= (int)Cost[row].size()) break;
            int c = Cost[row][col];
            if(total + c > daySteps) break;
            out.push_back(a);
            total += c;
            routeIdx++;
        }
    }
    int rem = daySteps - total;
    if(rem > 0) out.push_back(-rem);
    return out;
}

#endif
