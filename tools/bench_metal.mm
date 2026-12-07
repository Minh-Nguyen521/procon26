// ===================================================================
// bench_metal.cmm — GPU-vs-CPU fastEval prototype benchmark
// (gpu-metal branch). Packs N random schedules, runs CPU
// RoleAssigner::fastEvalSchedule (DRIVEBY_OFF=1 arm) and the Metal
// kernel, compares results bit-for-bit and reports throughput.
// Build: xcrun -sdk macosx metal -c ../src/solver/metal_fast_eval.metal
//        -o metal_fast_eval.air && metallib it, link this file.
// ===================================================================
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>
#include <chrono>
#include <span>

#define MAIN_SOLVER_ONLY 1
#include "solver/solvers.hpp"
using namespace hexudon;

static constexpr int FLAT_ROW = hexudon::MAX_MACRO * 3;
static constexpr int FLAT_SZ = hexudon::MAX_AGENTS * FLAT_ROW;

struct Ctx {
    GameMap map;
    RuleVariant rules;
    Config cfg;
    DayInfo day;
    std::array<AgentState, MAX_AGENTS> start{};
    std::array<AgentType, MAX_AGENTS> types{};
};

static void packSchedule(const Schedule& s, int32_t* flat) {
    memset(flat, 0, FLAT_SZ * 4);
    for (int a = 0; a < s.A; ++a) {
        int32_t* row = flat + a * FLAT_ROW;
        int n = s.len[a];
        for (int i = 0; i < n && i < MAX_MACRO; ++i) {
            row[i*3+0] = (int)s.macro[a][i].kind;
            row[i*3+1] = s.macro[a][i].spot;
            row[i*3+2] = s.macro[a][i].cell;
        }
        if (n < MAX_MACRO) row[n*3+0] = 2;  // terminator
    }
}

int main(int argc, char** argv) {
    int N = argc > 1 ? atoi(argv[1]) : 4096;   // batch size
    int NSPOTS = 32;
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("no metal device\n"); return 1; }
        NSError* err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithFile:@"metal_fast_eval.metallib" error:&err];
        if (!lib) { printf("lib err: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLFunction> fn = [lib newFunctionWithName:@"fastEvalBatch"];
        id<MTLComputePipelineState> ps = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!ps) { printf("ps err\n"); return 1; }
        printf("device: %s\n", dev.name.UTF8String);

        // v1: synthetic deterministic map matching live params
        Ctx ctx;
        ctx.cfg.F_max = 96;
        ctx.day.steps = 84;
        ctx.map.N = 1024; ctx.map.W = 32;
        ctx.map.terrain.assign(1024, Terrain::PLAIN);
        ctx.map.numChains = 32;
        ctx.map.spots.clear();
        std::mt19937 rng(1234);
        for (int i = 0; i < NSPOTS; ++i) {
            Spot s;
            s.cell = (int)(rng() % 1024);
            s.chain = i;
            s.maxStock = 5;
            ctx.map.spots.push_back(s);
        }
        for (int a = 0; a < 5; ++a) {
            ctx.start[a].cell = ctx.map.spots[a % NSPOTS].cell;
            ctx.start[a].fuel = 96;
            ctx.start[a].type = (a == 4) ? AgentType::REFUEL : AgentType::PATROL;
            ctx.types[a] = ctx.start[a].type;
        }
        HexGrid grid(ctx.map, ctx.rules.layout);
        DayInfo clearDay; clearDay.roadState.assign(1024, RoadState::CLEAR);
        std::vector<int> dests;
        for (auto& s : ctx.map.spots) dests.push_back(s.cell);
        ApspTables ap; ap.computeDestinations(grid, clearDay, dests);

        RoleAssigner<CoreSimulator> ra(ctx.map, grid, ctx.rules, ctx.cfg, ap);
        std::span<const AgentState> startSpan(ctx.start.begin(), 5);
        EnergyWeights w; w.wChain = 40000; w.wDailyChain = 2000; w.wUdon = 5000;

        // patch kernel-visible rows: APSP only knows spot dests; that's fine
        // (random walks only goto spots). ap.N set by computeDestinations.

        // ---- build N random valid-ish schedules via greedy noise ----
        std::vector<Schedule> scheds(N);
        std::vector<std::array<int32_t, FLAT_SZ>> flat((size_t)N);
        for (int i = 0; i < N; ++i) {
            scheds[i].clear(5);
            // random walk picks per agent
            std::uniform_int_distribution<int> pd(0, NSPOTS-1);
            for (int a = 0; a < 4; ++a) {
                int len = 6 + (int)(rng() % 10);
                for (int k = 0; k < len && k < MAX_MACRO; ++k)
                    scheds[i].macro[a][k] = {MacroKind::GOTO_SPOT, pd(rng), -1};
                scheds[i].len[a] = len;
            }
            scheds[i].len[4] = 0;
            packSchedule(scheds[i], flat[i].data());
        }

        // ---- CPU reference timing (DRIVEBY_OFF arm for kernel parity)----
        setenv("DRIVEBY_OFF", "1", 1);
        std::vector<int> cpuPortions(N), cpuValid(N);
        auto t0 = std::chrono::high_resolution_clock::now();
        for (int i = 0; i < N; ++i) {
            auto fe = ra.fastEvalSchedule(ctx.day, startSpan, scheds[i], ctx.types, w);
            cpuPortions[i] = fe.portions; cpuValid[i] = fe.valid ? 1 : 0;
        }
        auto t1 = std::chrono::high_resolution_clock::now();
        double cpuMs = std::chrono::duration<double,std::milli>(t1-t0).count();

        // ---- GPU upload + dispatch ----
        MTLSize bufSz = (MTLSize){(NSUInteger)(FLAT_SZ*4*(size_t)N), 1, 1};
        id<MTLBuffer> bSched = [dev newBufferWithBytes:flat[0].data()
                               length:bufSz.width options:MTLResourceStorageModeShared];
        id<MTLBuffer> bSteps = [dev newBufferWithBytes:ap.min_steps.data()
                                length:1024*1024*2 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bFuel = [dev newBufferWithBytes:ap.min_fuel.data()
                              length:1024*1024*2 options:MTLResourceStorageModeShared];
        int32_t spotCellA[128]={0}, spotChainA[128]={0}, spotStockA[128]={0};
        int32_t startCellA[8]={0}, startFuelA[8]={0};
        uint8_t typesA[8]={0};
        for (int i = 0; i < NSPOTS; ++i) {
            spotCellA[i]=ctx.map.spots[i].cell;
            spotChainA[i]=ctx.map.spots[i].chain;
            spotStockA[i]=ctx.map.spots[i].maxStock;
        }
        for (int a = 0; a < 5; ++a) {
            startCellA[a]=ctx.start[a].cell;
            startFuelA[a]=ctx.start[a].fuel;
            typesA[a]=(uint8_t)ctx.types[a];
        }
        uint32_t paramsA[3] = {5u, (uint32_t)ctx.day.steps, (uint32_t)ctx.cfg.F_max};
        id<MTLBuffer> bSpotCell=[dev newBufferWithBytes:spotCellA length:128*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bSpotChain=[dev newBufferWithBytes:spotChainA length:128*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bSpotStock=[dev newBufferWithBytes:spotStockA length:128*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bStartCell=[dev newBufferWithBytes:startCellA length:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bStartFuel=[dev newBufferWithBytes:startFuelA length:32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bTypes=[dev newBufferWithBytes:typesA length:8 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bParams=[dev newBufferWithBytes:paramsA length:12 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOutP=[dev newBufferWithLength:N*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOutV=[dev newBufferWithLength:N*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOutD=[dev newBufferWithLength:N*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOutC=[dev newBufferWithLength:(size_t)N*16*8 options:MTLResourceStorageModeShared];

        id<MTLCommandQueue> q = [dev newCommandQueue];
        auto t2 = std::chrono::high_resolution_clock::now();
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:ps];
        [enc setBuffer:bSched offset:0 atIndex:0];
        [enc setBuffer:bSteps offset:0 atIndex:1];
        [enc setBuffer:bFuel offset:0 atIndex:2];
        [enc setBuffer:bSpotCell offset:0 atIndex:3];
        [enc setBuffer:bSpotChain offset:0 atIndex:4];
        [enc setBuffer:bSpotStock offset:0 atIndex:5];
        [enc setBuffer:bStartCell offset:0 atIndex:6];
        [enc setBuffer:bStartFuel offset:0 atIndex:7];
        [enc setBuffer:bTypes offset:0 atIndex:8];
        [enc setBuffer:bParams offset:0 atIndex:9];
        [enc setBuffer:bOutP offset:0 atIndex:10];
        [enc setBuffer:bOutV offset:0 atIndex:11];
        [enc setBuffer:bOutD offset:0 atIndex:12];
        [enc setBuffer:bOutC offset:0 atIndex:13];
        MTLSize threadsPerGroup = (MTLSize){64,1,1};
        MTLSize gridSize = (MTLSize){(NSUInteger)((N+63)/64*64),1,1};
        [enc dispatchThreads:gridSize threadsPerThreadgroup:threadsPerGroup];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        auto t3 = std::chrono::high_resolution_clock::now();
        double gpuMs = std::chrono::duration<double,std::milli>(t3-t2).count();

        int32_t* gp = (int32_t*)bOutP.contents;
        int32_t* gv = (int32_t*)bOutV.contents;
        int mismP=0, mismV=0;
        for (int i = 0; i < N; ++i) {
            if (gp[i] != cpuPortions[i]) ++mismP;
            if (gv[i] != cpuValid[i]) ++mismV;
        }
        printf("N=%d cpu=%.1fms gpu=%.1fms speedup=%.2fx  mismatches portions=%d valid=%d\n",
               N, cpuMs, gpuMs, cpuMs/gpuMs, mismP, mismV);
        (void)bOutD; (void)bOutC;
    }
    return 0;
}
