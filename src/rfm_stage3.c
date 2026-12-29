#include "rfm_common.h"
#include <unistd.h>

static inline uint64_t time_mlp8_window(uint8_t **p) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdctr();
    uint64_t v0 = *(volatile uint64_t *)p[0];
    uint64_t v1 = *(volatile uint64_t *)p[1];
    uint64_t v2 = *(volatile uint64_t *)p[2];
    uint64_t v3 = *(volatile uint64_t *)p[3];
    uint64_t v4 = *(volatile uint64_t *)p[4];
    uint64_t v5 = *(volatile uint64_t *)p[5];
    uint64_t v6 = *(volatile uint64_t *)p[6];
    uint64_t v7 = *(volatile uint64_t *)p[7];
    uint64_t acc = v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5 ^ v6 ^ v7;
    g_sink += load_dep_barrier(acc);
    uint64_t b = rdctr();
    return b - a;
}

static void run_stage3_pool(RfmCtx *ctx, const char *name, uint8_t **addrs, int pool_n, int is_b0) {
    const int K = 8;
    const int N_USE = (pool_n >= 1392 ? 1392 : (pool_n / K) * K);
    const int B = N_USE / K;
    const int REPS = 20;
    const uint64_t Ds[] = {0, 150, 300, 500, 800, 1200, 2000, 3500};
    const int nD = (int)(sizeof(Ds) / sizeof(Ds[0]));

    double *raw_w  = malloc((size_t)REPS * B * sizeof(double));
    double *raw_ts = malloc((size_t)REPS * B * sizeof(double));
    double *sorted = malloc((size_t)REPS * B * sizeof(double));
    uint64_t *tk_w  = malloc((size_t)B * sizeof(uint64_t));
    uint64_t *tk_ts = malloc((size_t)B * sizeof(uint64_t));

    printf("\n[STAGE 3: %s] Activation-Rate Modulation Sweep (%d x %d=%d cold loads, %d reps, per-rep cal)\n",
           name, B, K, N_USE, REPS);
    printf("  %5s | %7s | %6s %6s %6s %6s | %6s %6s | %6s %6s | %7s %7s\n",
           "D_ns", "ACT/3.9", "Wp10", "Wp50", "Wp90", "Wp99",
           "s80/tr", "s80/1c", "s130/t", "s130/c", "ex/tr", "sEx/tr");

    for (int di = 0; di < nD; di++) {
        if (di > 0 && (di % 2) == 0) {
            ctr_pause(); usleep(40000); ctr_resume();
            for (int w = 0; w < 5; w++) evict_all_caches(ctx->tbuf);
        }
        uint64_t D = Ds[di];
        double tot_wall_ns = 0.0;

        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf);
            warm_tlb(addrs, N_USE);
            warm_ptrs(addrs, N_USE);

            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int b = 0; b < B; b++) {
                uint64_t ts0 = rdctr();
                tk_w[b]  = time_mlp8_window(addrs + b * K);
                tk_ts[b] = ts0 - c0;
                if (D > 0) spin_ns(D);
            }
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double wall = (double)(v1 - v0);
            double inst = (c1 > c0) ? wall / (double)(c1 - c0) : ctx->ns_per_tick;
            tot_wall_ns += wall;
            for (int b = 0; b < B; b++) {
                raw_w[r * B + b]  = (double)tk_w[b] * inst;
                raw_ts[r * B + b] = (double)tk_ts[b] * inst / 1000.0;
            }
        }

        size_t tot_w = (size_t)REPS * B;
        memcpy(sorted, raw_w, tot_w * sizeof(double));
        qsort(sorted, tot_w, sizeof(double), cmp_dbl);

        double wp10 = sorted[tot_w * 10 / 100], wp50 = sorted[tot_w * 50 / 100];
        double wp90 = sorted[tot_w * 90 / 100], wp99 = sorted[tot_w * 99 / 100];

        int cnt80 = 0, cnt130 = 0;
        double sum_ex = 0.0, sum_sex = 0.0;
        for (size_t k = 0; k < tot_w; k++) {
            double ex = raw_w[k] - wp50;
            if (ex > 0.0) sum_ex += ex;
            if (ex > 80.0) { cnt80++; sum_sex += ex; }
            if (ex > 130.0) cnt130++;
        }

        double trefis = tot_wall_ns / 3900.0;
        double acts_100 = (double)REPS * N_USE / 100.0;
        double rate = (double)REPS * N_USE * 3900.0 / tot_wall_ns;

        printf("  %5llu | %7.1f | %6.1f %6.1f %6.1f %6.1f | %6.3f %6.2f | %6.3f %6.2f | %7.1f %7.1f\n",
               (unsigned long long)D, rate, wp10, wp50, wp90, wp99,
               cnt80 / trefis, cnt80 / acts_100, cnt130 / trefis, cnt130 / acts_100,
               sum_ex / trefis, sum_sex / trefis);

        if (is_b0 && D == 0) {
            double ex_h1 = 0.0, ex_h2 = 0.0;
            int s80_h1 = 0, s80_h2 = 0, s130_h1 = 0, s130_h2 = 0;
            int half = B / 2, printed = 0;
            printf("  [Bank0 D=0 Detail] First 25 window spikes (> Wp50+80 = %.1f ns):\n", wp50 + 80.0);
            for (int r = 0; r < REPS; r++) {
                int prev_b = -1; double prev_t = 0.0;
                for (int b = 0; b < B; b++) {
                    double w = raw_w[r * B + b], t = raw_ts[r * B + b], ex = w - wp50;
                    if (b < half) {
                        if (ex > 0) ex_h1 += ex;
                        if (ex > 80.0) s80_h1++;
                        if (ex > 130.0) s130_h1++;
                    } else {
                        if (ex > 0) ex_h2 += ex;
                        if (ex > 80.0) s80_h2++;
                        if (ex > 130.0) s130_h2++;
                    }
                    if (ex > 80.0) {
                        if (printed < 25) {
                            printf("    rep=%2d b=%3d t=%6.2fus W=%6.1fns (+%5.1f) | d_b=%3d d_t=%5.2fus\n",
                                   r, b, t, w, ex, prev_b >= 0 ? b - prev_b : 0,
                                   prev_b >= 0 ? t - prev_t : 0.0);
                            printed++;
                        }
                        prev_b = b; prev_t = t;
                    }
                }
            }
            double wh = (double)REPS * half;
            printf("  [Bank0 D=0 Half Split] 1st half (b<%d): mean_ex=%.2f ns/win, s80=%.2f%%, s130=%.2f%%\n",
                   half, ex_h1 / wh, 100.0 * s80_h1 / wh, 100.0 * s130_h1 / wh);
            printf("  [Bank0 D=0 Half Split] 2nd half (b>=%d): mean_ex=%.2f ns/win, s80=%.2f%%, s130=%.2f%%\n",
                   half, ex_h2 / wh, 100.0 * s80_h2 / wh, 100.0 * s130_h2 / wh);
        }
    }

    free(raw_w); free(raw_ts); free(sorted); free(tk_w); free(tk_ts);
}

void run_stage3(RfmCtx *ctx) {
    printf("\n================ STAGE 3: Activation-Rate Modulation Sweep ================\n");
    run_stage3_pool(ctx, "Bank0", ctx->bank0, ctx->n_b0, 1);
    run_stage3_pool(ctx, "AllBank_Spread", ctx->spread, ctx->n_spread, 0);
}
