#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "rfm_common.h"
#include <unistd.h>

static NSString *const kExtShader = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"kernel void gpu_bank0_plus_thrash(\n"
"    device const ulong *mem [[buffer(0)]],\n"
"    device const ulong *offs [[buffer(1)]],\n"
"    device const ulong *thr [[buffer(2)]],\n"
"    device ulong *out [[buffer(3)]],\n"
"    device atomic_uint *done_flag [[buffer(4)]],\n"
"    constant uint &N [[buffer(5)]],\n"
"    constant uint &ITERS [[buffer(6)]],\n"
"    constant uint &THR_MASK [[buffer(7)]],\n"
"    uint tid [[thread_position_in_threadgroup]],\n"
"    uint tg [[threadgroup_position_in_grid]],\n"
"    uint tptg [[threads_per_threadgroup]]) {\n"
"    ulong acc = 0;\n"
"    if (tg == 0) {\n"
"        for (uint it = 0; it < ITERS; it++) {\n"
"            for (uint i = tid; i < N; i += tptg) {\n"
"                acc ^= mem[offs[i] >> 3];\n"
"            }\n"
"        }\n"
"        threadgroup_barrier(mem_flags::mem_threadgroup);\n"
"        if (tid == 0) atomic_store_explicit(done_flag, 1, memory_order_relaxed);\n"
"        out[tid] = acc;\n"
"    } else {\n"
"        uint idx = ((tg * 4099u + tid * 2051u) & THR_MASK);\n"
"        for (uint g = 0; g < 150000u && atomic_load_explicit(done_flag, memory_order_relaxed) == 0; g++) {\n"
"            for (uint k = 0; k < 32; k++) {\n"
"                acc ^= thr[idx];\n"
"                idx = (idx + 2064u) & THR_MASK;\n"
"            }\n"
"        }\n"
"        out[tg * tptg + tid] = acc;\n"
"    }\n"
"}\n"
"kernel void gpu_allbank_storm(\n"
"    device const ulong *buf [[buffer(0)]],\n"
"    device ulong *out [[buffer(1)]],\n"
"    constant uint &MASK [[buffer(2)]],\n"
"    constant uint &STEPS [[buffer(3)]],\n"
"    uint gid [[thread_position_in_grid]]) {\n"
"    uint idx = (gid * 2064u + (gid & 63u) * 16u) & MASK;\n"
"    ulong acc = 0;\n"
"    for (uint s = 0; s < STEPS; s++) {\n"
"        acc ^= buf[idx];\n"
"        idx = (idx + 2064u) & MASK;\n"
"    }\n"
"    out[gid & 4095u] = acc;\n"
"}\n";

static double run_gpu_hammer(id<MTLCommandQueue> q, id<MTLComputePipelineState> pso,
                             id<MTLBuffer> mbuf, id<MTLBuffer> obuf, id<MTLBuffer> tbuf,
                             id<MTLBuffer> outb, id<MTLBuffer> flagb,
                             uint32_t N, uint32_t iters, uint32_t n_tgs, uint32_t thr_mask,
                             RfmCtx *ctx, int witness_cpu, const char *label) {
    @autoreleasepool {
        *(uint32_t *)[flagb contents] = 0;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:mbuf offset:0 atIndex:0];
        [enc setBuffer:obuf offset:0 atIndex:1];
        [enc setBuffer:tbuf offset:0 atIndex:2];
        [enc setBuffer:outb offset:0 atIndex:3];
        [enc setBuffer:flagb offset:0 atIndex:4];
        [enc setBytes:&N length:sizeof(N) atIndex:5];
        [enc setBytes:&iters length:sizeof(iters) atIndex:6];
        [enc setBytes:&thr_mask length:sizeof(thr_mask) atIndex:7];
        [enc dispatchThreadgroups:MTLSizeMake(n_tgs, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];

        CFDictionaryRef s1 = ctx->amc.enabled ? amc_snap(&ctx->amc) : NULL;
        [cb commit];

        double wns[4096]; int nw = 0;
        uint64_t cw0 = rdcntvct(), cc0 = rdctr();
        if (witness_cpu) {
            while ([cb status] < MTLCommandBufferStatusCompleted && nw < 4096) {
                uint8_t *p = ctx->bank0[(nw * 7 + 13) % ctx->n_b0];
                wns[nw++] = (double)time_single_cold(p);
            }
        }
        [cb waitUntilCompleted];
        uint64_t cw1 = rdcntvct(), cc1 = rdctr();
        CFDictionaryRef s2 = ctx->amc.enabled ? amc_snap(&ctx->amc) : NULL;

        double gpu_ms = ([cb GPUEndTime] - [cb GPUStartTime]) * 1e3;
        uint64_t tot = (uint64_t)N * iters;
        double ns_act = (gpu_ms * 1e6) / (double)tot;
        printf("  %-34s | %7llu ops | gpu=%6.2f ms (%5.1f ns/op, %4.1f ACT/3.9us)",
               label, (unsigned long long)tot, gpu_ms, ns_act, 3900.0 / ns_act);
        if (s1 && s2) {
            AMCStats st = amc_diff(&ctx->amc, s1, s2);
            printf(" | RAS=%8lld (%.1f M/s)", (long long)st.dcs_ras, (double)st.dcs_ras / (gpu_ms * 1e3));
            CFRelease(s1); CFRelease(s2);
        }
        if (witness_cpu && nw >= 20) {
            double inst = (double)(cw1 - cw0) / (double)(cc1 - cc0);
            for (int i = 0; i < nw; i++) wns[i] *= inst;
            qsort(wns, (size_t)nw, sizeof(double), cmp_dbl);
            int spk = 0;
            for (int i = 0; i < nw; i++) if (wns[i] > wns[nw / 2] + 100.0) spk++;
            printf(" | CPU_B0(%d): p50=%.1f p99=%.1f max=%.1f spk=%d",
                   nw, wns[nw/2], wns[nw*99/100], wns[nw-1], spk);
        }
        printf("\n");
        return gpu_ms;
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        RfmCtx ctx; memset(&ctx, 0, sizeof(ctx));
        for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--ioreport") == 0) ctx.use_ioreport = 1;
        if (ctx.use_ioreport) amc_init(&ctx.amc);

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kExtShader options:nil error:&err];
        if (!lib) { fprintf(stderr, "Shader error: %s\n", [[err localizedDescription] UTF8String]); return 1; }
        id<MTLComputePipelineState> pso1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"gpu_bank0_plus_thrash"] error:&err];
        id<MTLComputePipelineState> pso2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"gpu_allbank_storm"] error:&err];
        id<MTLCommandQueue> q = [dev newCommandQueue];

        id<MTLBuffer> mbuf = [dev newBufferWithLength:MAIN_BUF_SZ options:MTLResourceStorageModeShared];
        size_t thr_sz = 128UL * 1024 * 1024;
        id<MTLBuffer> thr_b = [dev newBufferWithLength:thr_sz options:MTLResourceStorageModeShared];
        id<MTLBuffer> out_b = [dev newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        id<MTLBuffer> flg_b = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        ctx.buf = (uint8_t *)[mbuf contents];
        ctx.tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        uint8_t *tp = (uint8_t *)[thr_b contents];
        for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx.tbuf[i] = (uint8_t)i;
        for (size_t i = 0; i < thr_sz; i += PAGE_SZ) tp[i] = (uint8_t)(i >> 14);
        for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)((i >> 14) ^ 0xA5);

        pthread_t th = ctr_start();
        for (int w = 0; w < 10; w++) evict_all_caches(ctx.tbuf);
        ctx.ns_per_tick = ctr_calibrate(40000000ULL);
        if (run_stage0(&ctx) != 0) return 1;

        id<MTLBuffer> ob0 = [dev newBufferWithLength:(size_t)ctx.n_b0 * 8 options:MTLResourceStorageModeShared];
        id<MTLBuffer> osp = [dev newBufferWithLength:(size_t)ctx.n_spread * 8 options:MTLResourceStorageModeShared];
        uint64_t *pb0 = (uint64_t *)[ob0 contents], *psp = (uint64_t *)[osp contents];
        for (int i = 0; i < ctx.n_b0; i++) pb0[i] = (uint64_t)(ctx.bank0[i] - ctx.buf);
        for (int i = 0; i < ctx.n_spread; i++) psp[i] = (uint64_t)(ctx.spread[i] - ctx.buf);
        uint32_t tmask = (uint32_t)((thr_sz / 8) - 1);

        printf("\n=== TEST Q1: Metal GPU Sustained Bank-0 Hammer (up to 537,600 ACTs!) + Live CPU Witness ===\n");
        evict_all_caches(ctx.tbuf);
        run_gpu_hammer(q, pso1, mbuf, ob0, thr_b, out_b, flg_b, (uint32_t)ctx.n_b0, 10, 1, tmask, &ctx, 0, "Q1a B0 10x (no GPU thrash)");
        evict_all_caches(ctx.tbuf);
        run_gpu_hammer(q, pso1, mbuf, ob0, thr_b, out_b, flg_b, (uint32_t)ctx.n_b0, 10, 64, tmask, &ctx, 0, "Q1b B0 10x (+63 GPU thrash TGs)");
        evict_all_caches(ctx.tbuf);
        run_gpu_hammer(q, pso1, mbuf, ob0, thr_b, out_b, flg_b, (uint32_t)ctx.n_b0, 300, 64, tmask, &ctx, 1, "Q1c B0 300x (537k ACTs + Witness)");
        evict_all_caches(ctx.tbuf);
        run_gpu_hammer(q, pso1, mbuf, osp, thr_b, out_b, flg_b, (uint32_t)ctx.n_spread, 300, 64, tmask, &ctx, 1, "Q1d Spread 300x (Control + Wit)");

        printf("\n=== TEST Q2: 10-Core Metal GPU Full-Bandwidth 128-Bank DRAM-Row Storm (Target >50M ACTs) ===\n");
        uint32_t steps = 20000;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso2];
        [enc setBuffer:thr_b offset:0 atIndex:0];
        [enc setBuffer:out_b offset:0 atIndex:1];
        [enc setBytes:&tmask length:sizeof(tmask) atIndex:2];
        [enc setBytes:&steps length:sizeof(steps) atIndex:3];
        [enc dispatchThreads:MTLSizeMake(4096, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        CFDictionaryRef s1 = ctx.amc.enabled ? amc_snap(&ctx.amc) : NULL;
        [cb commit];
        double wns[4096]; int nw = 0;
        uint64_t w0 = rdcntvct(), c0 = rdctr();
        while ([cb status] < MTLCommandBufferStatusCompleted && nw < 4096) {
            uint8_t *p = ctx.bank0[(nw * 7 + 3) % ctx.n_b0];
            wns[nw++] = (double)time_single_cold(p);
        }
        [cb waitUntilCompleted];
        uint64_t w1 = rdcntvct(), c1 = rdctr();
        CFDictionaryRef s2 = ctx.amc.enabled ? amc_snap(&ctx.amc) : NULL;
        double ms = ([cb GPUEndTime] - [cb GPUStartTime]) * 1e3;
        double inst = (double)(w1 - w0) / (double)(c1 - c0);
        for (int i = 0; i < nw; i++) wns[i] *= inst;
        qsort(wns, (size_t)nw, sizeof(double), cmp_dbl);
        int spk = 0; for (int i = 0; i < nw; i++) if (wns[i] > wns[nw/2] + 100.0) spk++;
        printf("  GPU Storm: 4096x%u = %.1fM row loads in %.1f ms | CPU_B0(%d): p50=%.1f p99=%.1f max=%.1f spk=%d",
               steps, (4096.0 * steps) / 1e6, ms, nw, wns[nw/2], wns[nw*99/100], wns[nw-1], spk);
        if (s1 && s2) {
            AMCStats st = amc_diff(&ctx.amc, s1, s2);
            printf(" | TOTAL_DCS_RAS=%lld (%.1f M ACT/s!)", (long long)st.dcs_ras, (double)st.dcs_ras / (ms * 1e3));
            CFRelease(s1); CFRelease(s2);
        }
        printf("\n");
        ctr_stop(th);
        return 0;
    }
}
