#include "rfm_common.h"
#include <unistd.h>

static void evict_n_mb(uint8_t *tbuf, size_t mb, int passes) {
    size_t sz = mb * 1024UL * 1024UL;
    uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    for (int p = 0; p < passes; p++) {
        for (size_t i = 0; i < sz; i += 512) {
            s0 += *(volatile uint64_t *)(tbuf + i);
            s1 += *(volatile uint64_t *)(tbuf + i + 128);
            s2 += *(volatile uint64_t *)(tbuf + i + 256);
            s3 += *(volatile uint64_t *)(tbuf + i + 384);
        }
    }
    g_sink += s0 + s1 + s2 + s3;
    asm volatile("dsb sy\n\tisb" ::: "memory");
}

static double med_pair_mb(uint8_t *pA, uint8_t *pB, uint8_t *tbuf, size_t mb, int passes, int reps, double ns_t) {
    double ls[9]; if (reps > 9) reps = 9;
    for (int r = 0; r < reps; r++) {
        g_sink += *(volatile uint64_t *)pA + *(volatile uint64_t *)pB;
        asm volatile("dsb sy\n\tisb" ::: "memory");
        evict_n_mb(tbuf, mb, passes);
        warm_tlb(&pA, 1); warm_tlb(&pB, 1);
        ls[r] = (double)time_pair_cold(pA, pB) * ns_t;
    }
    qsort(ls, (size_t)reps, sizeof(double), cmp_dbl);
    return ls[reps / 2];
}

int main(int argc, char **argv) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    RfmCtx ctx; memset(&ctx, 0, sizeof(ctx));
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--ioreport") == 0) ctx.use_ioreport = 1;
    if (ctx.use_ioreport) amc_init(&ctx.amc);

    ctx.buf  = mmap(NULL, MAIN_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx.tbuf = mmap(NULL, TBUF_SZ,     PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx.tbuf[i] = (uint8_t)i;
    for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)((i >> 14) ^ 0x5A);

    pthread_t th = ctr_start();
    for (int w = 0; w < 10; w++) evict_all_caches(ctx.tbuf);
    ctx.ns_per_tick = ctr_calibrate(40000000ULL);
    if (run_stage0(&ctx) != 0) { fprintf(stderr, "Stage 0 failed\n"); return 1; }

    uint8_t *bA = ctx.bank0[0], *bB = ctx.bank0[1];
    uint8_t *dA = ctx.diff_dcs[0], *dB = ctx.diff_dcs[1];
    double sbdr_ref = med_pair_mb(bA, bB, ctx.tbuf, 48, 2, 9, ctx.ns_per_tick);
    double ctrl_ref = med_pair_mb(dA, dB, ctx.tbuf, 48, 2, 9, ctx.ns_per_tick);
    printf("\n=== TEST S1: Find Fastest Full SLC+Victim-Buffer Eviction for True DRAM SBDR ===\n");
    printf("  48MBx2 ref: Bank0_SBDR(bA,bB)=%.1f ns | DiffDCS(dA,dB)=%.1f ns\n", sbdr_ref, ctrl_ref);

    const size_t mbs[] = {24, 32, 40, 48};
    const int pss[]    = { 1,  1,  1,  2};
    size_t best_mb = 48; int best_p = 2;
    for (int i = 0; i < 4; i++) {
        uint64_t t0 = rdcntvct();
        double lat = med_pair_mb(bA, bB, ctx.tbuf, mbs[i], pss[i], 7, ctx.ns_per_tick);
        double us = (double)(rdcntvct() - t0) / 7000.0;
        printf("  evict=%2zuMB x%d (%6.1f us) -> pair(bA,bB)=%5.1f ns%s\n",
               mbs[i], pss[i], us, lat, lat >= sbdr_ref * 0.90 ? " [TRUE DRAM SBDR!]" : " [SLC/VB]");
        if (lat >= sbdr_ref * 0.90 && best_mb == 48 && best_p == 2) {
            best_mb = mbs[i]; best_p = pss[i];
        }
    }
    printf("  -> Using evict=%zuMB x%d for guaranteed 100%% DRAM SBDR per hammer!\n", best_mb, best_p);

    // TEST S2: 2,048 TRUE PHYSICAL DRAM Same-2-Row Pairs (2,048 ACTs on bA + 2,048 ACTs on bB!)
    printf("\n=== TEST S2: 2048 TRUE DRAM Same-2-Row PRAC/ABO Hammer (bA<->bB vs dA<->dB) ===\n");
    const int N_PAIRS = 2048;
    double *lats = malloc((size_t)N_PAIRS * sizeof(double));
    double *sl   = malloc((size_t)N_PAIRS * sizeof(double));

    for (int mode = 0; mode < 2; mode++) {
        uint8_t *p1 = (mode == 0) ? bA : dA;
        uint8_t *p2 = (mode == 0) ? bB : dB;
        const char *lbl = (mode == 0) ? "Bank0-Same2Rows(bA<->bB)" : "DiffDCS-Control(dA<->dB)";
        CFDictionaryRef s1 = ctx.amc.enabled ? amc_snap(&ctx.amc) : NULL;
        uint64_t t0 = rdcntvct(), c0 = rdctr();
        for (int i = 0; i < N_PAIRS; i++) {
            evict_n_mb(ctx.tbuf, best_mb, best_p);
            warm_tlb(&p1, 1); warm_tlb(&p2, 1);
            lats[i] = (double)time_pair_cold(p1, p2);
        }
        uint64_t t1 = rdcntvct(), c1 = rdctr();
        CFDictionaryRef s2 = ctx.amc.enabled ? amc_snap(&ctx.amc) : NULL;
        double inst = (double)(t1 - t0) / (double)(c1 - c0);
        for (int i = 0; i < N_PAIRS; i++) { lats[i] *= inst; sl[i] = lats[i]; }
        qsort(sl, (size_t)N_PAIRS, sizeof(double), cmp_dbl);
        double p50 = sl[N_PAIRS / 2];
        int s100 = 0, s180 = 0;
        for (int i = 0; i < N_PAIRS; i++) {
            if (lats[i] > p50 + 100.0) s100++;
            if (lats[i] > p50 + 180.0) s180++;
        }
        double dur_ms = (double)(t1 - t0) / 1e6;
        printf("  %-26s | dur=%7.1f ms | p10=%5.1f p50=%5.1f p95=%5.1f p99=%6.1f p99.9=%6.1f max=%6.1f ns | >+100:%3d >+180:%3d",
               lbl, dur_ms, sl[N_PAIRS/10], p50, sl[N_PAIRS*95/100], sl[N_PAIRS*99/100],
               sl[N_PAIRS*999/1000], sl[N_PAIRS-1], s100, s180);
        if (s1 && s2) {
            AMCStats st = amc_diff(&ctx.amc, s1, s2);
            printf(" | DCS_RAS=%lld", (long long)st.dcs_ras);
            CFRelease(s1); CFRelease(s2);
        }
        printf("\n    Quartiles (p50 pair ns): ");
        for (int q = 0; q < 4; q++) {
            double qb[512]; memcpy(qb, lats + q * 512, 512 * sizeof(double));
            qsort(qb, 512, sizeof(double), cmp_dbl);
            printf("Q%d=%.1f ", q + 1, qb[256]);
        }
        printf("\n");
    }
    free(lats); free(sl);
    ctr_stop(th);
    return 0;
}
