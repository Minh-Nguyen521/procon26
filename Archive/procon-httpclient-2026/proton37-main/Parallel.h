#ifndef PARALLEL_H
#define PARALLEL_H
#include <thread>
#include <vector>
#include <algorithm>
#include <cstdlib>
#ifdef _OPENMP
#include <omp.h>
#endif

// ============================================================
// 並列処理(OpenMP)のまとめ役のファイル。
//
// 多試行探索・翌日の見積もり・焼きなまし法は、どれも
//   「同じ処理を、スレッドごとに別の乱数で同時に動かし、最後に結果を集める」
// という形をしている。その「同時に動かす」部分をここにまとめた。
//
// ・OpenMP を有効にしてビルドした場合(-fopenmp):
//     #pragma omp parallel で、n 個のスレッドに func(0) 〜 func(n-1) を1回ずつ実行させる。
//     スレッド数は OpenMP の設定(環境変数 OMP_NUM_THREADS)で変えられる。
// ・OpenMP なしでビルドした場合:
//     std::thread で同じことをする(Mac で libomp が入っていない場合などの予備)。
//
// どちらの場合も、func(0) は呼び出したスレッド(メインのスレッド)自身が実行する。
//
// [注意] 計画づくりの途中で書き換える変数には thread_local が付いている(Mapinfomation.h など)。
// OpenMP はスレッドを使い回すので、前の日の値が残っていることがある。
// func の始めで、必ず今日の値を写し直すこと(SupplyRouteAStar.h の loadToday())。
// ============================================================

// 使うスレッドの数
inline int planThreadCount(){
    int n;
#ifdef _OPENMP
    n = omp_get_max_threads();             // OMP_NUM_THREADS が設定されていればその値、なければコアの数
#else
    n = (int)std::thread::hardware_concurrency();
#endif
    if(n <= 0) n = 1;
    n = std::min(n, 32);
    if(const char* e = std::getenv("PLAN_THREADS")) n = std::max(1, std::atoi(e)); // テスト用の上書き
    return n;
}

// 並列処理の方式の名前(ログ表示用)
inline const char* parallelBackendName(){
#ifdef _OPENMP
    return "OpenMP";
#else
    return "std::thread";
#endif
}

// func(0) 〜 func(n-1) を、n 個のスレッドで同時に1回ずつ実行する。全部終わるまで待つ。
template<class F>
inline void runParallel(int n, F func){
    if(n <= 1){ func(0); return; }
#ifdef _OPENMP
    #pragma omp parallel num_threads(n)
    {
        func(omp_get_thread_num());
    }
#else
    std::vector<std::thread> th;
    for(int t = 1; t < n; t++) th.emplace_back([&func, t](){ func(t); });
    func(0);
    for(auto& x : th) x.join();
#endif
}

#endif
