#include "rfm_common.h"

static void run_stage1_pool(RfmCtx *ctx, const char *name, uint8_t **addrs, int pool_n) {
    const int N = pool_n < 1024 ? pool_n : 1024;
    const int TRIALS = 10;
    double *all_lat = malloc((size_t)TRIALS * N * sizeof(double));
    double *raw_lat = malloc((size_t)TRIALS * N * sizeof(double));
    double *raw_ts  = malloc((size_t)TRIALS * N * sizeof(double));
    double *dt_all  = malloc((size_t)TRIALS * N * sizeof(double));
    int *di_all     = malloc((size_t)TRIALS * N * sizeof(int));
    uint64_t *tk_lat = malloc((size_t)N * sizeof(uint64_t));
    uint64_t *tk_ts  = malloc((size_t)N * sizeof(uint64_t));
    int ndt = 0;

    for (int tr = 0; tr < TRIALS; tr++) {
        // evict_all_caches (~1.6ms across all 128 banks) drains Bank0 RAA AND keeps DRAM at F6!
        evict_all_caches(ctx->tbuf);
        warm_tlb(addrs, N);
        warm_ptrs(addrs, N);

        uint64_t v0 = rdcntvct(), start_c = rdctr();
        for (int i = 0; i < N; i++) {
            uint64_t a = rdctr();
            volatile uint64_t *p = (volatile uint64_t *)addrs[i];
            uint64_t v = *p;
            uint64_t dep = v;
            asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
            uint64_t b = rdctr();
            g_sink += v;
            tk_lat[i] = b - a;
            tk_ts[i]  = a - start_c;
        }
        uint64_t v1 = rdcntvct(), end_c = rdctr();
        double inst = (double)(v1 - v0) / (double)(end_c - start_c);
        for (int i = 0; i < N; i++) {
            double lat = (double)tk_lat[i] * inst;
            raw_lat[tr * N + i] = lat;
            raw_ts[tr * N + i]  = (double)tk_ts[i] * inst / 1000.0;
            all_lat[tr * N + i] = lat;
        }
    }

    size_t tot = (size_t)TRIALS * N;
    qsort(all_lat, tot, sizeof(double), cmp_dbl);
    double p10 = all_lat[tot * 10 / 100], p50 = all_lat[tot * 50 / 100];
    double p90 = all_lat[tot * 90 / 100], p99 = all_lat[tot * 99 / 100];
    double p995 = all_lat[tot * 995 / 1000], pmax = all_lat[tot - 1];

    const double adds[4] = {60.0, 100.0, 150.0, 220.0};
    int scnt[4] = {0, 0, 0, 0};
    for (size_t k = 0; k < tot; k++)
        for (int a = 0; a < 4; a++)
            if (all_lat[k] > p50 + adds[a]) scnt[a]++;

    printf("\n[STAGE 1: %s] %d trials x %d serialized cold loads (per-trial calibrated)\n", name, TRIALS, N);
    printf("  Quantiles (ns): p10=%.1f p50=%.1f p90=%.1f p99=%.1f p99.5=%.1f max=%.1f\n",
           p10, p50, p90, p99, p995, pmax);
    printf("  Spikes > p50+{60,100,150,220}ns: %d, %d, %d, %d (out of %zu)\n",
           scnt[0], scnt[1], scnt[2], scnt[3], tot);

    double sth = (scnt[1] >= 40) ? (p50 + 100.0) : (p50 + 60.0);
    printf("  First 25 spikes (> %.1f ns) across trials:\n", sth);
    int printed = 0;
    for (int tr = 0; tr < TRIALS; tr++) {
        int prev_i = -1;
        double prev_ts = 0.0;
        for (int i = 0; i < N; i++) {
            double lat = raw_lat[tr * N + i], ts = raw_ts[tr * N + i];
            if (lat > sth) {
                if (prev_i >= 0) {
                    dt_all[ndt] = ts - prev_ts;
                    di_all[ndt] = i - prev_i;
                    ndt++;
                }
                if (printed < 25) {
                    printf("    tr=%d idx=%4d t=%7.2fus lat=%6.1fns | d_idx=%3d d_t=%6.2fus\n",
                           tr, i, ts, lat, prev_i >= 0 ? i - prev_i : 0,
                           prev_i >= 0 ? ts - prev_ts : 0.0);
                    printed++;
                }
                prev_i = i; prev_ts = ts;
            }
        }
    }

    int h_coarse[41] = {0}, h_fine[16] = {0}, h_di[32] = {0};
    for (int k = 0; k < ndt; k++) {
        int bc = (int)(dt_all[k] / 0.25);
        if (bc >= 0 && bc < 40) h_coarse[bc]++; else if (bc >= 40) h_coarse[40]++;
        int bf = (int)(dt_all[k] / 0.10);
        if (bf >= 0 && bf < 15) h_fine[bf]++;
        int bi = di_all[k] / 2;
        if (bi >= 0 && bi < 31) h_di[bi]++; else h_di[31]++;
    }
    printf("  Inter-spike dt histogram (0..10us, 0.25us bins, total=%d):\n", ndt);
    for (int b = 0; b < 40; b++)
        if (h_coarse[b] >= 2) printf("    %4.2f-%4.2f us : %4d\n", b * 0.25, (b + 1) * 0.25, h_coarse[b]);
    if (h_coarse[40] > 0) printf("    >=10.00 us   : %4d\n", h_coarse[40]);
    printf("  Fine dt histogram (0..1.5us, 0.10us bins):\n");
    for (int b = 0; b < 15; b++)
        if (h_fine[b] >= 2) printf("    %4.2f-%4.2f us : %4d\n", b * 0.10, (b + 1) * 0.10, h_fine[b]);

    free(all_lat); free(raw_lat); free(raw_ts); free(dt_all); free(di_all);
    free(tk_lat); free(tk_ts);
}

void run_stage1(RfmCtx *ctx) {
    printf("\n================ STAGE 1: Positive Control (Periodic REF Detection) ================\n");
    run_stage1_pool(ctx, "Bank0", ctx->bank0, ctx->n_b0);
    run_stage1_pool(ctx, "AllBank_Spread", ctx->spread, ctx->n_spread);
}
