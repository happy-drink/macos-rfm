#include "rfm_common.h"
#include <unistd.h>

static uint64_t mlp8_vct(uint8_t **addrs, int n) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdcntvct(), acc = 0;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v0 = *(volatile uint64_t *)addrs[i + 0];
        uint64_t v1 = *(volatile uint64_t *)addrs[i + 1];
        uint64_t v2 = *(volatile uint64_t *)addrs[i + 2];
        uint64_t v3 = *(volatile uint64_t *)addrs[i + 3];
        uint64_t v4 = *(volatile uint64_t *)addrs[i + 4];
        uint64_t v5 = *(volatile uint64_t *)addrs[i + 5];
        uint64_t v6 = *(volatile uint64_t *)addrs[i + 6];
        uint64_t v7 = *(volatile uint64_t *)addrs[i + 7];
        acc ^= v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5 ^ v6 ^ v7;
    }
    for (; i < n; i++) acc ^= *(volatile uint64_t *)addrs[i];
    g_sink += load_dep_barrier(acc);
    return rdcntvct() - a;
}

static uint64_t time_k32_win(uint8_t **p) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdctr(), acc = 0;
    for (int i = 0; i < 32; i += 8) {
        uint64_t v0 = *(volatile uint64_t *)p[i + 0];
        uint64_t v1 = *(volatile uint64_t *)p[i + 1];
        uint64_t v2 = *(volatile uint64_t *)p[i + 2];
        uint64_t v3 = *(volatile uint64_t *)p[i + 3];
        uint64_t v4 = *(volatile uint64_t *)p[i + 4];
        uint64_t v5 = *(volatile uint64_t *)p[i + 5];
        uint64_t v6 = *(volatile uint64_t *)p[i + 6];
        uint64_t v7 = *(volatile uint64_t *)p[i + 7];
        acc ^= v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5 ^ v6 ^ v7;
    }
    g_sink += load_dep_barrier(acc);
    return rdctr() - a;
}

static void cool_f6(uint8_t *tbuf) {
    ctr_pause(); usleep(100000); ctr_resume();
    for (int w = 0; w < 6; w++) evict_all_caches(tbuf);
}

static void run_deep_burst(RfmCtx *ctx) {
    const int Ns[] = {128, 256, 384, 512, 640, 768, 896, 1024, 1152, 1280, 1408, 1536, 1664, 1792};
    const int nN = (int)(sizeof(Ns) / sizeof(Ns[0]));
    const int REPS = 20;
    double p50s[16];
    ctr_pause();
    printf("\n================ DEEP TEST 1: Long Burst-Length Sweep (N=128..1792, ~117us) ================\n");
    printf("  %5s | %8s %8s %8s | %7s | %7s | %9s | %9s\n",
           "N", "T_p10us", "T_p50us", "T_avgus", "ns/ACT", "dT/dN", "ACT/3.9us", "ACT/9.75u");
    for (int ni = 0; ni < nN; ni++) {
        if (ni > 0 && (ni % 5) == 0) { usleep(40000); for (int w = 0; w < 5; w++) evict_all_caches(ctx->tbuf); }
        int N = Ns[ni] <= ctx->n_b0 ? Ns[ni] : ctx->n_b0;
        double ts[REPS], sum = 0.0;
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf);
            warm_tlb(ctx->bank0, N); warm_ptrs(ctx->bank0, N);
            ts[r] = (double)mlp8_vct(ctx->bank0, N);
            sum += ts[r];
        }
        qsort(ts, REPS, sizeof(double), cmp_dbl);
        double p10 = ts[REPS / 10], p50 = ts[REPS / 2], avg = sum / REPS;
        p50s[ni] = p50;
        double dtdn = (ni > 0) ? (p50 - p50s[ni - 1]) / (N - Ns[ni - 1]) : (p50 / N);
        printf("  %5d | %8.2f %8.2f %8.2f | %7.2f | %7.2f | %9.1f | %9.1f\n",
               N, p10 / 1000.0, p50 / 1000.0, avg / 1000.0, p50 / N, dtdn,
               (double)N * 3900.0 / p50, (double)N * 9750.0 / p50);
    }
    double slope1 = (p50s[6] - p50s[0]) / (896.0 - 128.0);
    double slope2 = (p50s[13] - p50s[6]) / (1792.0 - 896.0);
    printf("  [Slope Compare] 1st half (N=128..896): %.2f ns/ACT | 2nd half (N=896..1792): %.2f ns/ACT (delta=%+.2f ns/ACT)\n",
           slope1, slope2, slope2 - slope1);
    ctr_resume();
}

static void run_deep_k32(RfmCtx *ctx) {
    const int K = 32, B = (ctx->n_b0 / K), N_USE = B * K, REPS = 25;
    const uint64_t Ds[] = {0, 300, 700, 1400, 2800};
    const int nD = (int)(sizeof(Ds) / sizeof(Ds[0]));
    double *rw = malloc((size_t)REPS * B * sizeof(double));
    double *rt = malloc((size_t)REPS * B * sizeof(double));
    double *sr = malloc((size_t)REPS * B * sizeof(double));
    uint64_t tk_w[64], tk_t[64];

    printf("\n================ DEEP TEST 2: Saturated K=32 Modulation Sweep (%dx32=%d, %d reps) ================\n",
           B, N_USE, REPS);
    printf("  %5s | %7s %7s | %7s %7s %7s %7s | %6s %6s | %7s\n",
           "D_ns", "ACT/3.9", "ACT/9.7", "Wp10", "Wp50", "Wp90", "Wp99", "s100/9", "s150/9", "sEx/9.7");

    for (int di = 0; di < nD; di++) {
        if (di > 0) cool_f6(ctx->tbuf);
        uint64_t D = Ds[di];
        double tot_wall = 0.0;
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf);
            warm_tlb(ctx->bank0, N_USE); warm_ptrs(ctx->bank0, N_USE);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int b = 0; b < B; b++) {
                uint64_t ts0 = rdctr();
                tk_w[b] = time_k32_win(ctx->bank0 + b * K);
                tk_t[b] = ts0 - c0;
                if (D > 0) spin_ns(D);
            }
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double wall = (double)(v1 - v0);
            double ins = wall / (double)(c1 - c0);
            tot_wall += wall;
            for (int b = 0; b < B; b++) {
                rw[r * B + b] = (double)tk_w[b] * ins;
                rt[r * B + b] = (double)tk_t[b] * ins / 1000.0;
            }
        }
        size_t tot = (size_t)REPS * B;
        memcpy(sr, rw, tot * sizeof(double));
        qsort(sr, tot, sizeof(double), cmp_dbl);
        double wp10 = sr[tot * 10 / 100], wp50 = sr[tot * 50 / 100];
        double wp90 = sr[tot * 90 / 100], wp99 = sr[tot * 99 / 100];
        int c100 = 0, c150 = 0; double sex = 0.0;
        for (size_t k = 0; k < tot; k++) {
            double ex = rw[k] - wp50;
            if (ex > 100.0) { c100++; sex += ex; }
            if (ex > 150.0) c150++;
        }
        double n975 = tot_wall / 9750.0;
        printf("  %5llu | %7.1f %7.1f | %7.1f %7.1f %7.1f %7.1f | %6.3f %6.3f | %7.1f\n",
               (unsigned long long)D, (double)REPS * N_USE * 3900.0 / tot_wall,
               (double)REPS * N_USE * 9750.0 / tot_wall, wp10, wp50, wp90, wp99,
               c100 / n975, c150 / n975, sex / n975);

        if (D == 0) {
            int half = B / 2, h1 = 0, h2 = 0; double e1 = 0, e2 = 0;
            int hist[21] = {0}; // 0..20us in 1us bins
            for (int r = 0; r < REPS; r++) {
                double pt = -1.0;
                for (int b = 0; b < B; b++) {
                    double ex = rw[r * B + b] - wp50;
                    if (b < half) { if (ex > 0) e1 += ex; if (ex > 100.0) h1++; }
                    else          { if (ex > 0) e2 += ex; if (ex > 100.0) h2++; }
                    if (ex > 100.0) {
                        if (pt >= 0.0) {
                            int bi = (int)(rt[r * B + b] - pt);
                            if (bi >= 0 && bi < 20) hist[bi]++; else if (bi >= 20) hist[20]++;
                        }
                        pt = rt[r * B + b];
                    }
                }
            }
            double wh = (double)REPS * half;
            printf("  [K=32 D=0 Half Split] 1st half (ACT 1..%d): mean_ex=%.2f ns/win, s100=%.2f%% | 2nd half (ACT %d..%d): mean_ex=%.2f ns/win, s100=%.2f%%\n",
                   half * K, e1 / wh, 100.0 * h1 / wh, half * K + 1, N_USE, e2 / wh, 100.0 * h2 / wh);
            printf("  [K=32 D=0 Spike dt hist (1us bins)]:");
            for (int b = 0; b <= 20; b++) if (hist[b] >= 2) printf(" %d-%dus:%d", b, b + 1, hist[b]);
            printf("\n");
        }
    }
    free(rw); free(rt); free(sr);
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    RfmCtx ctx; memset(&ctx, 0, sizeof(ctx));
    ctx.tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx.buf  = mmap(NULL, MAIN_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx.tbuf[i] = (uint8_t)(i >> 14);
    for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)((i >> 14) ^ 0xA5);

    pthread_t th = ctr_start();
    for (int w = 0; w < 15; w++) evict_all_caches(ctx.tbuf);
    double init_ns = ctr_calibrate(40000000ULL);
    ctx.ns_per_tick = init_ns;
    printf("[DEEP INIT] Pre-run cal: %.4f ns/tick (%.1f MHz)\n", init_ns, 1000.0 / init_ns);
    if (run_stage0(&ctx) != 0) { fprintf(stderr, "Stage 0 failed\n"); return 1; }
    fflush(stdout);
    cool_f6(ctx.tbuf);
    run_deep_burst(&ctx);
    fflush(stdout);
    cool_f6(ctx.tbuf);
    run_deep_k32(&ctx);
    double post_ns = ctr_calibrate(40000000ULL);
    printf("\n[DEEP DONE] Post-run cal: %.4f ns/tick (%.1f MHz), drift=%.2f%%\n",
           post_ns, 1000.0 / post_ns, fabs(post_ns - init_ns) / init_ns * 100.0);
    ctr_stop(th);
    munmap(ctx.buf, MAIN_BUF_SZ); munmap(ctx.tbuf, TBUF_SZ);
    return 0;
}
