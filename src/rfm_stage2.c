#include "rfm_common.h"
#include <unistd.h>

// Wall-clock (CNTVCT_EL0) timed MLP=8 burst: zero DVFS drift!
static uint64_t mlp8_burst_vct(uint8_t **addrs, int n) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdcntvct();
    uint64_t acc = 0;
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
    uint64_t b = rdcntvct();
    return b - a;
}

typedef struct {
    uint8_t **addrs;
    int n;
    uint8_t *tbuf;
    _Atomic int *cmd;
    _Atomic int *ready;
    _Atomic int *done;
} DualArg;

static void *dual_worker_fn(void *p) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    DualArg *a = (DualArg *)p;
    while (1) {
        int c;
        while ((c = atomic_load_explicit(a->cmd, memory_order_acquire)) == 0) {}
        if (c == 3) break;
        if (c == 1) {
            evict_l1d_local(a->tbuf);
            warm_tlb(a->addrs, a->n);
            warm_ptrs(a->addrs, a->n);
            atomic_store_explicit(a->ready, 1, memory_order_release);
            while (atomic_load_explicit(a->cmd, memory_order_acquire) == 1) {}
        }
        if (atomic_load_explicit(a->cmd, memory_order_acquire) == 2) {
            (void)mlp8_burst_vct(a->addrs, a->n);
            atomic_store_explicit(a->done, 1, memory_order_release);
            while (atomic_load_explicit(a->cmd, memory_order_acquire) == 2) {}
        }
    }
    return NULL;
}

static void sweep_pool(RfmCtx *ctx, const char *name, uint8_t **addrs, int pool_n, int save_max) {
    const int Ns[] = {16, 32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256,
                      320, 384, 448, 512, 640, 768, 896, 1024};
    const int n_cnt = (int)(sizeof(Ns) / sizeof(Ns[0]));
    const int REPS = 15;

    printf("\n[STAGE 2: %s] High-MLP (MLP=8) Burst-Length Sweep (CNTVCT wall-clock, %d reps)\n", name, REPS);
    printf("  %5s | %8s %8s %8s | %7s | %7s | %9s\n",
           "N", "T_p10us", "T_p50us", "T_avgus", "ns/ACT", "dT/dN", "ACT/3.9us");

    double prev_p50 = 0.0;
    int prev_N = 0;
    for (int ni = 0; ni < n_cnt; ni++) {
        int N = Ns[ni];
        if (N > pool_n) N = pool_n;
        if (ni > 0 && (ni % 5) == 0) { usleep(40000); for (int w = 0; w < 5; w++) evict_all_caches(ctx->tbuf); }
        double ts[REPS], sum = 0.0;
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf);
            warm_tlb(addrs, N);
            warm_ptrs(addrs, N);
            ts[r] = (double)mlp8_burst_vct(addrs, N);
            sum += ts[r];
        }
        qsort(ts, REPS, sizeof(double), cmp_dbl);
        double p10 = ts[REPS / 10], p50 = ts[REPS / 2], avg = sum / REPS;
        double ns_act = p50 / N;
        double dtdn = (ni > 0 && N > prev_N) ? (p50 - prev_p50) / (N - prev_N) : ns_act;
        double rate = (double)N * 3900.0 / p50;
        printf("  %5d | %8.2f %8.2f %8.2f | %7.2f | %7.2f | %9.1f\n",
               N, p10 / 1000.0, p50 / 1000.0, avg / 1000.0, ns_act, dtdn, rate);
        prev_p50 = p50; prev_N = N;
        if (save_max && (ni == n_cnt - 1 || N == pool_n)) ctx->s2_b0_1400_ns = p50;
        if (N == pool_n) break;
    }
}

void run_stage2(RfmCtx *ctx) {
    printf("\n================ STAGE 2: High-MLP Burst-Length Sweep ================\n");
    ctr_pause();
    sweep_pool(ctx, "Bank0", ctx->bank0, ctx->n_b0, 1);
    sweep_pool(ctx, "AllBank_Spread", ctx->spread, ctx->n_spread, 0);

    int half = ctx->n_b0 / 2;
    _Atomic int cmd = 0, ready = 0, done = 0;
    DualArg da = { ctx->bank0 + half, ctx->n_b0 - half, ctx->tbuf, &cmd, &ready, &done };
    pthread_t wth;
    pthread_create(&wth, NULL, dual_worker_fn, &da);

    const int REPS = 10;
    double ts[REPS];
    AMCStats st_last; memset(&st_last, 0, sizeof(st_last));
    for (int r = 0; r < REPS; r++) {
        evict_all_caches(ctx->tbuf);
        atomic_store(&ready, 0); atomic_store(&done, 0);
        atomic_store_explicit(&cmd, 1, memory_order_release);
        while (!atomic_load_explicit(&ready, memory_order_acquire)) {}
        warm_tlb(ctx->bank0, half);
        warm_ptrs(ctx->bank0, half);

        CFDictionaryRef s1 = (r == REPS - 1 && ctx->amc.enabled) ? amc_snap(&ctx->amc) : NULL;
        uint64_t a = rdcntvct();
        atomic_store_explicit(&cmd, 2, memory_order_release);
        (void)mlp8_burst_vct(ctx->bank0, half);
        while (!atomic_load_explicit(&done, memory_order_acquire)) {}
        uint64_t b = rdcntvct();
        CFDictionaryRef s2 = (r == REPS - 1 && ctx->amc.enabled) ? amc_snap(&ctx->amc) : NULL;
        atomic_store_explicit(&cmd, 0, memory_order_release);

        ts[r] = (double)(b - a);
        if (s1 && s2) { st_last = amc_diff(&ctx->amc, s1, s2); CFRelease(s1); CFRelease(s2); }
    }
    atomic_store_explicit(&cmd, 3, memory_order_release);
    pthread_join(wth, NULL);

    qsort(ts, REPS, sizeof(double), cmp_dbl);
    double p50 = ts[REPS / 2];
    printf("\n[STAGE 2: 2-Thread Bank0 Saturation] N=%d (2x%d): T_p50=%.2f us | %.2f ns/ACT | %.1f ACT/3.9us\n",
           ctx->n_b0, half, p50 / 1000.0, p50 / ctx->n_b0, (double)ctx->n_b0 * 3900.0 / p50);
    if (ctx->amc.enabled) amc_print("2-Thread Bank0 last", &st_last, ctx->n_b0, ts[REPS - 1]);
    ctr_resume();
}
