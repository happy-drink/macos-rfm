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

static uint64_t burst_wr(uint8_t **addrs, int n, uint64_t val) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdcntvct();
    for (int i = 0; i + 8 <= n; i += 8) {
        *(volatile uint64_t *)addrs[i+0] = val; *(volatile uint64_t *)addrs[i+1] = val;
        *(volatile uint64_t *)addrs[i+2] = val; *(volatile uint64_t *)addrs[i+3] = val;
        *(volatile uint64_t *)addrs[i+4] = val; *(volatile uint64_t *)addrs[i+5] = val;
        *(volatile uint64_t *)addrs[i+6] = val; *(volatile uint64_t *)addrs[i+7] = val;
    }
    asm volatile("dsb sy\n\tisb" ::: "memory");
    return rdcntvct() - a;
}

static void cool_f6(uint8_t *tbuf) {
    ctr_pause(); usleep(50000); ctr_resume();
    for (int w = 0; w < 6; w++) evict_all_caches(tbuf);
}

// Discriminate Postponed-REFpb vs Deferred-RFMpb: sweep N from 0..2048 with SHUFFLED probes!
static void test_d1_sweep_n(LongCtx *ctx) {
    const int Ns[] = {0, 8, 16, 32, 48, 64, 96, 128, 192, 256, 512, 1024, 2048};
    const int nN = (int)(sizeof(Ns) / sizeof(Ns[0]));
    const int N_PROBE = 200, REPS = 40;
    uint8_t *probes[N_PROBE];
    uint64_t tk[N_PROBE], ts[N_PROBE];
    double *all_l = malloc((size_t)REPS * N_PROBE * sizeof(double));
    double *all_t = malloc((size_t)REPS * N_PROBE * sizeof(double));
    double *sr    = malloc((size_t)REPS * N_PROBE * sizeof(double));

    printf("\n================ D1: Fine N-Sweep of Post-Burst 0..5us Spike (40 reps x 200 shuffled probes) ================\n");
    printf("  %5s | %6s | %5s | %7s %7s %7s | %7s | %s\n",
           "N_B0", "dur_us", "p50", "0-1us", "1-5us", "5-30us", "tot/rep", "idx[0..7] >+80ns");

    uint64_t rng = 0x123456789abcdef0ULL;
    for (int ni = 0; ni < nN; ni++) {
        if ((ni % 3) == 0) cool_f6(ctx->tbuf);
        int N = Ns[ni];
        double dur_sum = 0.0;
        for (int r = 0; r < REPS; r++) {
            // Pick 200 shuffled probe pages from top of bank0 (disjoint from 0..2047)
            for (int i = 0; i < N_PROBE; i++) probes[i] = ctx->bank0[ctx->n_b0 - 400 + i];
            for (int i = N_PROBE - 1; i > 0; i--) {
                rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                int j = (int)(rng % (uint64_t)(i + 1));
                uint8_t *t = probes[i]; probes[i] = probes[j]; probes[j] = t;
            }
            evict_all_caches(ctx->tbuf);
            warm_tlb(probes, N_PROBE); warm_ptrs(probes, N_PROBE);
            if (N > 0) {
                warm_tlb(ctx->bank0, N < 1500 ? N : 1500);
                dur_sum += (double)burst_rd(ctx->bank0, N);
            }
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
                all_l[r * N_PROBE + i] = tk[i] * ins;
                all_t[r * N_PROBE + i] = ts[i] * ins / 1000.0;
            }
        }
        size_t tot = (size_t)REPS * N_PROBE;
        memcpy(sr, all_l, tot * sizeof(double));
        qsort(sr, tot, sizeof(double), cmp_dbl);
        double p50 = sr[tot / 2];
        int b01 = 0, b15 = 0, b530 = 0, tot_s = 0;
        int ih[8] = {0};
        for (int r = 0; r < REPS; r++) {
            for (int i = 0; i < N_PROBE; i++) {
                double ex = all_l[r * N_PROBE + i] - p50;
                double t  = all_t[r * N_PROBE + i];
                if (ex > 80.0) {
                    tot_s++;
                    if (i < 8) ih[i]++;
                    if (t < 1.0) b01++; else if (t < 5.0) b15++; else b530++;
                }
            }
        }
        printf("  %5d | %6.1f | %5.1f | %3d(%2d%%) %3d(%2d%%) %4d | %7.2f | %d %d %d %d %d %d %d %d\n",
               N, (dur_sum / REPS) / 1000.0, p50,
               b01, b01 * 100 / REPS, b15, b15 * 100 / REPS, b530, (double)tot_s / REPS,
               ih[0], ih[1], ih[2], ih[3], ih[4], ih[5], ih[6], ih[7]);
    }
    free(all_l); free(all_t); free(sr);
}

// D2: Gap Sweep after B0(2048) (if postponed REFpb, disappears by gap=500ns..2us!)
static void test_d2_gap(LongCtx *ctx) {
    const uint64_t gaps[] = {0, 200, 500, 1000, 2000, 5000, 10000};
    const int nG = 7, N_PROBE = 200, REPS = 30;
    uint8_t **probes = ctx->bank0 + (ctx->n_b0 - 400);
    uint64_t tk[N_PROBE], ts[N_PROBE];
    double *all_l = malloc((size_t)REPS * N_PROBE * sizeof(double));
    double *all_t = malloc((size_t)REPS * N_PROBE * sizeof(double));
    double *sr    = malloc((size_t)REPS * N_PROBE * sizeof(double));

    printf("\n================ D2: Post-Burst Idle-Gap Sweep after Bank0(2048) (30 reps) ================\n");
    printf("  %7s | %5s | %7s %7s %7s | %7s | idx[0..5] >+80ns\n",
           "Gap_ns", "p50", "0-1us", "1-5us", "5-30us", "tot/rep");
    for (int gi = 0; gi < nG; gi++) {
        if ((gi % 2) == 0) cool_f6(ctx->tbuf);
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf);
            warm_tlb(probes, N_PROBE); warm_tlb(ctx->bank0, 1500);
            (void)burst_rd(ctx->bank0, 2048);
            if (gaps[gi] > 0) spin_ns(gaps[gi]);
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
                all_l[r * N_PROBE + i] = tk[i] * ins;
                all_t[r * N_PROBE + i] = ts[i] * ins / 1000.0;
            }
        }
        size_t tot = (size_t)REPS * N_PROBE;
        memcpy(sr, all_l, tot * sizeof(double));
        qsort(sr, tot, sizeof(double), cmp_dbl);
        double p50 = sr[tot / 2];
        int b01 = 0, b15 = 0, b530 = 0, tot_s = 0, ih[6] = {0};
        for (int r = 0; r < REPS; r++) {
            for (int i = 0; i < N_PROBE; i++) {
                double ex = all_l[r * N_PROBE + i] - p50;
                double t  = all_t[r * N_PROBE + i];
                if (ex > 80.0) {
                    tot_s++;
                    if (i < 6) ih[i]++;
                    if (t < 1.0) b01++; else if (t < 5.0) b15++; else b530++;
                }
            }
        }
        printf("  %7llu | %5.1f | %3d(%2d%%) %3d(%2d%%) %4d | %7.2f | %d %d %d %d %d %d\n",
               (unsigned long long)gaps[gi], p50, b01, b01*100/REPS, b15, b15*100/REPS,
               b530, (double)tot_s/REPS, ih[0], ih[1], ih[2], ih[3], ih[4], ih[5]);
    }
    free(all_l); free(all_t); free(sr);
}

// D3: Check B3 Write anomaly at N=5120 with double-evict drain before WR!
static void test_d3_wr_drain(LongCtx *ctx) {
    ctr_pause();
    const int REPS = 10, N = 5120;
    double wr_1ev[REPS], wr_2ev[REPS], rd_2ev[REPS];
    printf("\n================ D3: Bank0(5120) Write Drain Check ================\n");
    for (int r = 0; r < REPS; r++) {
        evict_all_caches(ctx->tbuf); warm_tlb(ctx->bank0, 1500);
        wr_1ev[r] = (double)burst_wr(ctx->bank0, N, (uint64_t)(r + 1));

        evict_all_caches(ctx->tbuf); usleep(5000); evict_all_caches(ctx->tbuf);
        warm_tlb(ctx->bank0, 1500);
        wr_2ev[r] = (double)burst_wr(ctx->bank0, N, (uint64_t)(r + 99));

        evict_all_caches(ctx->tbuf); usleep(5000); evict_all_caches(ctx->tbuf);
        warm_tlb(ctx->bank0, 1500);
        rd_2ev[r] = (double)burst_rd(ctx->bank0, N);
    }
    qsort(wr_1ev, REPS, sizeof(double), cmp_dbl);
    qsort(wr_2ev, REPS, sizeof(double), cmp_dbl);
    qsort(rd_2ev, REPS, sizeof(double), cmp_dbl);
    printf("  WR (1-evict): %.2f us (%.2f ns/A) | WR (drained 2-evict): %.2f us (%.2f ns/A) | RD (drained): %.2f us (%.2f ns/A)\n",
           wr_1ev[REPS/2]/1000.0, wr_1ev[REPS/2]/N, wr_2ev[REPS/2]/1000.0, wr_2ev[REPS/2]/N,
           rd_2ev[REPS/2]/1000.0, rd_2ev[REPS/2]/N);
    ctr_resume();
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
    test_d1_sweep_n(ctx); fflush(stdout);
    test_d2_gap(ctx); fflush(stdout);
    test_d3_wr_drain(ctx); fflush(stdout);
    ctr_stop(th);
    munmap(ctx->buf, LONG_BUF_SZ); munmap(ctx->tbuf, TBUF_SZ); free(ctx);
    return 0;
}
