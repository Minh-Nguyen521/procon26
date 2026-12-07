// ===================================================================
// qoi_core.hpp — QoS / P-E core steering helpers (2026-12-07)
// Single header used by BOTH engines (ours: solvers.hpp/rest_main.cpp;
// opponent client: proton37-main/Parallel.h mirrors this design).
//
// Workload classes:
//   HEAVY — compute-bound solver loops (SA trials, beam lanes, K-restarts,
//           multi-trial planning). These ARE the compute product; they
//           must land on PERFORMANCE cores. Measured on M2 (4P+4E):
//           untagged CLPC mixes cores and best-of-K variance explodes
//           (K=8: 426/382/350); USER_INITIATED pins trials to P-cores.
//   LIGHT — I/O-pace bookkeeping (poll loops, result polling, HTTP waits,
//           telemetry writes). UTILITY lets the scheduler use E-cores,
//           saving P-cores for the solver product.
//
// Platform implementations:
//   macOS  pthread_set_qos_class_self_np
//           HEAVY -> QOS_CLASS_USER_INITIATED (P-cores on Apple Silicon)
//           LIGHT -> QOS_CLASS_UTILITY        (E-cores when idle-pressure)
//   Linux   sched_setaffinity on the first performance CPUs when the
//           hybrid topology is exposed via sysfs (cpu/cpuN/cpufreq
//           scaling_max_freq sorting: highest freq = P-cores). If no
//           sysfs topology (homogeneous CPU), no-op.
//   Windows SetThreadIdealProcessor hint: hybrid CPUs expose P-cores
//           first (performance class); LIGHT round-robins the rest.
//
// Everything degrades to a no-op. Thread-tag ONCE at worker start.
// Env QOI_QOS=off disables tagging globally (A/B / debugging).
// ===================================================================
#pragma once
#include <cstdlib>
#include <cstring>
#if defined(__APPLE__)
#  include <pthread.h>
#  include <sys/qos.h>
#  include <sys/sysctl.h>
#  include <unistd.h>
#elif defined(__linux__)
#  include <sched.h>
#  include <unistd.h>
#  include <fcntl.h>
#  include <cstdio>
#  include <vector>
#  include <algorithm>
#elif defined(_WIN32)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#endif

namespace qoi {

enum class Workload { Heavy, Light };

inline bool disabled() {
    static const bool off = [] {
        const char* e = getenv("QOI_QOS");
        return e && strcmp(e, "off") == 0;
    }();
    return off;
}

#if defined(__APPLE__)

inline void tag_this_thread(Workload wl) {
    if (disabled()) return;
    if (wl == Workload::Heavy)
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    else
        pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
}

inline int performance_core_count() {
    int pc = 0; size_t sz = sizeof(pc);
    if (sysctlbyname("hw.perflevel0.physicalcpu", &pc, &sz, nullptr, 0) != 0
        || pc <= 0) {
        // fallback: assume half the cores are performance-class
        long hc = sysconf(_SC_NPROCESSORS_ONLN);
        pc = (int)(hc > 1 ? hc / 2 : hc);
    }
    return pc;
}

#elif defined(__linux__)

// Discover the performance-core set from sysfs cpufreq max frequencies
// (heterogeneous ARM/x86 hybrids expose differing max_freq per core;
// homogeneous CPUs yield a single value for all -> all cores qualify).
inline const std::vector<int>& perf_cpu_set() {
    static const std::vector<int> set = [] {
        std::vector<std::pair<long long,int>> freqs;  // (maxfreq, cpu)
        for (int cpu = 0; cpu < 512; ++cpu) {
            char path[128];
            snprintf(path, sizeof path,
                     "/sys/devices/system/cpu/cpu%d/cpufreq/"
                     "cpuinfo_max_freq", cpu);
            FILE* f = fopen(path, "r");
            if (!f) break;
            long long fr = 0;
            if (fscanf(f, "%lld", &fr) == 1 && fr > 0)
                freqs.push_back({fr, cpu});
            fclose(f);
        }
        std::vector<int> out;
        if (freqs.empty()) return out;   // no topology -> caller no-ops
        long long best = 0;
        for (auto& [fr, c] : freqs) best = std::max(best, fr);
        // treat cores within 20% of the top max_freq as performance cores
        for (auto& [fr, c] : freqs)
            if (fr * 100 >= best * 80) out.push_back(c);
        return out;
    }();
    return set;
}

inline void tag_this_thread(Workload wl) {
    if (disabled()) return;
    const auto& perf = perf_cpu_set();
    if (perf.empty()) return;           // homogeneous/single-cluster: no-op
    if (wl == Workload::Heavy) {
        cpu_set_t cs; CPU_ZERO(&cs);
        for (int c : perf) CPU_SET(c, &cs);
        sched_setaffinity(0, sizeof(cs), &cs);
    }
    // LIGHT: leave the default mask alone — the scheduler naturally
    // spreads idle work; restricting affinity would HURT E-core usage
    // on cgroup-managed containers. (Containers without CAP_SYS_NICE:
    // sched_setaffinity still succeeds for NARROWING to a subset the
    // thread already runs within; failure degrades to a no-op below.)
}

inline int performance_core_count() {
    const auto& perf = perf_cpu_set();
    return perf.empty() ? (int)sysconf(_SC_NPROCESSORS_ONLN)
                        : (int)perf.size();
}

// verification helper (qoi_verify.cpp): expose the discovered P-set size
inline int perf_cpu_set_linux_probe() { return (int)perf_cpu_set().size(); }

#elif defined(_WIN32)

inline void tag_this_thread(Workload wl) {
    if (disabled()) return;
    if (wl == Workload::Heavy) {
        // Hybrid Windows (Alder Lake+): performance cores are enumerated
        // first in the default processor group; ideal-processor is a
        // HINT (safe on homogeneous CPUs — scheduler still balances).
        SetThreadIdealProcessor(GetCurrentThread(), 0);
    } else {
        static volatile LONG lightCtr = 1;
        SYSTEM_INFO si; GetSystemInfo(&si);
        LONG n = (LONG)si.dwNumberOfProcessors;
        SetThreadIdealProcessor(GetCurrentThread(),
                                 (InterlockedIncrement(&lightCtr)) % n);
    }
}

inline int performance_core_count() {
    // Windows doesn't expose hybrid topology publicly (GetSystemCpuInfo
    // is not for user mode); assume half, mirroring the mac fallback.
    SYSTEM_INFO si; GetSystemInfo(&si);
    return (int)si.dwNumberOfProcessors / 2;
}

#else

inline void tag_this_thread(Workload) {}
inline int performance_core_count() { return 1; }

#endif

}  // namespace qoi
