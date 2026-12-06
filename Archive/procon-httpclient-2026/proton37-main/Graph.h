/*この部分ではグラフの作成する基本的な部分を作成する(移動できる部分の検出)*/
#ifndef GRAPH_H
#define GRAPH_H
#include <iostream>
#include <vector>
#include "GraphType.h"    // Edge構造体の定義はこちら([修正]の経緯はGraphType.h参照)
#include "Mapinfomation.h"
using namespace std;

extern vector<vector<Edge>> graph;

/*移動可能か判断して方向とコストをグラフの元となる配列に代入する関数*/
inline void Move_jodgment(vector<vector<int>>& Cost, int Height_Width, vector<vector<Edge>>& graph, vector<vector<int>>& Fuel){
    // [RECT-FIX] rectangular maps: Height_Width here is the STRIDE (= width,
    // server cell id = row*width + col). Vertical bounds use Cost.size().
    const int H = (int)Cost.size();
    graph.assign(H * Height_Width, vector<Edge>());
    int now;
    for(int y = 0; y < H; y++){
        for(int x = 0; x < Height_Width; x++){
            /*現在調べている座標を一次元の座標に変換*/
            now = y * Height_Width + x;
            if(Cost[y][x] == -1) continue;
            if(y % 2 == 0){
                /*左上*/
                if(y - 1 >= 0 && Cost[y - 1][x] != -1){
                    int next = (y - 1) * Height_Width + x;
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
                /*右上*/
                if(y - 1 >= 0 && x + 1 < Height_Width && Cost[y - 1][x + 1] != -1 ){
                    int next = (y - 1) * Height_Width + (x + 1);
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
                /*右*/
                if(x + 1 < Height_Width && Cost[y][x + 1] != -1){
                    int next = y * Height_Width + (x + 1);
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
                /*右下*/
                if(x + 1 < Height_Width && y + 1 < Height_Width && Cost[y + 1][x + 1] != -1){
                    int next = (y + 1) * Height_Width + (x + 1);
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
                /*左下*/
                if(y + 1 < H && Cost[y + 1][x] != -1){
                    int next = (y + 1) * Height_Width + x;
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
                /*左*/
                if(x - 1 >= 0 && Cost[y][x - 1] != -1){
                    int next = y * Height_Width + (x - 1);
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
            }
            else{
                /*左上*/
                if(x - 1 >= 0 && y - 1 >= 0 && Cost[y - 1][x - 1] != -1){
                    int next = (y - 1) * Height_Width + (x - 1);
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
                /*右上*/
                if(y - 1 >= 0 && Cost[y - 1][x] != -1){
                    int next = (y - 1) * Height_Width + x;
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
                /*右*/
                if(x + 1 < Height_Width && Cost[y][x + 1] != -1){
                    int next = y * Height_Width + (x + 1);
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
                /*右下*/
                if(y + 1 < H && Cost[y + 1][x] != -1){
                    int next = (y + 1) * Height_Width + x;
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
                /*左下*/
                if(y + 1 < H && x - 1 >= 0 && Cost[y + 1][x - 1] != -1){
                    int next = (y + 1) * Height_Width + (x - 1);
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
                /*左*/
                if(x - 1 >= 0 && Cost[y][x - 1] != -1){
                    int next = y * Height_Width + (x - 1);
                    graph[now].push_back({next,Cost[y][x], Fuel[y][x]});
                }
            }
        }
    }
}

#endif
