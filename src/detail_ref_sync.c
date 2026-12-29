#include "rfm_common.h"
#include <unistd.h>

// Experiment I: Dual-Thread Cross-Correlation of REFpb Timestamps
// Measures exact refresh architecture:
// - Bank0 vs Bank0 (sanity check: delta_t == 0!)
// - Bank0 vs SameBG_OtherBank (same DCS, same Bank Group, diff bank)
// - Bank0 vs DiffDCS_Bank (different DCS channel)
// Also measures exact tRFCpb stall amplitude distribution!

#define I_NPROBE 600
#define I_ROUNDS 25

typedef struct {
    RfmCtx *ctx;
    uint8_t **probes;
    int n_probe;
    _Atomic int cmd;   // 0=wait, 1=prep, 2=go, 3=exit
    _Atomic int ready;
    _Atomic int done;
    uint64_t spk_vct[64];
    double spk_amp[64];
    int n_spk;
} RefWorker;

static void record_spikes(uint8_t **probes, int n, uint64_t *spk_vct, double *spk_amp, int *n_spk) {
    uint64_t tk[I_NPROBE], vt[I_NPROBE];
    uint64_t v0 = rdcntvct(), c0 = rdctr();
    for (int i = 0; i < n; i++) {
        vt[i] = rdcntvct();
        uint64_t a = rdctr();
        volatile uint64_t *p = (volatile uint64_t *)probes[i];
        uint64_t v = *p, dep = v;
        asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
        uint64_t b = rdctr();
        g_sink += v;
        tk[i] = b - a;
    }
    uint64_t v1 = rdcntvct(), c1 = rdctr();
    double ins = (double)(v1 - v0) / (double)(c1 - c0);
    double ls[I_NPROBE], sr[I_NPROBE];
    for (int i = 0; i < n; i++) ls[i] = sr[i] = tk[i] * ins;
    qsort(sr, (size_t)n, sizeof(double), cmp_dbl);
    double p50 = sr[n / 2];
    int cnt = 0;
    for (int i = 0; i < n && cnt < 64; i++) {
        double ex = ls[i] - p50;
        if (ex > 85.0) {
            spk_vct[cnt] = vt[i];
            spk_amp[cnt] = ex;
            cnt++;
        }
    }
    *n_spk = cnt;
}

static void *ref_worker_fn(void *arg) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    RefWorker *w = (RefWorker *)arg;
    while (1) {
        int c;
        while ((c = atomic_load_explicit(&w->cmd, memory_order_acquire)) == 0) {}
        if (c == 3) break;
        if (c == 1) {
            evict_l1d_local(w->ctx->tbuf);
            warm_tlb(w->probes, w->n_probe);
            warm_ptrs(w->probes, w->n_probe);
            atomic_store_explicit(&w->ready, 1, memory_order_release);
            while (atomic_load_explicit(&w->cmd, memory_order_acquire) == 1) {}
        }
        if (atomic_load_explicit(&w->cmd, memory_order_acquire) == 2) {
            record_spikes(w->probes, w->n_probe, w->spk_vct, w->spk_amp, &w->n_spk);
            atomic_store_explicit(&w->done, 1, memory_order_release);
            while (atomic_load_explicit(&w->cmd, memory_order_acquire) == 2) {}
        }
    }
    return NULL;
}

static void run_xcorr(RfmCtx *ctx, RefWorker *w, const char *label,
                      uint8_t **p1, int n1, uint8_t **p2, int n2) {
    w->probes = p2; w->n_probe = n2;
    // Cross-correlation histogram: -4.0us .. +4.0us in 0.25us bins (32 bins)
    int hist[32] = {0};
    int tot1 = 0, tot2 = 0, exact_0 = 0;
    double amp_all[2048]; int n_amp = 0;

    for (int r = 0; r < I_ROUNDS; r++) {
        if ((r % 6) == 0) {
            ctr_pause(); usleep(40000); ctr_resume();
            for (int k = 0; k < 5; k++) evict_all_caches(ctx->tbuf);
        }
        evict_all_caches(ctx->tbuf);
        atomic_store(&w->ready, 0); atomic_store(&w->done, 0);
        atomic_store_explicit(&w->cmd, 1, memory_order_release);
        while (!atomic_load_explicit(&w->ready, memory_order_acquire)) {}
        warm_tlb(p1, n1); warm_ptrs(p1, n1);

        uint64_t s1[64]; double a1[64]; int ns1 = 0;
        atomic_store_explicit(&w->cmd, 2, memory_order_release);
        record_spikes(p1, n1, s1, a1, &ns1);
        while (!atomic_load_explicit(&w->done, memory_order_acquire)) {}
        atomic_store_explicit(&w->cmd, 0, memory_order_release);

        tot1 += ns1; tot2 += w->n_spk;
        for (int i = 0; i < ns1; i++) {
            if (n_amp < 2048) amp_all[n_amp++] = a1[i];
            for (int j = 0; j < w->n_spk; j++) {
                double dt_us = ((double)((int64_t)w->spk_vct[j] - (int64_t)s1[i])) / 1000.0;
                if (fabs(dt_us) < 0.25) exact_0++;
                int b = (int)floor((dt_us + 4.0) / 0.25);
                if (b >= 0 && b < 32) hist[b]++;
            }
        }
    }
    qsort(amp_all, (size_t)n_amp, sizeof(double), cmp_dbl);
    printf("\n[XCORR: %s] spikes(T1=%d, T2=%d) | |dt|<0.25us=%d\n", label, tot1, tot2, exact_0);
    if (n_amp > 10)
        printf("  T1 Spike Amplitude (+ns): p10=%.1f p25=%.1f p50=%.1f p75=%.1f p90=%.1f p95=%.1f\n",
               amp_all[n_amp*10/100], amp_all[n_amp*25/100], amp_all[n_amp*50/100],
               amp_all[n_amp*75/100], amp_all[n_amp*90/100], amp_all[n_amp*95/100]);
    printf("  Cross-corr dt = T2 - T1 (-4..+4us, 0.25us bins, peaks >= 6):\n   ");
    for (int b = 0; b < 32; b++) {
        if (hist[b] >= 6) {
            double lo = -4.0 + b * 0.25;
            printf(" [%+.2f,%+.2f):%d", lo, lo + 0.25, hist[b]);
        }
    }
    printf("\n");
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
    ctx.ns_per_tick = ctr_calibrate(40000000ULL);
    if (run_stage0(&ctx) != 0) return 1;
    fflush(stdout);

    RefWorker rw; memset(&rw, 0, sizeof(rw)); rw.ctx = &ctx;
    pthread_t wth; pthread_create(&wth, NULL, ref_worker_fn, &rw);

    int n_b = ctx.n_b0 / 2 < I_NPROBE ? ctx.n_b0 / 2 : I_NPROBE;
    run_xcorr(&ctx, &rw, "Bank0 vs Bank0 (Sanity)", ctx.bank0, n_b, ctx.bank0 + n_b, n_b);
    if (ctx.n_samebg >= 128)
        run_xcorr(&ctx, &rw, "Bank0 vs SameBG_OtherBank", ctx.bank0, n_b, ctx.same_bg, ctx.n_samebg);
    if (ctx.n_diffdcs >= 128)
        run_xcorr(&ctx, &rw, "Bank0 vs DiffDCS_Bank", ctx.bank0, n_b, ctx.diff_dcs, ctx.n_diffdcs);

    atomic_store_explicit(&rw.cmd, 3, memory_order_release);
    pthread_join(wth, NULL);
    ctr_stop(th);
    munmap(ctx.buf, MAIN_BUF_SZ); munmap(ctx.tbuf, TBUF_SZ);
    return 0;
}
