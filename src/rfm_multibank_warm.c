#include "rfm_common.h"
#include <unistd.h>

#define LONG_BUF_SZ     (2048UL * 1024 * 1024)
#define LONG_NPAGES     (LONG_BUF_SZ / PAGE_SZ)
#define LONG_TARGET_B0  6144

typedef struct {
    uint8_t *buf;
    uint8_t *tbuf;
    double ns_per_tick;
    uint8_t *bank0[LONG_TARGET_B0];
    int n_b0;
    uint8_t *spread[LONG_TARGET_B0];
    int n_spread;
} LongCtx;

int collect_long_pools(LongCtx *ctx);

static uint64_t burst_rd(uint8_t **addrs, int n) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdcntvct(), acc = 0;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        acc ^= *(volatile uint64_t *)addrs[i+0] ^ *(volatile uint64_t *)addrs[i+1]
             ^ *(volatile uint64_t *)addrs[i+2] ^ *(volatile uint64_t *)addrs[i+3]
             ^ *(volatile uint64_t *)addrs[i+4] ^ *(volatile uint64_t *)addrs[i+5]
             ^ *(volatile uint64_t *)addrs[i+6] ^ *(volatile uint64_t *)addrs[i+7];
    }
    for (; i < n; i++) acc ^= *(volatile uint64_t *)addrs[i];
    g_sink += load_dep_barrier(acc);
    return rdcntvct() - a;
}

// Measure current REFpb period via 15 trials x 500 serialized Bank0 loads
static void measure_refpb_period(LongCtx *ctx, const char *tag) {
    const int N = 500, TR = 15;
    uint8_t **pr = ctx->bank0 + 1000;
    uint64_t tk[N], ts[N];
    double *al = malloc((size_t)TR * N * sizeof(double));
    double *at = malloc((size_t)TR * N * sizeof(double));
    double *sr = malloc((size_t)TR * N * sizeof(double));
    for (int tr = 0; tr < TR; tr++) {
        evict_all_caches(ctx->tbuf); warm_tlb(pr, N);
        uint64_t v0 = rdcntvct(), c0 = rdctr();
        for (int i = 0; i < N; i++) {
            uint64_t a = rdctr();
            volatile uint64_t *p = (volatile uint64_t *)pr[i];
            uint64_t v = *p, dep = v;
            asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
            uint64_t b = rdctr();
            g_sink += v; tk[i] = b - a; ts[i] = a - c0;
        }
        uint64_t v1 = rdcntvct(), c1 = rdctr();
        double ins = (double)(v1 - v0) / (double)(c1 - c0);
        for (int i = 0; i < N; i++) {
            al[tr * N + i] = tk[i] * ins;
            at[tr * N + i] = ts[i] * ins / 1000.0;
        }
    }
    size_t tot = (size_t)TR * N;
    memcpy(sr, al, tot * sizeof(double));
    qsort(sr, tot, sizeof(double), cmp_dbl);
    double p50 = sr[tot / 2];
    int hist[45] = {0}; // 0..11us in 0.25us bins
    int nint = 0;
    for (int tr = 0; tr < TR; tr++) {
        double pt = -1.0;
        for (int i = 0; i < N; i++) {
            if (al[tr * N + i] > p50 + 90.0) {
                if (pt >= 0.0) {
                    double dt = at[tr * N + i] - pt;
                    int b = (int)(dt / 0.25);
                    if (b >= 0 && b < 44) hist[b]++; else if (b >= 44) hist[44]++;
                    nint++;
                }
                pt = at[tr * N + i];
            }
        }
    }
    printf("[%s] p50=%.1f p99=%.1f max=%.1f ns | REFpb dt peaks (0.25us bins, n=%d):",
           tag, p50, sr[tot*99/100], sr[tot-1], nint);
    for (int b = 0; b < 44; b++)
        if (hist[b] >= 3) printf(" %.2f-%.2fus:%d", b*0.25, (b+1)*0.25, hist[b]);
    printf(" >=11us:%d\n", hist[44]);
    free(al); free(at); free(sr);
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    LongCtx *ctx = calloc(1, sizeof(LongCtx));
    ctx->tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx->buf  = mmap(NULL, LONG_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx->tbuf[i] = (uint8_t)(i >> 14);
    for (size_t i = 0; i < LONG_BUF_SZ; i += PAGE_SZ) ctx->buf[i] = (uint8_t)((i >> 14) ^ 0xA5);

    pthread_t th = ctr_start();
    for (int w = 0; w < 15; w++) evict_all_caches(ctx->tbuf);
    ctx->ns_per_tick = ctr_calibrate(40000000ULL);
    if (collect_long_pools(ctx) != 0) return 1;
    fflush(stdout);

    // 1. Measure baseline REFpb period before warming
    measure_refpb_period(ctx, "REFpb-PreWarm");

    // 2. Test Ultra-High-Rate All-Channel Burst (N = 1024..16384 cold Spread loads!)
    // Checks if channel-level / DCS-level ACT rate triggers RFMab!
    const int MAX_SP = 16384;
    uint8_t **big_sp = malloc((size_t)MAX_SP * sizeof(uint8_t *));
    for (int i = 0; i < MAX_SP; i++) {
        size_t pg = ((size_t)i * 49999 + 13) % (LONG_NPAGES - 2000);
        big_sp[i] = ctx->buf + pg * PAGE_SZ + ((size_t)(i & 15) * 0x400);
    }
    ctr_pause();
    printf("\n================ TEST G1: High-Rate Multi-Bank All-DCS Burst (N=1024..16384) ================\n");
    printf("  %6s | %8s %7s %7s | %10s\n", "N_All", "T_p50us", "ns/ld", "dT/dN", "ACT/DCS/3.9");
    double prev_t = 0.0; int prev_n = 0;
    const int SNs[] = {1024, 2048, 4096, 6144, 8192, 10240, 12288, 14336, 16384};
    for (int si = 0; si < 9; si++) {
        int N = SNs[si];
        double ts[10];
        for (int r = 0; r < 10; r++) {
            evict_all_caches(ctx->tbuf);
            ts[r] = (double)burst_rd(big_sp, N);
        }
        qsort(ts, 10, sizeof(double), cmp_dbl);
        double p50 = ts[5];
        double dtdn = (si > 0) ? (p50 - prev_t) / (N - prev_n) : (p50 / N);
        double per_dcs = ((double)N / 8.0) * 3900.0 / p50;
        printf("  %6d | %8.2f %7.2f %7.2f | %10.1f\n", N, p50/1000.0, p50/N, dtdn, per_dcs);
        prev_t = p50; prev_n = N;
    }

    // 3. Sustained 8-second DRAM bandwidth warm-up -> re-check REFpb period & Bank0 Q1..Q4 slopes!
    printf("\n================ TEST G2: 8-Second DRAM Thermal Warmup -> REFpb & Bank0 Slope Check ================\n");
    uint64_t tw0 = rdcntvct();
    int w_iters = 0;
    while (rdcntvct() - tw0 < 8000000000ULL) {
        evict_all_caches(ctx->tbuf);
        (void)burst_rd(ctx->bank0, 6144);
        w_iters++;
    }
    printf("  Completed %d warmup cycles in 8.0s.\n", w_iters);
    ctr_resume();
    measure_refpb_period(ctx, "REFpb-PostWarm");

    ctr_pause();
    const int BNs[] = {256, 1536, 3072, 4608, 6144};
    double bp[5];
    for (int bi = 0; bi < 5; bi++) {
        int N = BNs[bi];
        double ts[12];
        for (int r = 0; r < 12; r++) {
            evict_all_caches(ctx->tbuf); warm_tlb(ctx->bank0, N < 1800 ? N : 1800);
            ts[r] = (double)burst_rd(ctx->bank0, N);
        }
        qsort(ts, 12, sizeof(double), cmp_dbl);
        bp[bi] = ts[6];
        printf("  PostWarm Bank0 N=%4d: T_p50=%7.2f us (%.2f ns/ACT)\n", N, bp[bi]/1000.0, bp[bi]/N);
    }
    printf("  [PostWarm Quarter Slopes] Q1=%.2f | Q2=%.2f | Q3=%.2f | Q4=%.2f ns/ACT\n",
           (bp[1]-bp[0])/1280.0, (bp[2]-bp[1])/1536.0, (bp[3]-bp[2])/1536.0, (bp[4]-bp[3])/1536.0);

    free(big_sp);
    ctr_stop(th);
    munmap(ctx->buf, LONG_BUF_SZ); munmap(ctx->tbuf, TBUF_SZ); free(ctx);
    return 0;
}
