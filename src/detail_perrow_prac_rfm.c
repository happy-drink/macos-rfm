#include "rfm_common.h"
#include <unistd.h>

static inline void dc_civac(void *p) {
    asm volatile("dc civac, %0" :: "r"(p) : "memory");
}
static inline uint64_t ldnp_u64(void *p) {
    uint64_t v0, v1;
    asm volatile("ldnp %0, %1, [%2]" : "=r"(v0), "=r"(v1) : "r"(p) : "memory");
    return v0 ^ v1;
}
static inline void stnp_u64(void *p, uint64_t a, uint64_t b) {
    asm volatile("stnp %0, %1, [%2]" :: "r"(a), "r"(b), "r"(p) : "memory");
}

static void check_row_span(RfmCtx *ctx) {
    uint64_t frq = 0;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    double vct_ns = 1e9 / (double)frq;
    double cut = ctx->ref_p50 * 1.32;
    printf("\n=== M0a: Verify Same-Row Span inside 16KB Page (cntfrq=%llu Hz, %.3f ns/vct, cut=%.1f ns) ===\n",
           (unsigned long long)frq, vct_ns, cut);
    const size_t offs[] = {256, 512, 1024, 2048, 4096, 8192, 12288};
    uint8_t *pA = ctx->bank0[0], *pB = ctx->bank0[1];
    double sbdr_ref = 0.0;
    for (int r = 0; r < 9; r++) {
        evict_all_caches(ctx->tbuf);
        warm_tlb(&pA, 1); warm_tlb(&pB, 1);
        sbdr_ref += (double)time_pair_cold(pA, pB) * ctx->ns_per_tick;
    }
    printf("  SBDR reference (bank0[0]+0, bank0[1]+0): avg=%.1f ns\n", sbdr_ref / 9.0);
    for (int oi = 0; oi < 7; oi++) {
        double ls_aa[9], ls_ab[9];
        for (int r = 0; r < 9; r++) {
            evict_all_caches(ctx->tbuf);
            uint8_t *q = pA + offs[oi];
            g_sink += *(volatile uint64_t *)(pA + 16000);
            warm_tlb(&pB, 1);
            asm volatile("dsb sy\n\tisb" ::: "memory");
            ls_aa[r] = (double)time_pair_cold(pA, q) * ctx->ns_per_tick;
        }
        for (int r = 0; r < 9; r++) {
            evict_all_caches(ctx->tbuf);
            uint8_t *q = pA + offs[oi];
            g_sink += *(volatile uint64_t *)(pA + 16000);
            warm_tlb(&pB, 1);
            asm volatile("dsb sy\n\tisb" ::: "memory");
            ls_ab[r] = (double)time_pair_cold(q, pB) * ctx->ns_per_tick;
        }
        qsort(ls_aa, 9, sizeof(double), cmp_dbl);
        qsort(ls_ab, 9, sizeof(double), cmp_dbl);
        printf("  off=%5zu: (pA+0,pA+off)=%5.1f ns | (pA+off,pB+0)=%5.1f ns -> %s\n",
               offs[oi], ls_aa[4], ls_ab[4],
               (ls_aa[4] < cut && ls_ab[4] > cut) ? "SAME-BANK SAME-ROW!" :
               (ls_ab[4] > cut ? "SAME-BANK DIFF-ROW" : "DIFF-BANK/DCS"));
    }
}

static int probe_flush_modes(RfmCtx *ctx) {
    printf("\n=== M0b: Verify Per-Line DRAM Bypass Modes (2000 ops on pA<->pB) ===\n");
    uint8_t *pA = ctx->bank0[2], *pB = ctx->bank0[3];
    const char *names[4] = {"clean_ld+civac", "dirty_st+civac", "ldnp+civac", "stnp+civac"};
    int best_mode = -1;
    double best_ras_ratio = 0.0;

    uint64_t frq = 0;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    double vct_ns = 1e9 / (double)frq;
    for (int m = 0; m < 4; m++) {
        evict_all_caches(ctx->tbuf);
        warm_tlb(&pA, 1); warm_tlb(&pB, 1);
        CFDictionaryRef s1 = ctx->amc.enabled ? amc_snap(&ctx->amc) : NULL;
        uint64_t t0 = rdcntvct();
        uint64_t acc = 0;
        for (int k = 0; k < 1000; k++) {
            uint8_t *a = pA, *b = pB;
            if (m == 0) {
                acc ^= *(volatile uint64_t *)a; dc_civac(a); asm volatile("dsb sy\n\tisb" ::: "memory");
                acc ^= *(volatile uint64_t *)b; dc_civac(b); asm volatile("dsb sy\n\tisb" ::: "memory");
            } else if (m == 1) {
                *(volatile uint64_t *)a = (uint64_t)k; dc_civac(a); asm volatile("dsb sy\n\tisb" ::: "memory");
                *(volatile uint64_t *)b = (uint64_t)k; dc_civac(b); asm volatile("dsb sy\n\tisb" ::: "memory");
            } else if (m == 2) {
                acc ^= ldnp_u64(a); dc_civac(a); asm volatile("dsb sy\n\tisb" ::: "memory");
                acc ^= ldnp_u64(b); dc_civac(b); asm volatile("dsb sy\n\tisb" ::: "memory");
            } else {
                stnp_u64(a, (uint64_t)k, ~((uint64_t)k)); dc_civac(a); asm volatile("dsb sy\n\tisb" ::: "memory");
                stnp_u64(b, (uint64_t)k, ~((uint64_t)k)); dc_civac(b); asm volatile("dsb sy\n\tisb" ::: "memory");
            }
        }
        uint64_t t1 = rdcntvct();
        CFDictionaryRef s2 = ctx->amc.enabled ? amc_snap(&ctx->amc) : NULL;
        g_sink += acc;
        double ns_op = (double)(t1 - t0) * vct_ns / 2000.0;
        if (s1 && s2) {
            AMCStats st = amc_diff(&ctx->amc, s1, s2);
            double rr = (double)st.dcs_ras / 2000.0;
            printf("  %-16s: %6.1f ns/op | DCS_RAS=%6lld (%.2f/op) DCS_CAS=%6lld RD=%lld WR=%lld\n",
                   names[m], ns_op, (long long)st.dcs_ras, rr, (long long)st.dcs_cas,
                   (long long)st.dcs_rd, (long long)st.dcs_wr);
            if (rr > best_ras_ratio) { best_ras_ratio = rr; best_mode = m; }
            CFRelease(s1); CFRelease(s2);
        } else {
            printf("  %-16s: %6.1f ns/op\n", names[m], ns_op);
            if (ns_op > 55.0 && best_mode < 0) best_mode = m;
        }
    }
    printf("  -> Selected mode=%d (%s, RAS/op=%.2f)\n",
           best_mode, best_mode >= 0 ? names[best_mode] : "none", best_ras_ratio);
    return (best_ras_ratio >= 0.70 || (!ctx->amc.enabled && best_mode >= 0)) ? best_mode : -1;
}

static void run_perrow_sweep(RfmCtx *ctx, int mode) {
    printf("\n=== M1: Per-Row Activation Hammering (PRAC / ABO / DRFM Probe) ===\n");
    const int k_sets[] = {2, 4, 8, 1024};
    const int N_OPS = 16384;
    double *step_ns = malloc((size_t)N_OPS * sizeof(double));
    double *sorted  = malloc((size_t)N_OPS * sizeof(double));
    double *spk_t   = malloc((size_t)N_OPS * sizeof(double));

    for (int si = 0; si < 4; si++) {
        int K = k_sets[si];
        if (K > ctx->n_b0) K = ctx->n_b0;
        evict_all_caches(ctx->tbuf);
        warm_tlb(ctx->bank0, K);
        CFDictionaryRef s1 = ctx->amc.enabled ? amc_snap(&ctx->amc) : NULL;
        uint64_t t_start = rdcntvct(), c0 = rdctr();
        uint64_t acc = 0;
        for (int i = 0; i < N_OPS; i++) {
            uint8_t *p = ctx->bank0[i % K];
            uint64_t a = rdctr();
            if (mode == 0) { acc ^= *(volatile uint64_t *)p; dc_civac(p); }
            else if (mode == 1) { *(volatile uint64_t *)p = (uint64_t)i; dc_civac(p); }
            else if (mode == 2) { acc ^= ldnp_u64(p); dc_civac(p); }
            else { stnp_u64(p, (uint64_t)i, ~(uint64_t)i); dc_civac(p); }
            asm volatile("dsb sy" ::: "memory");
            uint64_t b = rdctr();
            step_ns[i] = (double)(b - a);
        }
        uint64_t t_end = rdcntvct(), c1 = rdctr();
        CFDictionaryRef s2 = ctx->amc.enabled ? amc_snap(&ctx->amc) : NULL;
        g_sink += acc;
        double inst = (double)(t_end - t_start) / (double)(c1 - c0);
        double cum = 0.0;
        for (int i = 0; i < N_OPS; i++) { step_ns[i] *= inst; sorted[i] = step_ns[i]; }
        qsort(sorted, (size_t)N_OPS, sizeof(double), cmp_dbl);
        double p50 = sorted[N_OPS / 2];
        double thr = p50 + 95.0;
        int n_spk = 0;
        for (int i = 0; i < N_OPS; i++) {
            cum += step_ns[i];
            if (step_ns[i] > thr) spk_t[n_spk++] = cum;
        }
        double dt_med = 0.0;
        if (n_spk >= 3) {
            double *dts = malloc((size_t)(n_spk - 1) * sizeof(double));
            for (int i = 0; i < n_spk - 1; i++) dts[i] = (spk_t[i + 1] - spk_t[i]) / 1000.0;
            qsort(dts, (size_t)(n_spk - 1), sizeof(double), cmp_dbl);
            dt_med = dts[(n_spk - 1) / 2];
            free(dts);
        }
        double dur_us = (double)(t_end - t_start) / 1000.0;
        printf("  K=%4d rows (%5d ACT/row) | dur=%7.1f us (%5.1f ns/op) | p50=%5.1f p99=%5.1f p99.9=%6.1f max=%6.1f ns | spk=%3d (dt_p50=%.2f us)",
               K, N_OPS / K, dur_us, (double)(t_end - t_start) / N_OPS,
               p50, sorted[N_OPS * 99 / 100], sorted[N_OPS * 999 / 1000], sorted[N_OPS - 1],
               n_spk, dt_med);
        if (s1 && s2) {
            AMCStats st = amc_diff(&ctx->amc, s1, s2);
            printf(" | RAS=%lld (%.2f/op)", (long long)st.dcs_ras, (double)st.dcs_ras / N_OPS);
            CFRelease(s1); CFRelease(s2);
        }
        printf("\n");
    }
    free(step_ns); free(sorted); free(spk_t);
}

static void run_rowpress_probe(RfmCtx *ctx) {
    printf("\n=== N: RowPress Long-tRAS Hold + Row Switch Probe (Bank 0) ===\n");
    const int holds[] = {1, 4, 16, 48};
    const int REPS = 240;
    double sw_ns[240];
    for (int hi = 0; hi < 4; hi++) {
        int H = holds[hi];
        double hold_sum = 0.0;
        uint64_t frq = 0; asm volatile("mrs %0, cntfrq_el0" : "=r"(frq));
        double vct_ns = 1e9 / (double)frq;
        for (int r = 0; r < REPS; r++) {
            uint8_t *pA = ctx->bank0[(2 * r) % ctx->n_b0];
            uint8_t *pB = ctx->bank0[(2 * r + 1) % ctx->n_b0];
            if ((r % 32) == 0) evict_all_caches(ctx->tbuf);
            warm_tlb(&pA, 1); warm_tlb(&pB, 1);
            uint64_t t0 = rdcntvct(), acc = 0;
            for (int h = 0; h < H; h++) {
                size_t off = (size_t)((h * 256) & 0x3E00);
                acc ^= *(volatile uint64_t *)(pA + off);
                asm volatile("dsb sy" ::: "memory");
            }
            uint64_t t1 = rdcntvct();
            hold_sum += (double)(t1 - t0) * vct_ns;
            g_sink += acc;
            sw_ns[r] = (double)time_single_cold(pB) * ctx->ns_per_tick;
        }
        qsort(sw_ns, (size_t)REPS, sizeof(double), cmp_dbl);
        int spk = 0;
        for (int r = 0; r < REPS; r++) if (sw_ns[r] > sw_ns[REPS / 2] + 95.0) spk++;
        printf("  H=%2d lines (avg tRAS=%6.0f ns) -> switch B: p50=%5.1f p90=%5.1f p99=%6.1f max=%6.1f ns | spk=%2d/%d\n",
               H, hold_sum / REPS, sw_ns[REPS / 2], sw_ns[REPS * 9 / 10],
               sw_ns[REPS * 99 / 100], sw_ns[REPS - 1], spk, REPS);
    }
}

int main(int argc, char **argv) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    RfmCtx ctx; memset(&ctx, 0, sizeof(ctx));
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--ioreport") == 0) ctx.use_ioreport = 1;
    ctx.buf  = mmap(NULL, MAIN_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx.tbuf = mmap(NULL, TBUF_SZ,     PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx.tbuf[i] = (uint8_t)i;
    for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)((i >> 14) ^ 0x5A);
    if (ctx.use_ioreport) amc_init(&ctx.amc);
    pthread_t th = ctr_start();
    for (int w = 0; w < 10; w++) evict_all_caches(ctx.tbuf);
    ctx.ns_per_tick = ctr_calibrate(40000000ULL);
    if (run_stage0(&ctx) != 0) { fprintf(stderr, "Stage 0 failed\n"); return 1; }
    check_row_span(&ctx);
    int mode = probe_flush_modes(&ctx);
    if (mode >= 0) run_perrow_sweep(&ctx, mode);
    else printf("\n[M1 SKIPPED] No per-line flush mode bypassed SLC (RAS/op < 0.70); running cold multi-offset fallback.\n");
    run_rowpress_probe(&ctx);
    ctr_stop(th);
    return 0;
}
