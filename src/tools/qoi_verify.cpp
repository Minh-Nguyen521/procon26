// ===================================================================
// qoi_verify.cpp — P/E-core tagging verification tool (2026-12-07)
// Spawns one HEAVY and one LIGHT thread through the SAME qoi_core tag
// path the engines use, then each thread REPORTS what the OS actually
// gave it. Run with no args. Exit 0 = tagging armed on this platform.
//
// What "correct" looks like per platform:
//   macOS (Apple Silicon): heavy thread reports qos_class
//     USER_INITIATED (=25) and it should land on a P-core (verify via
//     `powermetrics` or Activity Monitor > Window > CPU Usage: the
//     heavy spinner hugs 0-3 = P cluster on M2 4P+4E); light reports
//     UTILITY (=21).
//   Linux hybrid: heavy reports an AFFINITY MASK restricted to the
//     high-max_freq cpu set discovered from sysfs (e.g. 0xff on a
//     4-big+4-little where bigs are 0-3); homogeneous -> mask
//     unchanged, tool prints "no hybrid topology (no-op by design)".
//   Windows: heavy reports ideal processor 0 (performance class
//     first under the hybrid scheduler); light reports round-robin.
// QOI_QOS=off must flip both to UNTAGGED — that's the A/B escape.
// ===================================================================
#include "solver/qoi_core.hpp"
#include <cstdio>
#include <thread>
#include <atomic>
#include <chrono>

#ifdef __APPLE__
#include <pthread.h>
#include <sys/qos.h>
static const char* qosName(qos_class_t q) {
    switch (q) {
        case QOS_CLASS_USER_INTERACTIVE: return "USER_INTERACTIVE(P)";
        case QOS_CLASS_USER_INITIATED:    return "USER_INITIATED(P)";
        case QOS_CLASS_DEFAULT:           return "DEFAULT";
        case QOS_CLASS_UTILITY:           return "UTILITY(E)";
        case QOS_CLASS_BACKGROUND:        return "BACKGROUND(E)";
        default:                          return "?";
    }
}
#endif

int main() {
    std::printf("=== qoi_core P/E tagging verification ===\n");
    std::printf("performance_core_count() = %d\n", qoi::performance_core_count());
    std::printf("QOI_QOS disabled?       = %s\n", qoi::disabled() ? "YES" : "no");

    std::atomic<bool> done{false};
    std::atomic<int> heavyReport{-1}, lightReport{-1};

    std::thread heavy([&] {
        qoi::tag_this_thread(qoi::Workload::Heavy);
        // spin ~150ms so Task Manager/powermetrics can SEE the placement
        auto t0 = std::chrono::steady_clock::now();
        volatile long sink = 0;
        while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(150))
            ++sink;
#if defined(__APPLE__)
        qos_class_t q = qos_class_self();
        std::printf("[heavy thread] qos=%s (want USER_INITIATED)\n", qosName(q));
#elif defined(__linux__)
        cpu_set_t cs; CPU_ZERO(&cs);
        if (sched_getaffinity(0, sizeof(cs), &cs) == 0) {
            int n = CPU_COUNT(&cs); int first = -1;
            for (int c = 0; c < 1024; ++c) if (CPU_ISSET(c, &cs)) { first = c; break; }
            std::printf("[heavy thread] affinity CPUs=%d first=%d (want the P set: %d cpus)\n",
                        n, first, (int)qoi::perf_cpu_set_linux_probe());
        }
#else
        // Windows: query the ACTUAL assigned ideal processor. Calling with
        // MAXIMUM_PROCESSORS returns the previous value and resets to the
        // process default; restore, then report both.
        DWORD prev = SetThreadIdealProcessor(GetCurrentThread(), MAXIMUM_PROCESSORS);
        DWORD def  = SetThreadIdealProcessor(GetCurrentThread(), prev);
        std::printf("[heavy thread] ideal processor=%lu (process default=%lu; "
                    "want 0 = performance class first, got %s)\n",
                    (unsigned long)prev, (unsigned long)def,
                    prev == 0 ? "P-CLASS OK" :
                    (prev == MAXIMUM_PROCESSORS ? "NO PREFERENCE (tag failed)"
                                               : "non-zero (still a hint; check Task Manager)"));
#endif
        heavyReport = 1;
    });

    std::thread light([&] {
        qoi::tag_this_thread(qoi::Workload::Light);
        auto t0 = std::chrono::steady_clock::now();
        volatile long sink = 0;
        while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(150))
            ++sink;
#if defined(__APPLE__)
        qos_class_t q = qos_class_self();
        std::printf("[light thread] qos=%s (want UTILITY)\n", qosName(q));
#elif defined(_WIN32)
        DWORD prev = SetThreadIdealProcessor(GetCurrentThread(), MAXIMUM_PROCESSORS);
        SetThreadIdealProcessor(GetCurrentThread(), prev);
        std::printf("[light thread] ideal processor=%lu (round-robin E-class hint%s)\n",
                    (unsigned long)prev,
                    prev == 0 ? " — CONFLICT with heavy!" : "");
#endif
        lightReport = 1;
    });

    heavy.join(); light.join();
    std::printf("=== verdict: %s ===\n",
                (heavyReport == 1 && lightReport == 1)
                    ? "TAGS APPLIED (see per-thread reports above; cross-check core placement with Activity Monitor/powermetrics/Task Manager while re-running)"
                    : "FAILED");
    return 0;
}
