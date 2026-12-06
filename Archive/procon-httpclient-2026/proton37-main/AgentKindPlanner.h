#ifndef AGENT_KIND_PLANNER_H
#define AGENT_KIND_PLANNER_H
#include <vector>
#include <algorithm>
#include <cmath>

using namespace std;

// ============================================================
// 巡回車(kind=0)・補給車(kind=1)の内訳を決める。
//
// [なぜこれが要るか]
// エージェント種別はPOST /agentで試合開始前に1回だけ提出する値で、
// 試合中には変更できない。巡回車は燃料(fuelLemit)を使い切ると、
// 補給車に満タンにしてもらうまで(DayPlanner.hのadvanceOneSpot/
// stuckForFuel)その日はもう動けない。そのため補給車が1台も居ないと、
// 燃料切れになった巡回車はそれ以降ずっと足止めされたままになる
// (試合中に内訳を送り直すことはできないため、一度でも0台にすると
// 最後まで補給車なしで戦うことになる)。
//
// [考え方]
// 補給車は自分では系列を集めない(集荷に貢献するのは巡回車だけ)ので、
// 台数が多ければ良いわけではない。逆に少なすぎる(0台を含む)と、
// 巡回車が燃料切れで止まるリスクが上がる。そこで「燃料タンク
// (fuelLemit)がマップの広さに対してどれだけ厳しいか」という、
// 試合を通じて変わらない値だけから、試合前に補給車の必要割合を
// 見積もる。
//
//   tightness = (マップの縦+横) / fuelLemit
//
// tightness が小さい(燃料に余裕がある)ほど補給車は少なくてよく、
// 大きい(燃料が厳しい)ほど補給車の割合を増やす。
//
// [注意・既知の制約(まだ対応していないこと)]
// ・マップの壁の配置までは見ておらず、「縦+横」という単純な目安だけを
//   使っている。より正確にするには、実際のグラフ上での2点間最短距離の
//   最大値を使う方法がある。
// ・どのエージェント(何番目)を補給車にするかは初期位置を考慮せず、
//   配列の後ろ側から順に選んでいるだけ。
// ・1日ごとのdaySteps(1日に動ける歩数)は考慮していない。
// これらはPreMatchInfo.hの「正方形でないマップ」の注意書きと同じく、
// 今後の改善点として認識したうえで、まずは「補給車0台」という
// 一番大きな問題を解消することを優先した設計にしている。
// ============================================================

inline vector<int> decideAgentKinds(int totalAgents, int fuelLemit, int mapHeight, int mapWidth){
    vector<int> kinds(totalAgents, 0); // まず全員を巡回車(0)にしておく
    if(totalAgents <= 1) return kinds; // 1台しかいないなら、その1台は巡回車にするしかない

    int mapScale = mapHeight + mapWidth;
    if(mapScale <= 0) mapScale = 1;
    double tightness = (double)mapScale / (double)max(1, fuelLemit);

    int numSupply;
    if(tightness <= 1.0)      numSupply = 1;                      // 余裕がある: 保険で最低1台
    else if(tightness <= 2.0) numSupply = max(1, totalAgents / 4); // やや厳しい: 全体の約1/4
    else                       numSupply = max(1, totalAgents / 3); // 厳しい: 全体の約1/3

    numSupply = min(numSupply, totalAgents - 1); // 巡回車は最低1台残す

    // 配列の後ろ側 numSupply 台を補給車(1)にする
    for(int i = totalAgents - numSupply; i < totalAgents; i++) kinds[i] = 1;
    return kinds;
}
// 1日に消費しそうな燃料と台数から、補給車の台数を決める。
//   ・基本は全体の約1/4(四捨五入)を補給車にする
//   ・1日の燃料消費の見込みが燃料上限を超える(燃料が厳しい)マップでは約1/3にする
//   ・補給車は最低1台、巡回車も最低1台残す
// 燃料消費の見込み = (通れるセルの「燃料 / ステップ数」の平均) × (最も長い日のステップ数)
//   平地 1/2 = 0.5, 道路(順調) 2/1 = 2.0, 山地 2/3 ≒ 0.67
inline vector<int> decideAgentKindsByDemand(int totalAgents, int fuelLimit,
                                            const vector<vector<int>>& cells,
                                            const vector<int>& daySteps){
    vector<int> kinds(totalAgents, 0);
    if(totalAgents <= 1) return kinds;

    double sum = 0; int cnt = 0;
    for(const auto& row : cells) for(int t : row){
        if(t == 0){ sum += 1.0 / 2.0; cnt++; }       // 平地
        else if(t == 1){ sum += 2.0 / 1.0; cnt++; }  // 道路(順調として見積もる)
        else if(t == 2){ sum += 2.0 / 3.0; cnt++; }  // 山地
    }
    double fuelPerStep = cnt ? sum / cnt : 1.0;
    int maxSteps = 0;
    for(int s : daySteps) maxSteps = max(maxSteps, s);
    double demand = fuelPerStep * maxSteps / max(1, fuelLimit); // 1を超えると1日で燃料が尽きる見込み

    // [変更] 補給車はうどんを取れず、同じ巡回車が同じスポットから取れるのは1日1玉まで(A8/A17)なので、
    // 玉数は「巡回車の台数」で上限が決まる。手元の比較では、補給車は1台が一番玉数が多く、
    // 種類数の累積も落ちなかった(0台だと燃料切れで種類数が大きく落ちる)。9台以上のときだけ2台にする。
    // 以前の決め方: share = (demand > 1.0) ? 1/3 : 1/4; numSupply = 四捨五入(totalAgents * share)
    // [UPGRADE R3] demand-driven fleet: the hardcoded (>=9)?2:1 rule ignores
    // board fuel-tightness entirely (computed demand was discarded). Restore
    // the demand estimate as a SECOND tanker trigger on fuel-hungry boards,
    // keeping 1 tanker as the proven optimum otherwise:
    //   demand <= 1.5  -> 1 tanker (classic optimum, fuel never binds)
    //   demand  > 1.5  -> 2 tankers (>=6 agents) or ceil(A/3) capped at 3
    int numSupply = (totalAgents >= 9) ? 2 : 1;
    if(demand > 1.5){
        int byDemand = (totalAgents >= 6) ? 2 : max(1, totalAgents / 3);
        numSupply = max(numSupply, min(byDemand, 3));
    }
    numSupply = max(1, min(numSupply, totalAgents - 1));

    for(int i = totalAgents - numSupply; i < totalAgents; i++) kinds[i] = 1;
    return kinds;
}

// [UPGRADE R3] POSITION-AWARE TANKER IDENTITY.
// The original code assigns the LAST numSupply agents as tankers regardless
// of start positions — a tanker spawned far from the fleet's working area
// wastes most of each day commuting. Pick the tanker INDICES by geometry:
// the agent whose start cell is closest to the CENTROID of all spot cells
// (best expected access to the whole fleet). Requires start cells, which
// client.cpp has at hand (setting->getAgents()).
inline vector<int> chooseTankerIndices(int totalAgents, int numSupply,
                                       const vector<int>& agentStartCells,
                                       const vector<int>& spotCells,
                                       int mapWidth){
    vector<int> kinds(totalAgents, 0);
    if(totalAgents <= 1 || numSupply <= 0 || agentStartCells.empty()) return kinds;
    numSupply = min(numSupply, totalAgents - 1);

    // centroid of spots (row-major over spot cells)
    double cy = 0, cx = 0;
    for(int p : spotCells){ cy += p / mapWidth; cx += p % mapWidth; }
    if(!spotCells.empty()){ cy /= spotCells.size(); cx /= spotCells.size(); }

    // rank agents by distance to the spot centroid (closest = best tanker)
    vector<pair<double,int>> byDist; // (dist, agentIdx)
    for(int i = 0; i < totalAgents; i++){
        int r = agentStartCells[i] / mapWidth;
        int c = agentStartCells[i] % mapWidth;
        byDist.push_back({hypot((double)r - cy, (double)c - cx), i});
    }
    sort(byDist.begin(), byDist.end());
    for(int k = 0; k < numSupply; k++) kinds[byDist[k].second] = 1;
    return kinds;
}

#endif
