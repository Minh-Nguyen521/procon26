#ifndef HEX_GRID_H
#define HEX_GRID_H
#include <vector>
#include "GraphType.h" 

using namespace std;

namespace Terrain {
    const int PLAIN    = 0; // 平地
    const int ROAD      = 1; // 道路
    const int MOUNTAIN  = 2; // 山地
    const int POND      = 3; // 池(進入不可)
}

namespace RoadStatus {
    const int SMOOTH    = 0; // 順調
    const int CONGESTED = 1; // 混雑
    const int JAMMED    = 2; // 渋滞
}

// 移動元セルの地形(+道路なら状態)に応じた「ステップ数」と「燃料」。
// 池の場合は step=-1 (進入不可) を返す。
//
// 表1(競技部門のご案内 p.9)より:
//   平地      : step=2, fuel=1
//   山地      : step=3, fuel=2
//   道路・順調 : step=1, fuel=2
//   道路・混雑 : step=2, fuel=2
//   道路・渋滞 : step=4, fuel=2
//   池        : 進入不可
struct CellCost { int step; int fuel; };

inline CellCost terrainCost(int terrain, int roadStatus){
    switch(terrain){
        case Terrain::PLAIN:    return {2, 1};
        case Terrain::MOUNTAIN: return {3, 2};
        case Terrain::POND:     return {-1, -1};
        case Terrain::ROAD:
            switch(roadStatus){
                case RoadStatus::SMOOTH:    return {1, 2};
                case RoadStatus::CONGESTED: return {2, 2};
                case RoadStatus::JAMMED:    return {4, 2};
                default: return {-1, -1};
            }
        default: return {-1, -1};
    }
}

// ヘキサうどんのマップ本体。
// セルは pos = row * width + col の1次元番号で表す(フォーマット資料の図1と同じ)。
//
// 六角形の並び方は「偶数行が右にずれる」形で固定(Q&Aその1 Q1)。
// 方向番号は 0=左上, 1=右上, 2=右, 3=右下, 4=左下, 5=左 (時計回り)
// (行動計画の回答フォーマットおよび補足資料の「2は右移動、5は左移動」の記載と整合)。
//
// ※ 斜め方向(0,1,3,4)の隣接セル座標は、公式資料に載っている
//   「偶数行が右にずれる」という文章記述から標準的なオフセット座標系
//   (いわゆる even-r 型)で導出したものです。実際のマップ画像と付き合わせて
//   ズレがないか確認してください(if ズレていたら isEvenRowShiftedRight の
//   偶数/奇数の割り当てを入れ替えるだけで直せるように書いています)。
struct HexMap {
    int height = 0;
    int width = 0;
    vector<int> terrain;     // size height*width, Terrain::*
    vector<int> roadStatus;  // size height*width, ROAD以外は無視してよい(-1などでOK)

    int rowOf(int p) const { return p / width; }
    int colOf(int p) const { return p % width; }
    int cellAt(int row, int col) const {
        if(row < 0 || row >= height || col < 0 || col >= width) return -1;
        return row * width + col;
    }
    bool inRange(int p) const { return p >= 0 && p < height * width; }
    bool passable(int p) const { return inRange(p) && terrain[p] != Terrain::POND; }

    CellCost costOf(int p) const {
        if(!inRange(p)) return {-1, -1};
        return terrainCost(terrain[p], terrain[p] == Terrain::ROAD ? roadStatus[p] : -1);
    }

    // dir: 0=左上,1=右上,2=右,3=右下,4=左下,5=左。範囲外なら -1。
    int neighbor(int p, int dir) const {
        if(!inRange(p)) return -1;
        int row = rowOf(p), col = colOf(p);
        bool evenRow = (row % 2 == 0); // 偶数行が右にずれる前提での隣接計算
        int nr = row, nc = col;
        switch(dir){
            case 0: nr = row - 1; nc = evenRow ? col     : col - 1; break; // 左上
            case 1: nr = row - 1; nc = evenRow ? col + 1 : col;     break; // 右上
            case 2: nr = row;     nc = col + 1;                     break; // 右
            case 3: nr = row + 1; nc = evenRow ? col + 1 : col;     break; // 右下
            case 4: nr = row + 1; nc = evenRow ? col     : col - 1; break; // 左下
            case 5: nr = row;     nc = col - 1;                     break; // 左
            default: return -1;
        }
        return cellAt(nr, nc);
    }

    // fromからtoへの方向番号(0-5)を求める。隣接していなければ-1。
    int directionTo(int from, int to) const {
        for(int d = 0; d < 6; d++){
            if(neighbor(from, d) == to) return d;
        }
        return -1;
    }
};

// その日の地形・交通量からグラフ(Edgeリスト)を構築する。
// エッジの重み・燃料は「移動元セル」の地形/道路状態で決まる
// (Q10・Q11の通り)。池セルからの発着は生成しない。
inline vector<vector<Edge>> buildDayGraph(const HexMap& map){
    int n = map.height * map.width;
    vector<vector<Edge>> g(n);
    for(int p = 0; p < n; p++){
        if(!map.passable(p)) continue; // 池からは移動しない(そもそもエージェントは池にいない)
        CellCost c = map.costOf(p);
        if(c.step < 0) continue; // 念のため
        for(int dir = 0; dir < 6; dir++){
            int to = map.neighbor(p, dir);
            if(to == -1) continue;          // マップ外
            if(!map.passable(to)) continue; // 池には入れない
            g[p].push_back({to, c.step, c.fuel});
        }
    }
    return g;
}

#endif
