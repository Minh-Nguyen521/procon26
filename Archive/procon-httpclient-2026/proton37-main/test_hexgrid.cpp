#include <iostream>
#include <vector>
#include "GraphType.h"
#include "HexGrid.h"

using namespace std;

int main(){
    cout << "=== 地形コストの確認(表1と一致するか) ===" << endl;
    {
        CellCost plain = terrainCost(Terrain::PLAIN, -1);
        CellCost mountain = terrainCost(Terrain::MOUNTAIN, -1);
        CellCost pond = terrainCost(Terrain::POND, -1);
        CellCost roadSmooth = terrainCost(Terrain::ROAD, RoadStatus::SMOOTH);
        CellCost roadCongested = terrainCost(Terrain::ROAD, RoadStatus::CONGESTED);
        CellCost roadJammed = terrainCost(Terrain::ROAD, RoadStatus::JAMMED);
        cout << "平地      step=" << plain.step << " fuel=" << plain.fuel << " (期待値 step=2 fuel=1)" << endl;
        cout << "山地      step=" << mountain.step << " fuel=" << mountain.fuel << " (期待値 step=3 fuel=2)" << endl;
        cout << "池        step=" << pond.step << " (期待値 -1=進入不可)" << endl;
        cout << "道路順調  step=" << roadSmooth.step << " fuel=" << roadSmooth.fuel << " (期待値 step=1 fuel=2)" << endl;
        cout << "道路混雑  step=" << roadCongested.step << " fuel=" << roadCongested.fuel << " (期待値 step=2 fuel=2)" << endl;
        cout << "道路渋滞  step=" << roadJammed.step << " fuel=" << roadJammed.fuel << " (期待値 step=4 fuel=2)" << endl;
    }

    cout << "\n=== 補足資料の例(セル0,1=道路 セル2,3=平地)のグラフ確認 ===" << endl;
    {
        HexMap map;
        map.height = 1; map.width = 4;
        map.terrain = {Terrain::ROAD, Terrain::ROAD, Terrain::PLAIN, Terrain::PLAIN};
        map.roadStatus = {RoadStatus::SMOOTH, RoadStatus::CONGESTED, -1, -1};
        auto g = buildDayGraph(map);
        for(int p = 0; p < 4; p++){
            cout << "cell " << p << ": ";
            for(auto& e : g[p]){
                cout << "->(" << e.to << ",step=" << e.weight << ",fuel=" << e.fuel << ") ";
            }
            cout << endl;
        }
        cout << "(期待値: cell0->1 step1/fuel2, cell1->0,2 step2/fuel2, cell2->1,3 step2/fuel1, cell3->2 step2/fuel1)" << endl;
    }

    cout << "\n=== ヘキサ隣接セルの目視確認(5行5列, 偶数行が右にずれる想定) ===" << endl;
    {
        HexMap map;
        map.height = 5; map.width = 5;
        map.terrain.assign(25, Terrain::PLAIN);
        map.roadStatus.assign(25, -1);
        // 座標表示(このセッションのRead結果と同じ「行×列」の並びで表示)
        for(int r = 0; r < map.height; r++){
            if(r % 2 == 0) cout << "  "; // 偶数行を半セル分右にずらして表示(視覚確認用。ルール通り偶数行を右に)
            for(int c = 0; c < map.width; c++){
                cout << map.cellAt(r,c) << "\t";
            }
            cout << endl;
        }
        cout << endl;
        int center = map.cellAt(2,2); // 偶数行(row=2)上のセル
        cout << "中心セル(row=2,col=2)=" << center << " の6方向隣接:" << endl;
        const char* names[6] = {"左上(0)","右上(1)","右(2)","右下(3)","左下(4)","左(5)"};
        for(int d = 0; d < 6; d++){
            int nb = map.neighbor(center, d);
            cout << "  " << names[d] << " -> " << nb;
            if(nb != -1) cout << " (row=" << map.rowOf(nb) << ",col=" << map.colOf(nb) << ")";
            cout << endl;
        }
        cout << endl;
        int center2 = map.cellAt(1,2); // 奇数行(row=1)上のセル
        cout << "別の中心セル(row=1,col=2)=" << center2 << " の6方向隣接:" << endl;
        for(int d = 0; d < 6; d++){
            int nb = map.neighbor(center2, d);
            cout << "  " << names[d] << " -> " << nb;
            if(nb != -1) cout << " (row=" << map.rowOf(nb) << ",col=" << map.colOf(nb) << ")";
            cout << endl;
        }
        cout << endl << "相互性チェック(A->Bの逆はB->A?): ";
        bool okAll = true;
        for(int p = 0; p < 25; p++){
            for(int d = 0; d < 6; d++){
                int nb = map.neighbor(p, d);
                if(nb == -1) continue;
                int back = map.directionTo(nb, p);
                if(back == -1){ okAll = false; cout << "\n  NG: " << p << "->" << nb << " の逆方向が見つからない"; }
            }
        }
        cout << (okAll ? "全て整合" : "") << endl;
    }

    return 0;
}
