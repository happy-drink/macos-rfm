#include "rfm_common.h"
#include <unistd.h>

typedef struct {
    uint8_t **pages;
    int n_pages;
    _Atomic int *go;
    _Atomic int *ready;
    _Atomic int *done;
    int is_observer;
    double *step_ticks;
    uint64_t t0, t1, c0, c1;
} BankWorker;

static void *worker_fn(void *arg) {
    BankWorker *w = (BankWorker *)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    warm_tlb(w->pages, w->n_pages);
    atomic_fetch_add_explicit(w->ready, 1, memory_order_release);
    while (!atomic_load_explicit(w->go, memory_order_acquire)) {}

    uint64_t acc = 0;
    if (w->is_observer) {
        w->t0 = rdcntvct(); w->c0 = rdctr();
        for (int i = 0; i < w->n_pages; i++) {
            volatile uint64_t *p = (volatile uint64_t *)w->pages[i];
            uint64_t a = rdctr();
            uint64_t v = *p;
            uint64_t dep = v;
            asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
            uint64_t b = rdctr();
            acc ^= v;
            w->step_ticks[i] = (double)(b - a);
        }
        w->t1 = rdcntvct(); w->c1 = rdctr();
    } else {
        w->t0 = rdcntvct();
        int i = 0;
        for (; i + 4 <= w->n_pages; i += 4) {
            uint64_t v0 = *(volatile uint64_t *)w->pages[i + 0];
            uint64_t v1 = *(volatile uint64_t *)w->pages[i + 1];
            uint64_t v2 = *(volatile uint64_t *)w->pages[i + 2];
            uint64_t v3 = *(volatile uint64_t *)w->pages[i + 3];
            acc ^= v0 ^ v1 ^ v2 ^ v3;
        }
        for (; i < w->n_pages; i++) acc ^= *(volatile uint64_t *)w->pages[i];
        acc = load_dep_barrier(acc);
        w->t1 = rdcntvct();
    }
    g_sink += acc;
    atomic_fetch_add_explicit(w->done, 1, memory_order_release);
    return NULL;
}

static int collect_bg0_four_banks(RfmCtx *ctx, uint8_t *banks[4][512], int counts[4]) {
    memset(counts, 0, 4 * sizeof(int));
    for (int i = 0; i < 512 && i < ctx->n_b0; i++) banks[0][counts[0]++] = ctx->bank0[i];

    // Pick 3 distinct same-BG bank seeds from ctx->same_bg
    uint8_t *seeds[3] = {NULL, NULL, NULL};
    int n_found = 0;
    double sbdr_cut = ctx->ref_p50 * 1.32;
    for (int i = 0; i < ctx->n_samebg && n_found < 3; i++) {
        uint8_t *cand = ctx->same_bg[i];
        int same_as_existing = 0;
        for (int b = 0; b < n_found; b++) {
            double ls[3];
            for (int r = 0; r < 3; r++) {
                evict_all_caches(ctx->tbuf);
                warm_tlb(&seeds[b], 1); warm_tlb(&cand, 1);
                ls[r] = (double)time_pair_cold(seeds[b], cand) * ctx->ns_per_tick;
            }
            qsort(ls, 3, sizeof(double), cmp_dbl);
            if (ls[1] > sbdr_cut) { same_as_existing = 1; break; }
        }
        if (!same_as_existing) {
            seeds[n_found] = cand;
            banks[n_found + 1][counts[n_found + 1]++] = cand;
            n_found++;
        }
    }
    // Expand each of the 3 same-BG banks to 256 cold pages by scanning ctx->buf
    const int TARGET = 256;
    const int BATCH = 48;
    uint8_t *cands[48];
    uint64_t tks[48];
    size_t scan_lim = MAIN_NPAGES - 256;
    for (int b = 0; b < n_found; b++) {
        uint8_t *sd = seeds[b];
        for (size_t pos = 500 + (size_t)b * 13; pos < scan_lim && counts[b + 1] < TARGET; ) {
            int cnt = 0;
            for (; cnt < BATCH && pos < scan_lim; pos += 17) {
                uint8_t *p = ctx->buf + pos * PAGE_SZ;
                if (p == sd) continue;
                cands[cnt++] = p;
            }
            evict_all_caches(ctx->tbuf);
            warm_tlb(&sd, 1); warm_tlb(cands, cnt);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int i = 0; i < cnt; i++) tks[i] = time_pair_cold(sd, cands[i]);
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double inst = (double)(v1 - v0) / (double)(c1 - c0);
            for (int i = 0; i < cnt && counts[b + 1] < TARGET; i++) {
                if ((double)tks[i] * inst > sbdr_cut) {
                    banks[b + 1][counts[b + 1]++] = cands[i];
                }
            }
        }
    }
    printf("[STAGE 0+] Same-BG/Same-DCS 4-Bank Pools: B0=%d, B1=%d, B2=%d, B3=%d pages\n",
           counts[0], counts[1], counts[2], counts[3]);
    return 1 + n_found;
}

int main(int argc, char **argv) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    RfmCtx ctx; memset(&ctx, 0, sizeof(ctx));
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--ioreport") == 0) ctx.use_ioreport = 1;
    ctx.buf  = mmap(NULL, MAIN_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx.tbuf = mmap(NULL, TBUF_SZ,     PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx.tbuf[i] = (uint8_t)i;
    for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)((i >> 14) ^ 0xA5);
    if (ctx.use_ioreport) amc_init(&ctx.amc);
    pthread_t th = ctr_start();
    for (int w = 0; w < 10; w++) evict_all_caches(ctx.tbuf);
    ctx.ns_per_tick = ctr_calibrate(40000000ULL);
    if (run_stage0(&ctx) != 0) { fprintf(stderr, "Stage 0 failed\n"); return 1; }

    static uint8_t *banks[4][512];
    int counts[4];
    int nbanks = collect_bg0_four_banks(&ctx, banks, counts);
    int n_use = counts[0];
    for (int b = 1; b < nbanks; b++) if (counts[b] < n_use) n_use = counts[b];
    if (n_use > 256) n_use = 256;
    if (n_use < 32) { fprintf(stderr, "Too few same-BG pages (%d)\n", n_use); return 1; }

    printf("\n=== O: Same-DCS Multi-Bank Simultaneous Saturation (N=%d cold rows/bank) ===\n", n_use);
    double step_ticks[512], sorted[512];

    for (int nth = 1; nth <= nbanks; nth++) {
        double dur_sum = 0, p50_sum = 0, p99_sum = 0, max_all = 0;
        int spk_tot = 0;
        int64_t ras_tot = 0;
        const int REPS = 6;
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx.tbuf);
            _Atomic int go = 0, ready = 0, done = 0;
            BankWorker ws[4]; pthread_t pts[4];
            for (int t = 0; t < nth; t++) {
                ws[t].pages = banks[t]; ws[t].n_pages = n_use;
                ws[t].go = &go; ws[t].ready = &ready; ws[t].done = &done;
                ws[t].is_observer = (t == 0);
                ws[t].step_ticks = step_ticks;
                if (t > 0) pthread_create(&pts[t], NULL, worker_fn, &ws[t]);
            }
            while (atomic_load_explicit(&ready, memory_order_acquire) < nth - 1) {}
            CFDictionaryRef s1 = ctx.amc.enabled ? amc_snap(&ctx.amc) : NULL;
            atomic_store_explicit(&go, 1, memory_order_release);
            worker_fn(&ws[0]);
            for (int t = 1; t < nth; t++) pthread_join(pts[t], NULL);
            CFDictionaryRef s2 = ctx.amc.enabled ? amc_snap(&ctx.amc) : NULL;
            if (s1 && s2) {
                AMCStats st = amc_diff(&ctx.amc, s1, s2);
                ras_tot += st.dcs_ras;
                CFRelease(s1); CFRelease(s2);
            }
            double inst = (double)(ws[0].t1 - ws[0].t0) / (double)(ws[0].c1 - ws[0].c0);
            for (int i = 0; i < n_use; i++) sorted[i] = step_ticks[i] * inst;
            qsort(sorted, (size_t)n_use, sizeof(double), cmp_dbl);
            dur_sum += (double)(ws[0].t1 - ws[0].t0) / 1000.0;
            p50_sum += sorted[n_use / 2];
            p99_sum += sorted[n_use * 99 / 100];
            if (sorted[n_use - 1] > max_all) max_all = sorted[n_use - 1];
            for (int i = 0; i < n_use; i++) if (sorted[i] > sorted[n_use / 2] + 95.0) spk_tot++;
        }
        double avg_dur = dur_sum / REPS;
        double avg_ras = (double)ras_tot / REPS;
        double act_per_39 = (double)(nth * n_use) * (3.9 / avg_dur);
        printf("  %d-Bank Same-DCS (%4d rows) | B0_dur=%6.1f us (%5.1f ns/act) | B0 p50=%5.1f p99=%6.1f max=%6.1f ns | spk=%4.1f/rep | DCS_RAS=%6.0f (~%5.1f B0..%d ACT/3.9us)\n",
               nth, nth * n_use, avg_dur, avg_dur * 1000.0 / n_use,
               p50_sum / REPS, p99_sum / REPS, max_all,
               (double)spk_tot / REPS, avg_ras, act_per_39, nth - 1);
    }
    ctr_stop(th);
    return 0;
}
