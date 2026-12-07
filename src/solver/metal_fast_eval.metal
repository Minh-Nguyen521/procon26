// ===================================================================
// METAL FAST-EVAL KERNEL v2 (gpu-metal branch, 2026-12-07)
// Prototype: batch-replay of fastEvalSchedule on the GPU. This is the
// EVIDENCE-GATHERING step — per ledger, engine is compute-saturated,
// so GPU integration is justified ONLY if this kernel beats the CPU
// fastEval at realistic batch sizes.
//
// Mirrors fastEvalSchedule (solvers.hpp ~2636-2782) under the ARM flags:
// FARM_EVAL off, MULTI_CLAIM on, DRIVEBY OFF (CPU comparison arm runs
// DRIVEBY_OFF=1 so both sides match bit-for-bit on portions/chains).
// Per macro: d=steps(cell,dst), f=fuel(cell,dst); MEET costs d+1 steps
// and refills fuel:=F_max; GOTO costs d steps, fuel-=f, portion++ under
// multi-claim (per-agent dedup, spot cap=maxStock). Over-time or
// unreachable => whole schedule invalid.
//
// Host packs each Schedule as 8 rows (agent-major) of 96 triples
// (kind, spotIdx, cellOverride), terminated by kind==2; type/len info
// travels via terminator + the types buffer.
// ===================================================================
#include <metal_stdlib>
using namespace metal;

constant int MAX_AGENTS = 8;
constant int MAX_MACRO  = 96;
constant int FLAT_ROW   = MAX_MACRO * 3;         // 288
constant int FLAT_SZ    = MAX_AGENTS * FLAT_ROW; // 2304
constant int BB_WORDS   = 16;

kernel void fastEvalBatch(
    device const int32_t*  scheds      [[buffer(0)]],  // N * FLAT_SZ
    device const int16_t*  apSteps     [[buffer(1)]],  // 1024*1024
    device const int16_t*  apFuel      [[buffer(2)]],  // 1024*1024
    device const int32_t*  spotCell    [[buffer(3)]],  // 128
    device const int32_t*  spotChain   [[buffer(4)]],  // 128
    device const int32_t*  spotMaxStock[[buffer(5)]],  // 128
    device const int32_t*  startCell   [[buffer(6)]],  // 8
    device const int32_t*  startFuel   [[buffer(7)]],  // 8
    device const uint8_t*  types       [[buffer(8)]],  // 8 (0 patrol)
    device const uint32_t* params      [[buffer(9)]],  // [A,S,Fmax]
    device int32_t*        outPortions [[buffer(10)]], // N
    device int32_t*        outValid    [[buffer(11)]], // N
    device int32_t*        outDeficit  [[buffer(12)]], // N
    device uint64_t*       outChains   [[buffer(13)]], // N*16
    uint gid [[thread_position_in_grid]])
{
    int A    = (int)params[0];
    int S    = (int)params[1];
    int Fmax = (int)params[2];

    device const int32_t* sched = scheds + (uint64_t)gid * FLAT_SZ;

    int portions = 0;
    int deficit  = 0;
    int valid    = 1;
    uint64_t chains[BB_WORDS];
    for (int wi = 0; wi < BB_WORDS; ++wi) chains[wi] = 0;

    uint64_t seen[MAX_AGENTS][2];
    for (int a = 0; a < A; ++a) { seen[a][0] = 0; seen[a][1] = 0; }
    int claimedCnt[128];
    for (int i = 0; i < 128; ++i) claimedCnt[i] = 0;

    for (int a = 0; a < A && valid; ++a) {
        if (types[a] != 0) continue;
        int cell = startCell[a];
        int fuel = startFuel[a];
        int t    = 0;
        device const int32_t* row = sched + a * FLAT_ROW;
        for (int i = 0; i < MAX_MACRO; ++i) {
            int kind = row[i * 3 + 0];
            if (kind == 2) break;
            int spotIdx = row[i * 3 + 1];
            int cellOv  = row[i * 3 + 2];
            int dst = (kind == 1 && cellOv >= 0) ? cellOv : spotCell[spotIdx];
            int d = apSteps[(uint64_t)cell * 1024 + dst];
            if (d < 0) { valid = 0; break; }
            int f = apFuel[(uint64_t)cell * 1024 + dst];
            if (kind == 1) {
                if (t + d + 1 > S) { valid = 0; break; }
                t += d + 1;
                fuel = Fmax;
            } else {
                if (t + d > S) { valid = 0; break; }
                if (f > fuel) { valid = 0; break; }
                t += d;
                fuel -= f;
                uint64_t bit = 1ull << (spotIdx & 63);
                thread uint64_t* sw = (spotIdx < 64) ? &seen[a][0] : &seen[a][1];
                if (!(*sw & bit)) {
                    *sw |= bit;
                    if (claimedCnt[spotIdx] < spotMaxStock[spotIdx]) {
                        claimedCnt[spotIdx]++;
                        ++portions;
                        int ch = spotChain[spotIdx];
                        chains[ch >> 6] |= 1ull << (ch & 63);
                    }
                }
            }
            cell = dst;
        }
        if (valid && types[a] == 0)
            deficit += (Fmax - fuel > 0) ? (Fmax - fuel) : 0;
    }

    outPortions[gid] = portions;
    outValid[gid]    = valid;
    outDeficit[gid]  = deficit;
    device uint64_t* oc = outChains + (uint64_t)gid * BB_WORDS;
    for (int wi = 0; wi < BB_WORDS; ++wi) oc[wi] = chains[wi];
}
