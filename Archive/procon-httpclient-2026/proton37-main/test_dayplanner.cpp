#include <iostream>
#include <vector>
#include <set>
#include <string>
#include "GraphType.h"
#include "HexGrid.h"
#include "Dijkstra.h"
#include "DayPlanner.h"

using namespace std;

static int g_fail = 0;

static void check(bool cond, const string& msg){
    if(cond) cout << "  [OK] " << msg << endl;
    else { cout << "  [NG] " << msg << endl; g_fail++; }
}

static string actionsToStr(const vector<int>& a){
    string s = "[";
    for(size_t i = 0; i < a.size(); i++){
        if(i) s += ",";
        s += to_string(a[i]);
    }
    s += "]";
    return s;
}

static string routeToStr(const vector<int>& r){
    string s = "[";
    for(size_t i = 0; i < r.size(); i++){
        if(i) s += ",";
        s += to_string(r[i]);
    }
    s += "]";
    return s;
}

// 全シナリオ共通の不変条件チェック:
// ・行動計画の合計歩数が daySteps とぴったり一致するか(1歩でもズレるとチーム全体の提出が無効になるルール)
// ・route が実際に隣接セルのみを辿っているか(方向計算が破綻していないか)
// ・actions の値が仕様通りか(0-5の移動方向、または負の待機ステップ数)
static void checkPlanInvariants(const HexMap& map, int daySteps, const vector<AgentPlan>& plans, const string& label){
    for(size_t i = 0; i < plans.size(); i++){
        const AgentPlan& ap = plans[i];
        string who = label + " agent" + to_string(ap.agentIndex);
        check(ap.totalSteps == daySteps, who + ": totalSteps(" + to_string(ap.totalSteps) + ") == daySteps(" + to_string(daySteps) + ")");

        bool routeOk = true;
        for(size_t j = 0; j + 1 < ap.route.size(); j++){
            if(map.directionTo(ap.route[j], ap.route[j+1]) == -1){ routeOk = false; break; }
        }
        check(routeOk, who + ": route consists only of adjacent hex moves");

        bool actionsOk = true;
        for(size_t k = 0; k < ap.actions.size(); k++){
            int a = ap.actions[k];
            if(a >= 0){ if(a > 5) actionsOk = false; }
            else { if(a == 0) actionsOk = false; }
        }
        check(actionsOk, who + ": all actions are valid (0-5 direction, or negative wait count)");
        check(ap.finalFuel >= 0 || label.find("supply") != string::npos, who + ": finalFuel is never negative");
    }
}

int main(){
    cout << "======================================================" << endl;
    cout << "シナリオD: 系列多様性優先(遠くても未獲得系列を優先するか)" << endl;
    cout << "======================================================" << endl;
    {
        // 直線マップ: cell0-5, 全て平地(step2/fuel1)。燃料は制約にならない量を用意。
        HexMap map; map.height = 1; map.width = 6;
        map.terrain.assign(6, Terrain::PLAIN);
        map.roadStatus.assign(6, -1);

        // 巡回車はcell2からスタート。brand1(獲得済)はcell1(左へ2歩)、
        // brand2(未獲得)はcell5(右へ6歩)にあり、互いに逆方向なので経路が重ならない
        // (=どちらを明示的な目的地として先に選ぶかを、通り道のボーナス回収と
        //   混同せずに検証できる)。
        DayPlanInput in;
        in.map = map;
        in.daySteps = 20;
        in.fuelLimit = 100;
        in.spots = {
            SpotInfo{1, 1, 1}, // pos=1, brand=1(既に前日までに獲得済), stock=1 : 近い(d=2)だが左方向
            SpotInfo{5, 2, 1}, // pos=5, brand=2(まだ未獲得), stock=1          : 遠い(d=6)だが右方向
        };
        in.patrols = { PatrolInput{0, 2, 100} };
        in.brandsCollectedEver = {1}; // brand1は前日までに獲得済み(今日はまだ=value2)

        DayPlanResult r = planDay(in);
        checkPlanInvariants(in.map, in.daySteps, r.patrolPlans, "D-patrol");

        const AgentPlan& ap = r.patrolPlans[0];
        cout << "  actions=" << actionsToStr(ap.actions) << " route=" << routeToStr(ap.route) << endl;
        cout << "  brandsCollectedToday=" << routeToStr(ap.brandsCollectedToday) << endl;

        check(ap.brandsCollectedToday.size() >= 1 && ap.brandsCollectedToday[0] == 2,
              "遠いが未獲得のbrand2を、近いが獲得済のbrand1より先に取りに行く(経路は重ならない設計)");
        check(ap.brandsCollectedToday.size() == 2 && ap.brandsCollectedToday[1] == 1,
              "その後、逆方向のbrand1も回収する(2件とも回収)");
        vector<int> expectedActions = {2,2,2, 5,5,5,5, -6};
        check(ap.actions == expectedActions, "actions が手計算値 [2,2,2,5,5,5,5,-6] と一致する");
    }

    cout << "\n======================================================" << endl;
    cout << "シナリオE: 目的地までの経路上にある別スポットのボーナス回収" << endl;
    cout << "======================================================" << endl;
    {
        HexMap map; map.height = 1; map.width = 6;
        map.terrain.assign(6, Terrain::PLAIN);
        map.roadStatus.assign(6, -1);

        DayPlanInput in;
        in.map = map;
        in.daySteps = 20;
        in.fuelLimit = 100;
        in.spots = {
            SpotInfo{1, 7, 1}, // pos=1, brand=7, stock=1 (最初の一手で選ばれるはず: 一番近い)
            SpotInfo{2, 7, 1}, // pos=2, brand=7(同じ系列), stock=1 (2回目以降は価値が下がり、通り道のボーナスになるはず)
            SpotInfo{5, 8, 1}, // pos=5, brand=8, stock=1 (2回目の目的地: 遠いが未獲得系列)
        };
        in.patrols = { PatrolInput{0, 0, 100} };

        DayPlanResult r = planDay(in);
        checkPlanInvariants(in.map, in.daySteps, r.patrolPlans, "E-patrol");

        const AgentPlan& ap = r.patrolPlans[0];
        cout << "  actions=" << actionsToStr(ap.actions) << " route=" << routeToStr(ap.route) << endl;
        cout << "  brandsCollectedToday=" << routeToStr(ap.brandsCollectedToday) << endl;

        vector<int> expectedBrands = {7, 7, 8};
        check(ap.brandsCollectedToday == expectedBrands,
              "brandsCollectedToday が [7,7,8] と一致する(2件目のbrand7は通り道のボーナス回収)");
        vector<int> expectedActions = {2, 2, 2, 2, 2, -10};
        check(ap.actions == expectedActions,
              "actions が手計算値 [2,2,2,2,2,-10] と一致する");
    }

    cout << "\n======================================================" << endl;
    cout << "シナリオC1: 補給車の余裕がちょうど0(合流の相互待機1歩が取れない) → 救助できない" << endl;
    cout << "======================================================" << endl;
    {
        HexMap map; map.height = 1; map.width = 6;
        map.terrain.assign(6, Terrain::PLAIN);
        map.roadStatus.assign(6, -1);

        // [設計メモ] スポットはあえて至近(cell1, d=2)に置き、燃料を0にすることで
        // 「ステップ予算的には行けるが燃料が無くて行けない(stuckForFuel)」を
        // daySizeに関係なく確実に発生させる。これにより、daySteps を補給車側の
        // 余裕(d+1 の境界)だけをピンポイントで調整するための変数として使える。
        DayPlanInput in;
        in.map = map;
        in.daySteps = 6; // 補給車(cell3)->巡回車(cell0)の距離6とちょうど同じ(合流後の相互待機1歩の余裕が無い)
        in.fuelLimit = 100;
        in.spots = { SpotInfo{1, 9, 1} }; // 至近だが燃料切れで到達不能にする
        in.patrols = { PatrolInput{0, 0, 0} }; // 燃料0(1歩も燃料を使えない)
        in.supplies = { SupplyInput{0, 3} };

        DayPlanResult r = planDay(in);
        checkPlanInvariants(in.map, in.daySteps, r.patrolPlans, "C1-patrol");
        checkPlanInvariants(in.map, in.daySteps, r.supplyPlans, "C1-supply");

        const AgentPlan& pp = r.patrolPlans[0];
        const AgentPlan& sp = r.supplyPlans[0];
        cout << "  patrol actions=" << actionsToStr(pp.actions) << " finalFuel=" << pp.finalFuel << endl;
        cout << "  supply actions=" << actionsToStr(sp.actions) << endl;

        check(pp.finalFuel == 0, "余裕が無いため補給は発生せず、燃料は元の0のまま");
        check(pp.route.size() == 1, "巡回車は一歩も動けない(スポットに燃料切れで到達不能)");
        vector<int> expPatrol = {-6};
        vector<int> expSupply = {-6};
        check(pp.actions == expPatrol, "patrol actions == [-6](終日待機)");
        check(sp.actions == expSupply, "supply actions == [-6](間に合わないので終日待機)");
    }

    cout << "\n======================================================" << endl;
    cout << "シナリオC2: 補給車の余裕がちょうど+1(合流の相互待機1歩がギリギリ取れる) → 救助できる" << endl;
    cout << "======================================================" << endl;
    {
        HexMap map; map.height = 1; map.width = 6;
        map.terrain.assign(6, Terrain::PLAIN);
        map.roadStatus.assign(6, -1);

        DayPlanInput in;
        in.map = map;
        in.daySteps = 7; // C1からdaySteps+1だけ増やし、ギリギリ間に合う条件にする
        in.fuelLimit = 100;
        in.spots = { SpotInfo{1, 9, 1} };
        in.patrols = { PatrolInput{0, 0, 0} };
        in.supplies = { SupplyInput{0, 3} };

        DayPlanResult r = planDay(in);
        checkPlanInvariants(in.map, in.daySteps, r.patrolPlans, "C2-patrol");
        checkPlanInvariants(in.map, in.daySteps, r.supplyPlans, "C2-supply");

        const AgentPlan& pp = r.patrolPlans[0];
        const AgentPlan& sp = r.supplyPlans[0];
        cout << "  patrol actions=" << actionsToStr(pp.actions) << " finalFuel=" << pp.finalFuel << endl;
        cout << "  supply actions=" << actionsToStr(sp.actions) << endl;

        check(pp.finalFuel == in.fuelLimit, "ギリギリ間に合って満タンに補給される(ただしその後動く歩数は残っていない)");
        vector<int> expPatrol = {-7};
        vector<int> expSupply = {5, 5, 5, -1};
        check(pp.actions == expPatrol, "patrol actions == [-7](その場で補給車を待ち続けて日が終わる)");
        check(sp.actions == expSupply, "supply actions == [5,5,5,-1](手計算値と一致)");
    }

    cout << "\n======================================================" << endl;
    cout << "シナリオB: 燃料切れ→補給車が救助→その後スポットまで移動して回収" << endl;
    cout << "======================================================" << endl;
    {
        HexMap map; map.height = 1; map.width = 6;
        map.terrain.assign(6, Terrain::PLAIN);
        map.roadStatus.assign(6, -1);

        DayPlanInput in;
        in.map = map;
        in.daySteps = 30;
        in.fuelLimit = 100;
        in.spots = { SpotInfo{5, 9, 1} };
        in.patrols = { PatrolInput{0, 0, 1} };
        in.supplies = { SupplyInput{0, 2} };

        DayPlanResult r = planDay(in);
        checkPlanInvariants(in.map, in.daySteps, r.patrolPlans, "B-patrol");
        checkPlanInvariants(in.map, in.daySteps, r.supplyPlans, "B-supply");

        const AgentPlan& pp = r.patrolPlans[0];
        const AgentPlan& sp = r.supplyPlans[0];
        cout << "  patrol actions=" << actionsToStr(pp.actions) << " route=" << routeToStr(pp.route)
             << " finalFuel=" << pp.finalFuel << " brands=" << routeToStr(pp.brandsCollectedToday) << endl;
        cout << "  supply actions=" << actionsToStr(sp.actions) << " route=" << routeToStr(sp.route) << endl;

        vector<int> expPatrol = {-5, 2,2,2,2,2, -15};
        vector<int> expSupply = {5, 5, -26};
        check(pp.actions == expPatrol, "patrol actions が手計算値 [-5,2,2,2,2,2,-15] と一致する");
        check(sp.actions == expSupply, "supply actions が手計算値 [5,5,-26] と一致する");
        check(pp.finalFuel == 95, "補給(満タン100)後にスポットまで移動しfuel5消費= 95");
        vector<int> expBrand = {9};
        check(pp.brandsCollectedToday == expBrand, "救助後、目的のスポット(brand9)を回収できている");
    }

    cout << "\n======================================================" << endl;
    cout << "シナリオF: 在庫が2以上のスポットに連続してとどまって回収できるか(無限ループ回帰テスト)" << endl;
    cout << "======================================================" << endl;
    {
        // [回帰テスト] 目的地までの距離が0(=既にそこにいる)になる場合の
        // ボーナス回収処理に無限ループのバグがあり、在庫(stock)が2以上のスポットで
        // しか再現しなかったため、これまでのテスト(全てstock=1)では検出できていなかった。
        // このシナリオはその再発防止用。
        HexMap map; map.height = 1; map.width = 6;
        map.terrain.assign(6, Terrain::PLAIN);
        map.roadStatus.assign(6, -1);

        DayPlanInput in;
        in.map = map;
        in.daySteps = 20;
        in.fuelLimit = 100;
        in.spots = { SpotInfo{2, 5, 3} }; // pos=2, brand=5, stock=3(2以上)
        in.patrols = { PatrolInput{0, 0, 100} };

        DayPlanResult r = planDay(in); // ここで無限ループしないこと自体が最大の検証点
        checkPlanInvariants(in.map, in.daySteps, r.patrolPlans, "F-patrol");

        const AgentPlan& ap = r.patrolPlans[0];
        cout << "  actions=" << actionsToStr(ap.actions) << " route=" << routeToStr(ap.route)
             << " brands=" << routeToStr(ap.brandsCollectedToday) << endl;

        vector<int> expBrand = {5,5,5};
        check(ap.brandsCollectedToday == expBrand, "stock3の同じスポットから3回とも正しく回収できている(無限ループしない)");
        // pos=2は平地(step2)を2ホップ(0->1->2)進んだ先なので、移動コストは4(2+2)。
        vector<int> expActions = {2,2,-16};
        check(ap.actions == expActions, "actions が手計算値 [2,2,-16] と一致する(移動は2ホップぶんで済み、あとは待機)");
    }

    cout << "\n======================================================" << endl;
    cout << "シナリオA: 2台の巡回車で系列を分担できるか(公平な割当の確認・目視)" << endl;
    cout << "======================================================" << endl;
    {
        HexMap map; map.height = 3; map.width = 5;
        map.terrain.assign(15, Terrain::PLAIN);
        map.roadStatus.assign(15, -1);

        DayPlanInput in;
        in.map = map;
        in.daySteps = 20;
        in.fuelLimit = 1000;
        in.spots = {
            SpotInfo{ map.cellAt(0,1), 1, 1 }, // P0の近く
            SpotInfo{ map.cellAt(2,3), 2, 1 }, // P1の近く
            SpotInfo{ map.cellAt(1,2), 3, 1 }, // ほぼ中間
        };
        in.patrols = {
            PatrolInput{0, map.cellAt(0,0), 1000},
            PatrolInput{1, map.cellAt(2,4), 1000},
        };

        DayPlanResult r = planDay(in);
        checkPlanInvariants(in.map, in.daySteps, r.patrolPlans, "A-patrol");

        set<int> allBrands;
        for(size_t i = 0; i < r.patrolPlans.size(); i++){
            const AgentPlan& ap = r.patrolPlans[i];
            cout << "  patrol" << ap.agentIndex << ": route=" << routeToStr(ap.route)
                 << " brands=" << routeToStr(ap.brandsCollectedToday) << endl;
            for(size_t k = 0; k < ap.brandsCollectedToday.size(); k++) allBrands.insert(ap.brandsCollectedToday[k]);
        }
        check(allBrands.size() == 3, "3系列すべてがチーム全体として回収できている");

        bool p0GotBrand1 = false, p1GotBrand2 = false;
        for(int b : r.patrolPlans[0].brandsCollectedToday) if(b == 1) p0GotBrand1 = true;
        for(int b : r.patrolPlans[1].brandsCollectedToday) if(b == 2) p1GotBrand2 = true;
        check(p0GotBrand1, "P0(左上スタート)が自分の近くのbrand1を獲得している");
        check(p1GotBrand2, "P1(右下スタート)が自分の近くのbrand2を獲得している");

        bool overlap = false;
        for(int b : r.patrolPlans[0].brandsCollectedToday)
            for(int b2 : r.patrolPlans[1].brandsCollectedToday)
                if(b == b2) overlap = true;
        check(!overlap, "同じ系列を2台が重複して数えていない(brandsCollectedTodayの中身が別々)");
    }

    cout << "\n======================================================" << endl;
    if(g_fail == 0){
        cout << "全テスト成功 (fail=0)" << endl;
    } else {
        cout << "失敗あり: " << g_fail << " 件" << endl;
    }
    cout << "======================================================" << endl;
    return g_fail == 0 ? 0 : 1;
}
