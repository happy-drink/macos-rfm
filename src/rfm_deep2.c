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

static uint64_t burst_read_vct(uint8_t **addrs, int n) {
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

static uint64_t burst_write_vct(uint8_t **addrs, int n, uint64_t val) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdcntvct();
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        *(volatile uint64_t *)addrs[i+0] = val; *(volatile uint64_t *)addrs[i+1] = val;
        *(volatile uint64_t *)addrs[i+2] = val; *(volatile uint64_t *)addrs[i+3] = val;
        *(volatile uint64_t *)addrs[i+4] = val; *(volatile uint64_t *)addrs[i+5] = val;
        *(volatile uint64_t *)addrs[i+6] = val; *(volatile uint64_t *)addrs[i+7] = val;
    }
    for (; i < n; i++) *(volatile uint64_t *)addrs[i] = val;
    asm volatile("dsb sy\n\tisb" ::: "memory");
    return rdcntvct() - a;
}

static void cool_f6(uint8_t *tbuf) {
    ctr_pause(); usleep(80000); ctr_resume();
    for (int w = 0; w < 6; w++) evict_all_caches(tbuf);
}

// B1: Ultra-Long Continuous Burst (N = 256 .. 6144, ~400us = ~41 REFpb / ~102 tREFI)
static void test_b1_ultralong(LongCtx *ctx) {
    const int Ns[] = {256, 512, 1024, 1536, 2048, 2560, 3072, 3584, 4096, 4608, 5120, 5632, 6144};
    const int nN = (int)(sizeof(Ns) / sizeof(Ns[0]));
    const int REPS = 12;
    double b_p50[16], s_p50[16];
    ctr_pause();

    printf("\n================ TEST B1: Ultra-Long Continuous Bank0 Burst (N=256..6144, ~400us) ================\n");
    printf("  %5s | %8s %7s %7s %7s | %8s %7s | %8s\n",
           "N", "B0_p50us", "ns/ACT", "dT/dN", "ACT/9.7", "SP_p50us", "SP_ns", "Net_dT/dN");
    for (int ni = 0; ni < nN; ni++) {
        if (ni > 0 && (ni % 4) == 0) { usleep(40000); for (int w = 0; w < 5; w++) evict_all_caches(ctx->tbuf); }
        int N = Ns[ni] <= ctx->n_b0 ? Ns[ni] : ctx->n_b0;
        double tb[REPS], ts[REPS];
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf);
            warm_tlb(ctx->bank0, N < 1800 ? N : 1800); warm_ptrs(ctx->bank0, N);
            tb[r] = (double)burst_read_vct(ctx->bank0, N);
            evict_all_caches(ctx->tbuf);
            warm_tlb(ctx->spread, N < 1800 ? N : 1800); warm_ptrs(ctx->spread, N);
            ts[r] = (double)burst_read_vct(ctx->spread, N);
        }
        qsort(tb, REPS, sizeof(double), cmp_dbl);
        qsort(ts, REPS, sizeof(double), cmp_dbl);
        b_p50[ni] = tb[REPS / 2]; s_p50[ni] = ts[REPS / 2];
        double dtdn = (ni > 0) ? (b_p50[ni] - b_p50[ni-1]) / (N - Ns[ni-1]) : (b_p50[ni] / N);
        double net_dtdn = (ni > 0) ? ((b_p50[ni] - s_p50[ni]) - (b_p50[ni-1] - s_p50[ni-1])) / (N - Ns[ni-1]) : ((b_p50[ni] - s_p50[ni]) / N);
        printf("  %5d | %8.2f %7.2f %7.2f %7.1f | %8.2f %7.2f | %8.2f\n",
               N, b_p50[ni]/1000.0, b_p50[ni]/N, dtdn, (double)N*9750.0/b_p50[ni],
               s_p50[ni]/1000.0, s_p50[ni]/N, net_dtdn);
    }
    double q1 = (b_p50[3] - b_p50[0]) / (1536.0 - 256.0);
    double q2 = (b_p50[6] - b_p50[3]) / (3072.0 - 1536.0);
    double q3 = (b_p50[9] - b_p50[6]) / (4608.0 - 3072.0);
    double q4 = (b_p50[12] - b_p50[9]) / (6144.0 - 4608.0);
    printf("  [Quarter Slopes ns/ACT] Q1(256..1536)=%.2f | Q2(1536..3072)=%.2f | Q3(3072..4608)=%.2f | Q4(4608..6144)=%.2f\n",
           q1, q2, q3, q4);
    ctr_resume();
}

// B2: Post-Burst Immediate Probe (catches deferred / idle-queued / extended-REFpb RFM!)
static void test_b2_postburst(LongCtx *ctx) {
    const int N_PROBE = 300, REPS = 20;
    const int burst_lens[5] = {0, 512, 2048, 5632, -5632}; // negative = Spread control
    const char *names[5] = {"Idle(N=0)", "Bank0(512)", "Bank0(2048)", "Bank0(5632)", "Spread(5632)"};
    uint8_t **probes = ctx->bank0 + (ctx->n_b0 - N_PROBE);
    double *all_l = malloc((size_t)REPS * N_PROBE * sizeof(double));
    double *p0_l  = malloc((size_t)REPS * sizeof(double));
    uint64_t tk[N_PROBE], ts[N_PROBE];

    printf("\n================ TEST B2: Post-Burst Immediate 300-Probe Deferred-RFM Detector ================\n");
    printf("  %-14s | %6s %6s | %6s %6s %6s %6s | %5s %5s %5s | %6s\n",
           "Pre-Burst", "P0_p50", "P0_max", "p50", "p99", "p99.5", "max",
           "s80", "s130", "s200", "mid_dt");

    for (int ci = 0; ci < 5; ci++) {
        cool_f6(ctx->tbuf);
        int bl = burst_lens[ci];
        int mid_dt_cnt = 0;
        double *raw_l = malloc((size_t)REPS * N_PROBE * sizeof(double));
        double *raw_t = malloc((size_t)REPS * N_PROBE * sizeof(double));
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf);
            warm_tlb(probes, N_PROBE); warm_ptrs(probes, N_PROBE);
            if (bl > 0) {
                warm_tlb(ctx->bank0, bl < 1500 ? bl : 1500);
                (void)burst_read_vct(ctx->bank0, bl);
            } else if (bl < 0) {
                int sl = -bl;
                warm_tlb(ctx->spread, sl < 1500 ? sl : 1500);
                (void)burst_read_vct(ctx->spread, sl);
            }
            // ZERO-GAP immediate serialized probes on fresh Bank0 pages!
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int i = 0; i < N_PROBE; i++) {
                uint64_t a = rdctr();
                volatile uint64_t *p = (volatile uint64_t *)probes[i];
                uint64_t v = *p, dep = v;
                asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
                uint64_t b = rdctr();
                g_sink += v;
                tk[i] = b - a; ts[i] = a - c0;
            }
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double ins = (double)(v1 - v0) / (double)(c1 - c0);
            for (int i = 0; i < N_PROBE; i++) {
                double ns = tk[i] * ins;
                all_l[r * N_PROBE + i] = ns;
                raw_l[r * N_PROBE + i] = ns;
                raw_t[r * N_PROBE + i] = ts[i] * ins / 1000.0;
            }
            p0_l[r] = raw_l[r * N_PROBE];
        }
        size_t tot = (size_t)REPS * N_PROBE;
        qsort(all_l, tot, sizeof(double), cmp_dbl);
        qsort(p0_l, REPS, sizeof(double), cmp_dbl);
        double p50 = all_l[tot / 2];
        int s80 = 0, s130 = 0, s200 = 0;
        for (size_t k = 0; k < tot; k++) {
            if (all_l[k] > p50 + 80.0) s80++;
            if (all_l[k] > p50 + 130.0) s130++;
            if (all_l[k] > p50 + 200.0) s200++;
        }
        // Count inter-spike intervals strictly between 0.5us and 8.5us (extra stalls between 9.75us REFpb!)
        for (int r = 0; r < REPS; r++) {
            double pt = -1.0;
            for (int i = 0; i < N_PROBE; i++) {
                if (raw_l[r * N_PROBE + i] > p50 + 90.0) {
                    if (pt >= 0.0) {
                        double dt = raw_t[r * N_PROBE + i] - pt;
                        if (dt > 0.5 && dt < 8.5) mid_dt_cnt++;
                    }
                    pt = raw_t[r * N_PROBE + i];
                }
            }
        }
        printf("  %-14s | %6.1f %6.1f | %6.1f %6.1f %6.1f %6.1f | %5d %5d %5d | %6d\n",
               names[ci], p0_l[REPS/2], p0_l[REPS-1], p50, all_l[tot*99/100],
               all_l[tot*995/1000], all_l[tot-1], s80, s130, s200, mid_dt_cnt);
        free(raw_l); free(raw_t);
    }
    free(all_l); free(p0_l);
}

// B3: Write (STR / RFO) vs Read Bank0 Burst
static void test_b3_writes(LongCtx *ctx) {
    const int Ns[] = {512, 1024, 2048, 3072, 4096};
    const int nN = 5, REPS = 12;
    ctr_pause();
    printf("\n================ TEST B3: Write (STR / RFO) vs Read Bank0 Burst ================\n");
    printf("  %5s | %9s %8s | %9s %8s | %8s\n", "N", "RD_p50us", "RD_ns/A", "WR_p50us", "WR_ns/A", "WR-RD");
    for (int ni = 0; ni < nN; ni++) {
        int N = Ns[ni];
        double tr[REPS], tw[REPS];
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf); warm_tlb(ctx->bank0, N < 1800 ? N : 1800);
            tr[r] = (double)burst_read_vct(ctx->bank0, N);
            evict_all_caches(ctx->tbuf); warm_tlb(ctx->bank0, N < 1800 ? N : 1800);
            tw[r] = (double)burst_write_vct(ctx->bank0, N, (uint64_t)(r ^ 0x55AA));
        }
        qsort(tr, REPS, sizeof(double), cmp_dbl);
        qsort(tw, REPS, sizeof(double), cmp_dbl);
        printf("  %5d | %9.2f %8.2f | %9.2f %8.2f | %+8.2f\n",
               N, tr[REPS/2]/1000.0, tr[REPS/2]/N, tw[REPS/2]/1000.0, tw[REPS/2]/N,
               (tw[REPS/2] - tr[REPS/2]) / N);
    }
    ctr_resume();
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    LongCtx *ctx = calloc(1, sizeof(LongCtx));
    ctx->tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx->buf  = mmap(NULL, LONG_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (ctx->tbuf == MAP_FAILED || ctx->buf == MAP_FAILED) { perror("mmap"); return 1; }
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx->tbuf[i] = (uint8_t)(i >> 14);
    for (size_t i = 0; i < LONG_BUF_SZ; i += PAGE_SZ) ctx->buf[i] = (uint8_t)((i >> 14) ^ 0xA5);

    pthread_t th = ctr_start();
    for (int w = 0; w < 15; w++) evict_all_caches(ctx->tbuf);
    double init_ns = ctr_calibrate(40000000ULL);
    ctx->ns_per_tick = init_ns;
    printf("[DEEP2 INIT] 2.0 GB ready | cal=%.4f ns/tick (%.1f MHz)\n", init_ns, 1000.0 / init_ns);
    if (collect_long_pools(ctx) != 0) { fprintf(stderr, "Collect failed\n"); return 1; }
    fflush(stdout);
    test_b1_ultralong(ctx); fflush(stdout);
    test_b2_postburst(ctx); fflush(stdout);
    test_b3_writes(ctx); fflush(stdout);
    double post_ns = ctr_calibrate(40000000ULL);
    printf("\n[DEEP2 DONE] Post cal=%.4f ns/tick (%.1f MHz), drift=%.2f%%\n",
           post_ns, 1000.0 / post_ns, fabs(post_ns - init_ns) / init_ns * 100.0);
    ctr_stop(th);
    munmap(ctx->buf, LONG_BUF_SZ); munmap(ctx->tbuf, TBUF_SZ); free(ctx);
    return 0;
}
