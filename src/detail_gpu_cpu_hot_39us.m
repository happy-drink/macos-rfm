#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "rfm_common.h"
#include <unistd.h>

static NSString *const kHeatShader = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"kernel void gpu_burn(device float4 *buf [[buffer(0)]], constant uint &N [[buffer(1)]],\n"
"                     constant uint &ITERS [[buffer(2)]], uint gid [[thread_position_in_grid]]) {\n"
"    uint idx = gid & (N - 1);\n"
"    float4 v = buf[idx];\n"
"    for (uint i = 0; i < ITERS; i++) {\n"
"        v = fma(v, float4(1.0001f, 0.9999f, 1.0002f, 0.9998f), float4(0.0001f));\n"
"        idx = (idx + 257u) & (N - 1);\n"
"        v += buf[idx] * 0.0001f;\n"
"    }\n"
"    buf[gid & (N - 1)] = v;\n"
"}\n";

static _Atomic int g_burn_stop = 0;
static void *cpu_burner(void *arg) {
    int id = *(int *)arg;
    pthread_set_qos_class_self_np(id < 4 ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_UTILITY, 0);
    volatile double x = 1.00001 + id * 0.01, y = 0.99997;
    while (!atomic_load_explicit(&g_burn_stop, memory_order_relaxed)) {
        for (int i = 0; i < 4096; i++) { x = x * 1.0000001 + y; y = y * 0.9999999 + 1e-7; }
    }
    g_sink += (uint64_t)(x + y);
    return NULL;
}

static double measure_refpb_us(RfmCtx *ctx, int *peak_hits, int *tot_dts) {
    const int NS = 512, TRS = 8;
    int bins[48] = {0}; // 0.25us bins up to 12us
    int tot = 0;
    for (int tr = 0; tr < TRS; tr++) {
        evict_all_caches(ctx->tbuf); warm_tlb(ctx->bank0, NS);
        uint64_t v0 = rdcntvct(), c0 = rdctr();
        uint64_t lt[512], ts[512];
        for (int i = 0; i < NS; i++) {
            ts[i] = rdctr() - c0;
            lt[i] = time_single_cold(ctx->bank0[i]);
        }
        uint64_t v1 = rdcntvct(), c1 = rdctr();
        double ins = (double)(v1 - v0) / (double)(c1 - c0);
        uint64_t sr[512]; memcpy(sr, lt, sizeof(lt));
        qsort(sr, NS, sizeof(uint64_t), cmp_u64);
        double p50 = (double)sr[NS / 2] * ins;
        double prev_t = -1.0;
        for (int i = 0; i < NS; i++) {
            double ns = (double)lt[i] * ins;
            if (ns > p50 + 95.0) {
                double t_us = (double)ts[i] * ins / 1000.0;
                if (prev_t >= 0.0) {
                    double dt = t_us - prev_t;
                    int b = (int)(dt / 0.25);
                    if (b >= 12 && b < 48) { bins[b]++; tot++; } // 3.0..12.0 us
                }
                prev_t = t_us;
            }
        }
    }
    int best_b = 12;
    for (int b = 12; b < 48; b++) if (bins[b] > bins[best_b]) best_b = b;
    int near = bins[best_b] + (best_b > 12 ? bins[best_b-1] : 0) + (best_b < 47 ? bins[best_b+1] : 0);
    *peak_hits = near; *tot_dts = tot;
    return (best_b + 0.5) * 0.25;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        RfmCtx ctx; memset(&ctx, 0, sizeof(ctx));
        for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--ioreport") == 0) ctx.use_ioreport = 1;
        if (ctx.use_ioreport) amc_init(&ctx.amc);

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kHeatShader options:nil error:&err];
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"gpu_burn"] error:&err];
        id<MTLCommandQueue> q = [dev newCommandQueue];
        uint32_t N_vec = 1U << 21; // 32 MB float4
        id<MTLBuffer> gbuf = [dev newBufferWithLength:(size_t)N_vec * 16 options:MTLResourceStorageModeShared];

        ctx.buf  = mmap(NULL, MAIN_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        ctx.tbuf = mmap(NULL, TBUF_SZ,     PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx.tbuf[i] = (uint8_t)i;
        for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)((i >> 14) ^ 0x5A);

        pthread_t th = ctr_start();
        for (int w = 0; w < 10; w++) evict_all_caches(ctx.tbuf);
        ctx.ns_per_tick = ctr_calibrate(40000000ULL);
        if (run_stage0(&ctx) != 0) return 1;

        int hits = 0, tot = 0;
        double base_us = measure_refpb_us(&ctx, &hits, &tot);
        printf("\n=== TEST T: Dual 10-Core GPU + 8-Core CPU Thermal Stress -> Probe 3.90us MR4 Plateau ===\n");
        printf("  t= 0s (baseline): REFpb peak = %.2f us (%d/%d hits in +-0.25us)\n", base_us, hits, tot);

        // Heat for 40s in 5 stages of 8s each (simultaneous 10-core GPU + 8-core CPU burn!)
        for (int st = 1; st <= 5; st++) {
            ctr_pause();
            atomic_store(&g_burn_stop, 0);
            pthread_t bths[8]; int ids[8];
            for (int t = 0; t < 8; t++) { ids[t] = t; pthread_create(&bths[t], NULL, cpu_burner, &ids[t]); }
            uint64_t h0 = rdcntvct();
            uint32_t iters = 4000;
            while (rdcntvct() - h0 < 8000000000ULL) {
                @autoreleasepool {
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                    [enc setComputePipelineState:pso];
                    [enc setBuffer:gbuf offset:0 atIndex:0];
                    [enc setBytes:&N_vec length:sizeof(N_vec) atIndex:1];
                    [enc setBytes:&iters length:sizeof(iters) atIndex:2];
                    [enc dispatchThreads:MTLSizeMake(16384, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                }
            }
            atomic_store(&g_burn_stop, 1);
            for (int t = 0; t < 8; t++) pthread_join(bths[t], NULL);
            ctr_resume();
            double ref_us = measure_refpb_us(&ctx, &hits, &tot);
            printf("  t=%2ds (GPU+CPU hot): REFpb peak = %.2f us (%d/%d hits in +-0.25us)\n", st * 8, ref_us, hits, tot);
            fflush(stdout);
        }

        // Immediately run peak-temperature Bank0 vs Spread burst sweep (N=64..1792) + Octiles!
        ctr_pause();
        printf("\n=== Peak-Temperature Bank0 Burst Sweep (N=64..1792) ===\n");
        const int Ns[] = {64, 128, 256, 512, 1024, 1536, 1792};
        for (int ni = 0; ni < 7; ni++) {
            int N = Ns[ni] <= ctx.n_b0 ? Ns[ni] : ctx.n_b0;
            uint64_t bts[9];
            for (int r = 0; r < 9; r++) {
                evict_all_caches(ctx.tbuf); warm_tlb(ctx.bank0, N); warm_ptrs(ctx.bank0, N);
                uint64_t a = rdcntvct(), acc = 0;
                for (int i = 0; i < N; i += 8)
                    acc ^= *(volatile uint64_t *)ctx.bank0[i+0] ^ *(volatile uint64_t *)ctx.bank0[i+1]
                         ^ *(volatile uint64_t *)ctx.bank0[i+2] ^ *(volatile uint64_t *)ctx.bank0[i+3]
                         ^ *(volatile uint64_t *)ctx.bank0[i+4] ^ *(volatile uint64_t *)ctx.bank0[i+5]
                         ^ *(volatile uint64_t *)ctx.bank0[i+6] ^ *(volatile uint64_t *)ctx.bank0[i+7];
                g_sink += load_dep_barrier(acc);
                bts[r] = rdcntvct() - a;
            }
            qsort(bts, 9, sizeof(uint64_t), cmp_u64);
            printf("  HOT Bank0 N=%4d: T_p50=%7.2f us | %5.2f ns/ACT (%5.1f ACT/3.9us)\n",
                   N, bts[4] / 1000.0, (double)bts[4] / N, 3900.0 / ((double)bts[4] / N));
        }
        ctr_stop(th);
        return 0;
    }
}
