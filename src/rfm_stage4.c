#include "rfm_common.h"
#include <unistd.h>

typedef struct {
    RfmCtx *ctx;
    _Atomic int cmd;
    _Atomic int cond;
    _Atomic int ready;
    _Atomic int active;
    _Atomic int done;
    uint64_t pace_spin_ns;
    double last_dur_ns;
} S4Worker;

static void *s4_worker_fn(void *arg) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    S4Worker *w = (S4Worker *)arg;
    RfmCtx *ctx = w->ctx;

    while (1) {
        int c;
        while ((c = atomic_load_explicit(&w->cmd, memory_order_acquire)) == 0) {}
        if (c == 3) break;
        if (c == 1) {
            int cond = atomic_load_explicit(&w->cond, memory_order_relaxed);
            evict_l1d_local(ctx->tbuf);
            if (cond == 1) {
                warm_tlb(ctx->spread, ctx->n_spread);
                warm_ptrs(ctx->spread, ctx->n_spread);
            } else if (cond == 2) {
                warm_tlb(ctx->bank0, ctx->n_b0);
                warm_ptrs(ctx->bank0, ctx->n_b0);
            }
            atomic_store_explicit(&w->ready, 1, memory_order_release);
            while (atomic_load_explicit(&w->cmd, memory_order_acquire) == 1) {}
        }
        if (atomic_load_explicit(&w->cmd, memory_order_acquire) == 2) {
            int cond = atomic_load_explicit(&w->cond, memory_order_relaxed);
            atomic_store_explicit(&w->active, 1, memory_order_release);
            uint64_t t0 = rdcntvct();

            if (cond == 0) {
                uint64_t dur = ctx->s2_b0_1400_ns > 20000.0 ? (uint64_t)ctx->s2_b0_1400_ns : 85000ULL;
                spin_ns(dur);
            } else if (cond == 1) {
                uint64_t acc = 0;
                for (int i = 0; i + 8 <= ctx->n_spread; i += 8) {
                    uint8_t **p = ctx->spread + i;
                    uint64_t v0 = *(volatile uint64_t *)p[0];
                    uint64_t v1 = *(volatile uint64_t *)p[1];
                    uint64_t v2 = *(volatile uint64_t *)p[2];
                    uint64_t v3 = *(volatile uint64_t *)p[3];
                    uint64_t v4 = *(volatile uint64_t *)p[4];
                    uint64_t v5 = *(volatile uint64_t *)p[5];
                    uint64_t v6 = *(volatile uint64_t *)p[6];
                    uint64_t v7 = *(volatile uint64_t *)p[7];
                    acc ^= v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5 ^ v6 ^ v7;
                    acc = load_dep_barrier(acc);
                    if (w->pace_spin_ns > 0) spin_ns(w->pace_spin_ns);
                }
                g_sink += acc;
            } else {
                uint64_t acc = 0;
                for (int i = 0; i + 8 <= ctx->n_b0; i += 8) {
                    uint8_t **p = ctx->bank0 + i;
                    uint64_t v0 = *(volatile uint64_t *)p[0];
                    uint64_t v1 = *(volatile uint64_t *)p[1];
                    uint64_t v2 = *(volatile uint64_t *)p[2];
                    uint64_t v3 = *(volatile uint64_t *)p[3];
                    uint64_t v4 = *(volatile uint64_t *)p[4];
                    uint64_t v5 = *(volatile uint64_t *)p[5];
                    uint64_t v6 = *(volatile uint64_t *)p[6];
                    uint64_t v7 = *(volatile uint64_t *)p[7];
                    acc ^= v0 ^ v1 ^ v2 ^ v3 ^ v4 ^ v5 ^ v6 ^ v7;
                }
                g_sink += load_dep_barrier(acc);
            }

            uint64_t t1 = rdcntvct();
            w->last_dur_ns = (double)(t1 - t0);
            atomic_store_explicit(&w->active, 0, memory_order_release);
            atomic_store_explicit(&w->done, 1, memory_order_release);
            while (atomic_load_explicit(&w->cmd, memory_order_acquire) == 2) {}
        }
    }
    return NULL;
}

static void run_stage4_target(RfmCtx *ctx, S4Worker *w, const char *tname,
                              uint8_t **probes, int n_avail) {
    const int N_PROBE = n_avail < 200 ? n_avail : 200;
    const int ROUNDS = 30;
    const char *cnames[3] = {"A:Idle", "B:Spread_EqRate", "C:Bank0_FullMLP"};
    double *lats = malloc((size_t)ROUNDS * N_PROBE * sizeof(double));
    uint64_t rtk[200];
    double p50_idle = 0.0;

    printf("\n[STAGE 4: Target = %s] %d rounds x %d serialized cold probes (start +10us, per-round cal)\n",
           tname, ROUNDS, N_PROBE);
    printf("  %-16s | %6s %6s %6s %6s %6s | %5s | %7s %7s | %7s | %7s\n",
           "Condition", "p10", "p50", "p90", "p99", "max", "ovlp%",
           "s80/1k", "s150/1k", "avgEx", "wk_us");

    for (int cond = 0; cond < 3; cond++) {
        ctr_pause(); usleep(40000); ctr_resume();
        for (int w = 0; w < 5; w++) evict_all_caches(ctx->tbuf);
        int overlap = 0;
        double sum_lat = 0.0, sum_wk = 0.0;
        size_t cnt = 0;

        for (int r = 0; r < ROUNDS; r++) {
            evict_all_caches(ctx->tbuf);
            atomic_store(&w->cond, cond);
            atomic_store(&w->ready, 0);
            atomic_store(&w->done, 0);
            atomic_store(&w->active, 0);
            atomic_store_explicit(&w->cmd, 1, memory_order_release);
            while (!atomic_load_explicit(&w->ready, memory_order_acquire)) {}

            warm_tlb(probes, N_PROBE);
            warm_ptrs(probes, N_PROBE);

            atomic_store_explicit(&w->cmd, 2, memory_order_release);
            spin_ns(10000);

            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int i = 0; i < N_PROBE; i++) {
                int act = atomic_load_explicit(&w->active, memory_order_relaxed);
                rtk[i] = time_single_cold(probes[i]);
                if (act) overlap++;
            }
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double inst = (c1 > c0) ? (double)(v1 - v0) / (double)(c1 - c0) : ctx->ns_per_tick;
            for (int i = 0; i < N_PROBE; i++) {
                double ns = (double)rtk[i] * inst;
                lats[cnt++] = ns;
                sum_lat += ns;
            }

            while (!atomic_load_explicit(&w->done, memory_order_acquire)) {}
            sum_wk += w->last_dur_ns;
            atomic_store_explicit(&w->cmd, 0, memory_order_release);
        }

        qsort(lats, cnt, sizeof(double), cmp_dbl);
        double p10 = lats[cnt * 10 / 100], p50 = lats[cnt * 50 / 100];
        double p90 = lats[cnt * 90 / 100], p99 = lats[cnt * 99 / 100];
        double pmax = lats[cnt - 1];
        if (cond == 0) p50_idle = p50;

        int s80 = 0, s150 = 0;
        for (size_t k = 0; k < cnt; k++) {
            if (lats[k] > p50_idle + 80.0) s80++;
            if (lats[k] > p50_idle + 150.0) s150++;
        }
        double avg = sum_lat / (double)cnt;
        printf("  %-16s | %6.1f %6.1f %6.1f %6.1f %6.1f | %4.1f%% | %7.2f %7.2f | %+7.2f | %7.1f\n",
               cnames[cond], p10, p50, p90, p99, pmax,
               100.0 * overlap / (double)cnt,
               1000.0 * s80 / (double)cnt, 1000.0 * s150 / (double)cnt,
               avg - p50_idle, (sum_wk / ROUNDS) / 1000.0);
    }
    free(lats);
}

void run_stage4(RfmCtx *ctx) {
    printf("\n================ STAGE 4: Cross-Bank Timing Probe (RFMab vs RFMpb) ================\n");
    S4Worker w;
    memset(&w, 0, sizeof(w));
    w.ctx = ctx;
    double target_ns = ctx->s2_b0_1400_ns > 30000.0 ? ctx->s2_b0_1400_ns : 85000.0;
    int nb = ctx->n_spread / 8;
    double per_win = target_ns / (nb > 0 ? nb : 1);
    w.pace_spin_ns = per_win > 180.0 ? (uint64_t)(per_win - 180.0) : 0;
    printf("[STAGE 4] Target Bank0 duration=%.1f us -> Spread equal-rate spin=%llu ns/8-load\n",
           target_ns / 1000.0, (unsigned long long)w.pace_spin_ns);

    pthread_t th;
    pthread_create(&th, NULL, s4_worker_fn, &w);
    if (ctx->n_samebg >= 100) run_stage4_target(ctx, &w, "SameBG_OtherBank", ctx->same_bg, ctx->n_samebg);
    else printf("[STAGE 4] Skipping SameBG_OtherBank (%d addrs)\n", ctx->n_samebg);
    if (ctx->n_diffdcs >= 100) run_stage4_target(ctx, &w, "DiffDCS_Bank", ctx->diff_dcs, ctx->n_diffdcs);
    else printf("[STAGE 4] Skipping DiffDCS_Bank (%d addrs)\n", ctx->n_diffdcs);
    atomic_store_explicit(&w.cmd, 3, memory_order_release);
    pthread_join(th, NULL);
}
