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

static uint64_t burst_rd_paced(uint8_t **addrs, int n, uint64_t spin_per_16) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdcntvct(), acc = 0;
    for (int i = 0; i + 16 <= n; i += 16) {
        for (int j = 0; j < 16; j += 8) {
            acc ^= *(volatile uint64_t *)addrs[i+j+0] ^ *(volatile uint64_t *)addrs[i+j+1]
                 ^ *(volatile uint64_t *)addrs[i+j+2] ^ *(volatile uint64_t *)addrs[i+j+3]
                 ^ *(volatile uint64_t *)addrs[i+j+4] ^ *(volatile uint64_t *)addrs[i+j+5]
                 ^ *(volatile uint64_t *)addrs[i+j+6] ^ *(volatile uint64_t *)addrs[i+j+7];
        }
        acc = load_dep_barrier(acc);
        if (spin_per_16 > 0) spin_ns(spin_per_16);
    }
    g_sink += acc;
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
    ctr_pause(); usleep(60000); ctr_resume();
    for (int w = 0; w < 6; w++) evict_all_caches(tbuf);
}

// Zoom-in on B2 with 6 interleaved conditions (same duration, same TLB, Bank0 vs DiffBank probe!)
static void run_b2_zoom(LongCtx *ctx) {
    const int N_PROBE = 300, REPS = 25, NCOND = 6;
    const char *cnames[6] = {
        "0:Idle->B0", "1:SpreadEq->B0", "2:B0(1024)->B0",
        "3:B0(3072)->B0", "4:B0(5632)->B0", "5:B0(5632)->Diff"
    };
    uint8_t **probes_b0   = ctx->bank0  + (ctx->n_b0 - N_PROBE);
    uint8_t **probes_diff = ctx->spread + (ctx->n_spread - N_PROBE);

    double *raw_l = calloc((size_t)NCOND * REPS * N_PROBE, sizeof(double));
    double *raw_t = calloc((size_t)NCOND * REPS * N_PROBE, sizeof(double));
    double dur_sum[6] = {0};
    uint64_t tk[N_PROBE], ts[N_PROBE];

    // Interleaved rounds: all 6 conditions in each round to eliminate thermal/time drift!
    for (int r = 0; r < REPS; r++) {
        if ((r % 4) == 0) cool_f6(ctx->tbuf);
        for (int c = 0; c < NCOND; c++) {
            uint8_t **pr = (c == 5) ? probes_diff : probes_b0;
            evict_all_caches(ctx->tbuf);
            warm_tlb(pr, N_PROBE); warm_ptrs(pr, N_PROBE);
            uint64_t bd = 0;
            if (c == 1) {
                warm_tlb(ctx->spread, 1500);
                bd = burst_rd_paced(ctx->spread, 5632, 850); // ~365us matching B0(5632)!
            } else if (c == 2) {
                warm_tlb(ctx->bank0, 1024); bd = burst_rd(ctx->bank0, 1024);
            } else if (c == 3) {
                warm_tlb(ctx->bank0, 1500); bd = burst_rd(ctx->bank0, 3072);
            } else if (c == 4 || c == 5) {
                warm_tlb(ctx->bank0, 1500); bd = burst_rd(ctx->bank0, 5632);
            }
            dur_sum[c] += (double)bd;

            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int i = 0; i < N_PROBE; i++) {
                uint64_t a = rdctr();
                volatile uint64_t *p = (volatile uint64_t *)pr[i];
                uint64_t v = *p, dep = v;
                asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
                uint64_t b = rdctr();
                g_sink += v;
                tk[i] = b - a; ts[i] = a - c0;
            }
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double ins = (double)(v1 - v0) / (double)(c1 - c0);
            size_t base = ((size_t)c * REPS + r) * N_PROBE;
            for (int i = 0; i < N_PROBE; i++) {
                raw_l[base + i] = tk[i] * ins;
                raw_t[base + i] = ts[i] * ins / 1000.0;
            }
        }
    }

    printf("\n================ B2 ZOOM: Interleaved Controlled Deferred-RFM Test (25 reps x 300 probes) ================\n");
    printf("  %-16s | %6s | %6s %6s %6s %6s | %4s %4s %4s | %5s | %s\n",
           "Condition", "pre_us", "p50", "p99", "p99.5", "max",
           "s80", "s130", "s200", "midDt", "TimeBins(0-5/5-15/15-30/30+us >+90ns)");

    double *tmp = malloc((size_t)REPS * N_PROBE * sizeof(double));
    for (int c = 0; c < NCOND; c++) {
        size_t tot = (size_t)REPS * N_PROBE;
        double *cl = raw_l + (size_t)c * tot;
        double *ct = raw_t + (size_t)c * tot;
        memcpy(tmp, cl, tot * sizeof(double));
        qsort(tmp, tot, sizeof(double), cmp_dbl);
        double p50 = tmp[tot / 2];
        int s80 = 0, s130 = 0, s200 = 0, mid_dt = 0;
        int tbin[4] = {0, 0, 0, 0};
        int abin[6] = {0}; // +80..120, 120..160, 160..200, 200..260, 260..350, >350
        for (int r = 0; r < REPS; r++) {
            double pt = -1.0;
            for (int i = 0; i < N_PROBE; i++) {
                double ex = cl[r * N_PROBE + i] - p50;
                double t  = ct[r * N_PROBE + i];
                if (ex > 80.0) s80++;
                if (ex > 130.0) s130++;
                if (ex > 200.0) s200++;
                if (ex > 80.0) {
                    if (ex < 120) abin[0]++; else if (ex < 160) abin[1]++;
                    else if (ex < 200) abin[2]++; else if (ex < 260) abin[3]++;
                    else if (ex < 350) abin[4]++; else abin[5]++;
                }
                if (ex > 90.0) {
                    if (t < 5.0) tbin[0]++; else if (t < 15.0) tbin[1]++;
                    else if (t < 30.0) tbin[2]++; else tbin[3]++;
                    if (pt >= 0.0) {
                        double dt = t - pt;
                        if (dt > 0.5 && dt < 8.5) mid_dt++;
                    }
                    pt = t;
                }
            }
        }
        printf("  %-16s | %6.1f | %6.1f %6.1f %6.1f %6.1f | %4d %4d %4d | %5d | %3d / %3d / %3d / %3d\n",
               cnames[c], (dur_sum[c] / REPS) / 1000.0, p50, tmp[tot*99/100], tmp[tot*995/1000], tmp[tot-1],
               s80, s130, s200, mid_dt, tbin[0], tbin[1], tbin[2], tbin[3]);
        printf("    Amp hist (+80..120 / 120..160 / 160..200 / 200..260 / 260..350 / >350ns): %d / %d / %d / %d / %d / %d\n",
               abin[0], abin[1], abin[2], abin[3], abin[4], abin[5]);
        if (c == 1 || c == 4 || c == 5) {
            printf("    First 15 spikes (>+90ns) for %s:\n", cnames[c]);
            int prn = 0;
            for (int r = 0; r < REPS && prn < 15; r++) {
                double pt = -1.0;
                for (int i = 0; i < N_PROBE && prn < 15; i++) {
                    double l = cl[r * N_PROBE + i], t = ct[r * N_PROBE + i];
                    if (l - p50 > 90.0) {
                        printf("      r=%2d idx=%3d t=%5.2fus lat=%5.1fns (+%5.1f) dt=%5.2fus\n",
                               r, i, t, l, l - p50, pt >= 0 ? t - pt : 0.0);
                        pt = t; prn++;
                    }
                }
            }
        }
    }
    free(tmp); free(raw_l); free(raw_t);
}

// Controlled B3 check: interleaved RD vs WR on Bank0 vs Spread with cool-downs
static void run_b3_controlled(LongCtx *ctx) {
    const int Ns[] = {1024, 2048, 3072, 4096, 5120};
    const int REPS = 12;
    ctr_pause();
    printf("\n================ B3 CONTROLLED: Interleaved Bank0 vs Spread RD/WR (with F6 cool-down) ================\n");
    printf("  %5s | %8s %7s | %8s %7s | %8s %7s | %8s %7s\n",
           "N", "B0_RDus", "ns/A", "B0_WRus", "ns/A", "SP_RDus", "ns/A", "SP_WRus", "ns/A");
    for (int ni = 0; ni < 5; ni++) {
        usleep(60000); for (int w = 0; w < 6; w++) evict_all_caches(ctx->tbuf);
        int N = Ns[ni];
        double br[REPS], bw[REPS], sr[REPS], sw[REPS];
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf); warm_tlb(ctx->bank0, N < 1800 ? N : 1800);
            br[r] = (double)burst_rd(ctx->bank0, N);
            evict_all_caches(ctx->tbuf); warm_tlb(ctx->bank0, N < 1800 ? N : 1800);
            bw[r] = (double)burst_wr(ctx->bank0, N, (uint64_t)(r ^ 0x55AA));
            evict_all_caches(ctx->tbuf); warm_tlb(ctx->spread, N < 1800 ? N : 1800);
            sr[r] = (double)burst_rd(ctx->spread, N);
            evict_all_caches(ctx->tbuf); warm_tlb(ctx->spread, N < 1800 ? N : 1800);
            sw[r] = (double)burst_wr(ctx->spread, N, (uint64_t)(r ^ 0xAA55));
        }
        qsort(br, REPS, sizeof(double), cmp_dbl); qsort(bw, REPS, sizeof(double), cmp_dbl);
        qsort(sr, REPS, sizeof(double), cmp_dbl); qsort(sw, REPS, sizeof(double), cmp_dbl);
        printf("  %5d | %8.2f %7.2f | %8.2f %7.2f | %8.2f %7.2f | %8.2f %7.2f\n",
               N, br[REPS/2]/1000.0, br[REPS/2]/N, bw[REPS/2]/1000.0, bw[REPS/2]/N,
               sr[REPS/2]/1000.0, sr[REPS/2]/N, sw[REPS/2]/1000.0, sw[REPS/2]/N);
    }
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
    double init_ns = ctr_calibrate(40000000ULL);
    ctx->ns_per_tick = init_ns;
    printf("[B2 ZOOM INIT] 2.0 GB ready | cal=%.4f ns/tick (%.1f MHz)\n", init_ns, 1000.0 / init_ns);
    if (collect_long_pools(ctx) != 0) { fprintf(stderr, "Collect failed\n"); return 1; }
    fflush(stdout);
    run_b2_zoom(ctx); fflush(stdout);
    run_b3_controlled(ctx); fflush(stdout);
    double post_ns = ctr_calibrate(40000000ULL);
    printf("\n[B2 ZOOM DONE] Post cal=%.4f ns/tick (%.1f MHz), drift=%.2f%%\n",
           post_ns, 1000.0 / post_ns, fabs(post_ns - init_ns) / init_ns * 100.0);
    ctr_stop(th);
    munmap(ctx->buf, LONG_BUF_SZ); munmap(ctx->tbuf, TBUF_SZ); free(ctx);
    return 0;
}
