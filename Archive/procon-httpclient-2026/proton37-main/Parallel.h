#ifndef PARALLEL_H
#define PARALLEL_H
#include <thread>
#include <vector>
#include <algorithm>
#include <cstdlib>
#include <cstring>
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
//
// ============================================================
// 2026-12-07 UPDATE: P/E-CORE AWARE SCHEDULING (hybrid CPUs)
//
// Heavy tasks (multi-trial search / SA anneal / estimateNextDay
// inner replays) are compute-bound and latency-critical -> tag for
// PERFORMANCE cores. Light bookkeeping (agent-kind decide, plan
// encode, step validation) is tagged for EFFICIENCY cores.
//
//   macOS (Apple Silicon, e.g. M2 = 4P+4E): pthread_set_qos_class_self_np
//     QOS_CLASS_USER_INTERACTIVE -> P-cores, QOS_CLASS_UTILITY -> E-cores.
//   Windows (Intel/AMD hybrid, Alder Lake+; also fine on homogeneous):
//     SetThreadIdealProcessor hint (first cores = performance class
//     under Windows 11 hybrid scheduling).
//   Linux/others: no-op, OS default scheduling.
//
// runParallel(n, func)      ... HEAVY  (multi-trial search, SA anneal,
//                               estimateNextDay) — P-core preferred
// runParallelLight(n, func) ... LIGHT  (encode/validation/kind-select)
//                               — E-core preferred
// PLAN_QOS=off disables QoS tagging entirely (A/B / debugging).
// ============================================================

// ---- QoS helpers ------------------------------------------------
#if defined(__APPLE__)
#  include <pthread.h>
#  include <sys/qos.h>
#  include <sys/sysctl.h>
enum class Workload { Heavy, Light };
inline void setThreadQos(Workload wl) {
    if (wl == Workload::Heavy) {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    } else {
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    }
}
#elif defined(__linux__)
// ---- Linux hybrid topology (2026-12-07): ARM big.LITTLE / Intel hybrid
// expose per-cpu max frequencies under sysfs; highest = performance
// cores. sched_setaffinity narrows heavy workers to that set; light
// workers keep the default mask (scheduler naturally uses idle cores).
// Homogeneous CPUs -> single freq class -> no-op. No sysfs (container)
// -> no-op. Nothing to configure.
#  include <sched.h>
#  include <unistd.h>
#  include <cstdio>
#  include <vector>
#  include <algorithm>
#  include <utility>
enum class Workload { Heavy, Light };
inline const std::vector<int>& perfCpuSet(){
    static const std::vector<int> set = [] {
        std::vector<std::pair<long long,int>> freqs;
        for (int cpu = 0; cpu < 512; ++cpu) {
            char path[128];
            std::snprintf(path, sizeof path,
                "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
            FILE* f = std::fopen(path, "r");
            if (!f) break;
            long long fr = 0;
            if (std::fscanf(f, "%lld", &fr) == 1 && fr > 0)
                freqs.push_back({fr, cpu});
            std::fclose(f);
        }
        std::vector<int> out;
        if (freqs.empty()) return out;
        long long best = 0;
        for (auto& p : freqs) best = std::max(best, p.first);
        for (auto& p : freqs)
            if (p.first * 100 >= best * 80) out.push_back(p.second);
        return out;
    }();
    return set;
}
inline void setThreadQos(Workload wl) {
    if (wl == Workload::Light) return;   // default mask: scheduler's call
    const auto& perf = perfCpuSet();
    if (perf.empty()) return;           // homogeneous/container: no-op
    cpu_set_t cs; CPU_ZERO(&cs);
    for (int c : perf) CPU_SET(c, &cs);
    sched_setaffinity(0, sizeof(cs), &cs);   // failure = silent no-op
}
#elif defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
enum class Workload { Heavy, Light };
inline void setThreadQos(Workload wl) {
    if (wl == Workload::Heavy) {
        // Prefer processor 0 (Windows hybrid scheduler places the
        // performance class first). Ideal-processor is a HINT — the
        // scheduler may still move us, which is the safe behavior.
        SetThreadIdealProcessor(GetCurrentThread(), 0);
    } else {
        // Round-robin across logical processors for light workers.
        static volatile LONG lightCounter = 1;
        SYSTEM_INFO si; GetSystemInfo(&si);
        LONG n = (LONG)si.dwNumberOfProcessors;
        LONG pick = (InterlockedIncrement(&lightCounter)) % n;
        SetThreadIdealProcessor(GetCurrentThread(), pick);
    }
}
#else
enum class Workload { Heavy, Light };
inline void setThreadQos(Workload) {}
#endif

// 使うスレッドの数
inline int planThreadCount(){
    int n;
#ifdef _OPENMP
    n = omp_get_max_threads();
#else
    n = (int)std::thread::hardware_concurrency();
#endif
    if(n <= 0) n = 1;
    n = std::min(n, 32);
    if(const char* e = std::getenv("PLAN_THREADS")) n = std::max(1, std::atoi(e));
    // 2026-12-07 multi-instance: PROCON_THREADS caps THIS instance when
    // several clients run side-by-side (allocate cores/K per instance).
    // Takes precedence over PLAN_THREADS; total across instances should
    // stay <= logical core count.
    if(const char* e = std::getenv("PROCON_THREADS")) n = std::max(1, std::atoi(e));
    return n;
}

// P-coreの数(macOS: hw.perflevel0.physicalcpu; 他OS: 全コア扱い)
inline int performanceCoreCount(){
#if defined(__APPLE__)
    int pc = 0; size_t sz = sizeof(pc);
    if (sysctlbyname("hw.perflevel0.physicalcpu", &pc, &sz, nullptr, 0) != 0 || pc <= 0) {
        pc = planThreadCount();
    }
    return pc;
#else
    return planThreadCount();
#endif
}

// 並列処理の方式の名前(ログ表示用)
inline const char* parallelBackendName(){
#ifdef _OPENMP
    return "OpenMP";
#else
    return "std::thread";
#endif
}

inline bool planQosOff(){
    static const bool off = []{
        const char* e = std::getenv("PLAN_QOS");
        return e && std::strcmp(e, "off") == 0;
    }();
    return off;
}

// 共通実装: n 個のスレッドで func(0)..func(n-1) を1回ずつ実行して待つ。
// wl に応じて各ワーカースレッドに QoS タグを付ける。
template<class F>
inline void runParallelImpl(int n, F func, Workload wl){
    if(n <= 1){
        if(!planQosOff()) setThreadQos(wl);
        func(0);
        return;
    }
#ifdef _OPENMP
    #pragma omp parallel num_threads(n)
    {
        if(!planQosOff()) setThreadQos(wl);
        func(omp_get_thread_num());
    }
#else
    std::vector<std::thread> th;
    for(int t = 1; t < n; t++){
        th.emplace_back([&func, t, wl](){
            if(!planQosOff()) setThreadQos(wl);
            func(t);
        });
    }
    setThreadQos(wl);   // メインスレッドも同じ QoS で参加
    func(0);
    for(auto& x : th) x.join();
#endif
}

// 重い処理用: 多試行探索・焼きなまし・翌日見積もり -> P-core 優先
template<class F>
inline void runParallel(int n, F func){
    runParallelImpl(n, func, Workload::Heavy);
}

// 軽い処理用: エンコード・検算・書類仕事 -> E-core 優先
template<class F>
inline void runParallelLight(int n, F func){
    runParallelImpl(n, func, Workload::Light);
}

#endif
