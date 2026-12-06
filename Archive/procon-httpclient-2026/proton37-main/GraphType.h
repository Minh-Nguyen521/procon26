#ifndef GRAPH_TYPE_H
#define GRAPH_TYPE_H

// エッジ(辺)の型定義だけを置くファイル。
//
// [経緯] 今回、グラフ"生成"のロジック(Move_jodgment)をGraph.hに統合したところ、
// Graph.hがMapinfomation.h(Cost/Fuel/Height_Widthなど)に依存するようになりました。
// 一方でDijkstra.h・HexGrid.h・DayPlanner.h(以前納品した、公式ルールベースの
// もう一つの実装)は、Edge構造体の「型」さえあればよく、Move_jodgmentや
// Mapinfomation.hには依存しません。
// これらが今後もそのまま動くように、Edge型の定義だけをこのファイルに独立させ、
// Dijkstra.h/HexGrid.hはこちらを、Graph.h(Move_jodgment側)はこのファイルを
// includeした上で使う、という形にしています(Edge構造体の定義が2箇所に
// 重複して「多重定義エラー」になるのを防ぐため)。
struct Edge{
    int to; /*どこへ向かうか*/
    int weight; /*消費ステップ数*/
    int fuel; /*燃料消費量*/
    Edge(int t, int w, int f) : to(t), weight(w), fuel(f) {}
};

#endif
