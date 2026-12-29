#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "rfm_common.h"
#include <unistd.h>

static NSString *const kShaderSrc = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"kernel void burst_stream(\n"
"    device const ulong *mem [[buffer(0)]],\n"
"    device const ulong *offs [[buffer(1)]],\n"
"    device ulong *out [[buffer(2)]],\n"
"    constant uint &N [[buffer(3)]],\n"
"    constant uint &ITERS [[buffer(4)]],\n"
"    uint tid [[thread_position_in_grid]],\n"
"    uint tpg [[threads_per_grid]]) {\n"
"    ulong acc = 0;\n"
"    for (uint it = 0; it < ITERS; it++) {\n"
"        for (uint i = tid; i < N; i += tpg) {\n"
"            acc ^= mem[offs[i] >> 3];\n"
"        }\n"
"    }\n"
"    out[tid] = acc;\n"
"}\n";

static double dispatch_gpu(id<MTLCommandQueue> q, id<MTLComputePipelineState> pso,
                           id<MTLBuffer> mem, id<MTLBuffer> offs, id<MTLBuffer> outb,
                           uint32_t N, uint32_t iters, uint32_t nthreads) {
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:mem offset:0 atIndex:0];
        [enc setBuffer:offs offset:0 atIndex:1];
        [enc setBuffer:outb offset:0 atIndex:2];
        [enc setBytes:&N length:sizeof(N) atIndex:3];
        [enc setBytes:&iters length:sizeof(iters) atIndex:4];
        [enc dispatchThreads:MTLSizeMake(nthreads, 1, 1)
             threadsPerThreadgroup:MTLSizeMake(nthreads < 32 ? nthreads : 32, 1, 1)];
        [enc endEncoding];
        uint64_t t0 = rdcntvct();
        [cb commit];
        [cb waitUntilCompleted];
        uint64_t t1 = rdcntvct();
        double gpu_us = ([cb GPUEndTime] - [cb GPUStartTime]) * 1e6;
        return gpu_us > 0.1 ? gpu_us : (double)(t1 - t0) / 1000.0;
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        RfmCtx ctx; memset(&ctx, 0, sizeof(ctx));
        for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--ioreport") == 0) ctx.use_ioreport = 1;
        if (ctx.use_ioreport) amc_init(&ctx.amc);

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("[GPU RFM] ERROR: MTLCreateSystemDefaultDevice returned nil\n"); return 1; }
        printf("[GPU RFM] Metal Device: %s | UnifiedMem=%d\n",
               [[dev name] UTF8String], (int)[dev hasUnifiedMemory]);

        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kShaderSrc options:nil error:&err];
        if (!lib) { printf("[GPU RFM] Shader compile error: %s\n", [[err localizedDescription] UTF8String]); return 1; }
        id<MTLFunction> fn = [lib newFunctionWithName:@"burst_stream"];
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        id<MTLCommandQueue> q = [dev newCommandQueue];

        // Allocate 1.0 GB shared unified Metal buffer (zero-copy CPU <-> GPU!)
        id<MTLBuffer> mbuf = [dev newBufferWithLength:MAIN_BUF_SZ options:MTLResourceStorageModeShared];
        if (!mbuf) { printf("[GPU RFM] Failed to alloc 1GB MTLBuffer\n"); return 1; }
        ctx.buf  = (uint8_t *)[mbuf contents];
        ctx.tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx.tbuf[i] = (uint8_t)(i >> 14);
        for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)((i >> 14) ^ 0xA5);

        pthread_t th = ctr_start();
        for (int w = 0; w < 15; w++) evict_all_caches(ctx.tbuf);
        ctx.ns_per_tick = ctr_calibrate(40000000ULL);
        if (run_stage0(&ctx) != 0) { printf("[GPU RFM] Stage 0 failed\n"); return 1; }
        fflush(stdout);

        id<MTLBuffer> ob0 = [dev newBufferWithLength:(size_t)ctx.n_b0 * sizeof(uint64_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> osp = [dev newBufferWithLength:(size_t)ctx.n_spread * sizeof(uint64_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outb = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        uint64_t *p_b0 = (uint64_t *)[ob0 contents], *p_sp = (uint64_t *)[osp contents];
        for (int i = 0; i < ctx.n_b0; i++) p_b0[i] = (uint64_t)(ctx.bank0[i] - ctx.buf);
        for (int i = 0; i < ctx.n_spread; i++) p_sp[i] = (uint64_t)(ctx.spread[i] - ctx.buf);

        // Warmup GPU pipeline
        dispatch_gpu(q, pso, mbuf, osp, outb, 64, 1, 32);

        // K1: GPU Cold Burst-Length Sweep (Bank0 vs Spread, N=128..1792, 64 GPU threads!)
        ctr_pause();
        printf("\n================ TEST K1: Metal GPU Cold Burst Sweep (Bank0 vs Spread, 64 GPU threads) ================\n");
        printf("  %5s | %9s %8s %8s | %9s %8s\n", "N", "B0_gpu_us", "ns/ACT", "dT/dN", "SP_gpu_us", "ns/ld");
        const int Ns[] = {128, 256, 512, 768, 1024, 1280, 1536, 1792};
        double prev_b = 0.0;
        for (int ni = 0; ni < 8; ni++) {
            int N = Ns[ni] <= ctx.n_b0 ? Ns[ni] : ctx.n_b0;
            double tb[9], ts[9];
            for (int r = 0; r < 9; r++) {
                evict_all_caches(ctx.tbuf);
                tb[r] = dispatch_gpu(q, pso, mbuf, ob0, outb, (uint32_t)N, 1, 64);
                evict_all_caches(ctx.tbuf);
                ts[r] = dispatch_gpu(q, pso, mbuf, osp, outb, (uint32_t)N, 1, 64);
            }
            qsort(tb, 9, sizeof(double), cmp_dbl); qsort(ts, 9, sizeof(double), cmp_dbl);
            double b50 = tb[4], s50 = ts[4];
            double dtdn = (ni > 0) ? (b50 - prev_b) * 1000.0 / (N - Ns[ni-1]) : (b50 * 1000.0 / N);
            printf("  %5d | %9.2f %8.2f %8.2f | %9.2f %8.2f\n",
                   N, b50, b50 * 1000.0 / N, dtdn, s50, s50 * 1000.0 / N);
            prev_b = b50;
        }

        // K2: Test whether GPU caches 4 rows or hits DRAM (check IOReport GFX DCS RD & GPU time!)
        printf("\n================ TEST K2: GPU Repeated 4-Row & 1792-Row Bank0 Bombardment ================\n");
        struct { const char *lbl; id<MTLBuffer> ob; uint32_t N; uint32_t it; } k2s[3] = {
            {"GPU 4-Row Bank0 x2000",    ob0,    4, 2000},
            {"GPU 1792-Row Bank0 x50",   ob0, 1792,   50},
            {"GPU 1792-Row Spread x50",  osp, 1792,   50},
        };
        for (int k = 0; k < 3; k++) {
            evict_all_caches(ctx.tbuf);
            CFDictionaryRef s1 = ctx.amc.enabled ? amc_snap(&ctx.amc) : NULL;
            double gu = dispatch_gpu(q, pso, mbuf, k2s[k].ob, outb, k2s[k].N, k2s[k].it, 64);
            CFDictionaryRef s2 = ctx.amc.enabled ? amc_snap(&ctx.amc) : NULL;
            printf("  %-26s: GPU_T=%8.2f us (%.2f ns/access)", k2s[k].lbl, gu, gu * 1000.0 / (k2s[k].N * k2s[k].it));
            if (s1 && s2) {
                AMCStats st = amc_diff(&ctx.amc, s1, s2); CFRelease(s1); CFRelease(s2);
                printf(" | RAS=%lld CAS=%lld", st.dcs_ras, st.dcs_cas);
            }
            printf("\n");
        }

        // K3: Cross-Component CPU Probe while GPU continuously bombards Bank0 (Not-so-Refreshing setup!)
        ctr_resume();
        printf("\n================ TEST K3: Cross-Component CPU Probe During GPU Bank0 Bombardment ================\n");
        const int NP = 200, ROUNDS = 15;
        uint8_t **targets[2] = { ctx.same_bg, ctx.diff_dcs };
        int tlens[2] = { ctx.n_samebg, ctx.n_diffdcs };
        const char *tnames[2] = { "SameBG_OtherBank", "DiffDCS_Bank" };
        for (int ti = 0; ti < 2; ti++) {
            if (tlens[ti] < 100) continue;
            int np = tlens[ti] < NP ? tlens[ti] : NP;
            printf("  [Target = %s (%d probes x %d rounds)]\n", tnames[ti], np, ROUNDS);
            const char *cnames[3] = { "GPU_Idle", "GPU_Spread_x80", "GPU_Bank0_x80" };
            double p50_idle = 0.0;
            for (int cond = 0; cond < 3; cond++) {
                double *ls = malloc((size_t)ROUNDS * np * sizeof(double));
                uint64_t tk[NP];
                for (int r = 0; r < ROUNDS; r++) {
                    evict_all_caches(ctx.tbuf);
                    warm_tlb(targets[ti], np);
                    id<MTLCommandBuffer> cb = nil;
                    if (cond > 0) {
                        cb = [q commandBuffer];
                        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                        [enc setComputePipelineState:pso];
                        [enc setBuffer:mbuf offset:0 atIndex:0];
                        [enc setBuffer:(cond == 1 ? osp : ob0) offset:0 atIndex:1];
                        [enc setBuffer:outb offset:0 atIndex:2];
                        uint32_t N = (uint32_t)ctx.n_b0, IT = 80;
                        [enc setBytes:&N length:4 atIndex:3];
                        [enc setBytes:&IT length:4 atIndex:4];
                        [enc dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                        [enc endEncoding];
                        [cb commit];
                        spin_ns(30000); // let GPU ramp into full bombardment
                    }
                    uint64_t v0 = rdcntvct(), c0 = rdctr();
                    for (int i = 0; i < np; i++) tk[i] = time_single_cold(targets[ti][i]);
                    uint64_t v1 = rdcntvct(), c1 = rdctr();
                    double ins = (double)(v1 - v0) / (double)(c1 - c0);
                    for (int i = 0; i < np; i++) ls[r * np + i] = tk[i] * ins;
                    if (cb) [cb waitUntilCompleted];
                }
                size_t tot = (size_t)ROUNDS * np;
                qsort(ls, tot, sizeof(double), cmp_dbl);
                if (cond == 0) p50_idle = ls[tot / 2];
                int s80 = 0, s150 = 0;
                for (size_t k = 0; k < tot; k++) {
                    if (ls[k] > p50_idle + 80.0) s80++;
                    if (ls[k] > p50_idle + 150.0) s150++;
                }
                printf("    %-16s | p50=%5.1f p90=%5.1f p99=%5.1f max=%6.1f | s80/1k=%6.2f s150/1k=%6.2f\n",
                       cnames[cond], ls[tot/2], ls[tot*9/10], ls[tot*99/100], ls[tot-1],
                       1000.0 * s80 / tot, 1000.0 * s150 / tot);
                free(ls);
            }
        }

        ctr_stop(th);
        munmap(ctx.tbuf, TBUF_SZ);
    }
    return 0;
}
