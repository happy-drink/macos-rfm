#include "rfm_common.h"
#include <unistd.h>

// Experiment H:
// H1: Row-buffer policy (SBSR vs SBDR vs DiffBank) & Open-Page timeout sweep
// H2: Fine N=8..160 (step 8) shuffled Bank-0 micro-sweep (explain N=32..64 76->64ns/ACT)
// H3: Differential IOReport DCS RAS/CAS verification (SBSR vs SBDR vs Spread)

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

static void cool_f6(uint8_t *tbuf) {
    ctr_pause(); usleep(60000); ctr_resume();
    for (int w = 0; w < 6; w++) evict_all_caches(tbuf);
}

// H1: Measure Same-Bank Same-Row (addr, addr+128) vs Diff-Bank (addr, addr+256) vs SBDR
static void run_h1_row_policy(RfmCtx *ctx) {
    printf("\n================ H1: Row-Buffer Policy & Open-Page Timeout ================\n");
    const int N = 128;
    uint8_t *a[N], *b_sbsr[N], *b_adj256[N], *b_sbdr[N];
    for (int i = 0; i < N; i++) {
        // Align to 256B chunk boundary so +0 and +128 are inside the EXACT SAME 256B chunk!
        uintptr_t base = (uintptr_t)ctx->bank0[i] & ~255UL;
        a[i]        = (uint8_t *)base;
        b_sbsr[i]   = (uint8_t *)(base + 128);
        b_adj256[i] = (uint8_t *)(base + 256);
        b_sbdr[i]   = ctx->bank0[N + i];
    }

    // Part A: Concurrent pair latencies
    const char *pnames[3] = {"SBSR (+0,+128 same 256B)", "Adj256 (+0,+256 diff bank)", "SBDR (same bank diff row)"};
    uint8_t **bsets[3] = {b_sbsr, b_adj256, b_sbdr};
    printf("  [Part A: Concurrent Pair Latency (N=%d pairs)]\n", N);
    for (int s = 0; s < 3; s++) {
        double ls[N]; uint64_t tk[N];
        evict_all_caches(ctx->tbuf); warm_tlb(a, N); warm_tlb(bsets[s], N);
        uint64_t v0 = rdcntvct(), c0 = rdctr();
        for (int i = 0; i < N; i++) tk[i] = time_pair_cold(a[i], bsets[s][i]);
        uint64_t v1 = rdcntvct(), c1 = rdctr();
        double ins = (double)(v1 - v0) / (double)(c1 - c0);
        for (int i = 0; i < N; i++) ls[i] = tk[i] * ins;
        qsort(ls, N, sizeof(double), cmp_dbl);
        printf("    %-28s: p10=%5.1f  p50=%5.1f  p90=%5.1f ns\n",
               pnames[s], ls[N/10], ls[N/2], ls[N*9/10]);
    }

    // Part B: Open-Page Timeout Sweep!
    // Read a[i] (opens row R in Bank 0), wait T_idle, then time cold read of b_sbsr[i] (+128) vs b_sbdr[i] (diff row)!
    const uint64_t gaps[] = {0, 40, 80, 150, 300, 600, 1200, 2500, 5000};
    const int nG = (int)(sizeof(gaps) / sizeof(gaps[0]));
    printf("\n  [Part B: Open-Page Timeout Sweep (read a[i] -> spin Gap -> time 2nd cold load)]\n");
    printf("    %7s | %8s %8s | %8s %8s | %8s\n",
           "Gap_ns", "SBSR_p10", "SBSR_p50", "SBDR_p10", "SBDR_p50", "SBDR-SBSR");
    for (int gi = 0; gi < nG; gi++) {
        if ((gi % 3) == 0) cool_f6(ctx->tbuf);
        double l_hit[N], l_conf[N];
        uint64_t tk_h[N], tk_c[N];

        evict_all_caches(ctx->tbuf); warm_tlb(a, N); warm_tlb(b_sbsr, N);
        uint64_t v0 = rdcntvct(), c0 = rdctr();
        for (int i = 0; i < N; i++) {
            uint64_t v = *(volatile uint64_t *)a[i];
            g_sink += load_dep_barrier(v);
            if (gaps[gi] > 0) spin_ns(gaps[gi]);
            tk_h[i] = time_single_cold(b_sbsr[i]);
        }
        uint64_t v1 = rdcntvct(), c1 = rdctr();
        double ins_h = (double)(v1 - v0) / (double)(c1 - c0);

        evict_all_caches(ctx->tbuf); warm_tlb(a, N); warm_tlb(b_sbdr, N);
        v0 = rdcntvct(); c0 = rdctr();
        for (int i = 0; i < N; i++) {
            uint64_t v = *(volatile uint64_t *)a[i];
            g_sink += load_dep_barrier(v);
            if (gaps[gi] > 0) spin_ns(gaps[gi]);
            tk_c[i] = time_single_cold(b_sbdr[i]);
        }
        v1 = rdcntvct(); c1 = rdctr();
        double ins_c = (double)(v1 - v0) / (double)(c1 - c0);

        for (int i = 0; i < N; i++) { l_hit[i] = tk_h[i] * ins_h; l_conf[i] = tk_c[i] * ins_c; }
        qsort(l_hit, N, sizeof(double), cmp_dbl);
        qsort(l_conf, N, sizeof(double), cmp_dbl);
        printf("    %7llu | %8.1f %8.1f | %8.1f %8.1f | %+8.1f\n",
               (unsigned long long)gaps[gi], l_hit[N/10], l_hit[N/2],
               l_conf[N/10], l_conf[N/2], l_conf[N/2] - l_hit[N/2]);
    }
}

// H2: Fine N=8..160 (step 8) shuffled Bank-0 micro-sweep
static void run_h2_fine_knee(RfmCtx *ctx) {
    ctr_pause();
    printf("\n================ H2: Fine N=8..160 Shuffled Bank0 Micro-Sweep (25 reps) ================\n");
    printf("  %4s | %7s %7s | %7s | %7s\n", "N", "T_p10us", "T_p50us", "ns/ACT", "dT/dN");
    uint8_t *shuf[256];
    uint64_t rng = 0x9876543210fedcbaULL;
    double prev_p50 = 0.0;
    const int REPS = 25;
    for (int N = 8; N <= 160; N += 8) {
        double ts[REPS];
        for (int r = 0; r < REPS; r++) {
            // Draw N shuffled entries from bank0[0..ctx->n_b0-1]
            for (int i = 0; i < N; i++) {
                rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
                shuf[i] = ctx->bank0[(r * 13 + i * 7) % ctx->n_b0];
            }
            evict_all_caches(ctx->tbuf); warm_tlb(shuf, N); warm_ptrs(shuf, N);
            ts[r] = (double)burst_rd(shuf, N);
        }
        qsort(ts, REPS, sizeof(double), cmp_dbl);
        double p10 = ts[REPS / 10], p50 = ts[REPS / 2];
        double dtdn = (N > 8) ? (p50 - prev_p50) / 8.0 : (p50 / N);
        printf("  %4d | %7.2f %7.2f | %7.2f | %7.2f\n", N, p10/1000.0, p50/1000.0, p50/N, dtdn);
        prev_p50 = p50;
    }
    ctr_resume();
}

// H3: Differential IOReport (50 repeats minus 50 evict-only baseline!) for exact RAS/CAS per load
static void run_h3_amc_diff(RfmCtx *ctx) {
    if (!ctx->amc.enabled) return;
    ctr_pause();
    printf("\n================ H3: Differential IOReport RAS/CAS Verification (50 reps) ================\n");
    const int REPS = 50, N = 512;
    uint8_t *sbsr_list[N];
    for (int i = 0; i < N / 2; i++) {
        uintptr_t base = (uintptr_t)ctx->bank0[i] & ~255UL;
        sbsr_list[2*i]   = (uint8_t *)base;
        sbsr_list[2*i+1] = (uint8_t *)(base + 128);
    }

    // Mode 0: Evict+TLB only (baseline), 1: +SBSR(512), 2: +SBDR(512), 3: +Spread(512)
    const char *mnames[4] = {"Baseline(evict only)", "SBSR(256 rows x2)", "SBDR(512 B0 rows)", "Spread(512 banks)"};
    AMCStats st[4];
    for (int m = 0; m < 4; m++) {
        usleep(40000);
        CFDictionaryRef s1 = amc_snap(&ctx->amc);
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf);
            if (m == 0) { warm_tlb(ctx->bank0, N); }
            else if (m == 1) { warm_tlb(sbsr_list, N); (void)burst_rd(sbsr_list, N); }
            else if (m == 2) { warm_tlb(ctx->bank0, N); (void)burst_rd(ctx->bank0, N); }
            else { warm_tlb(ctx->spread, N); (void)burst_rd(ctx->spread, N); }
        }
        CFDictionaryRef s2 = amc_snap(&ctx->amc);
        st[m] = amc_diff(&ctx->amc, s1, s2);
        CFRelease(s1); CFRelease(s2);
        printf("  %-22s: tot_RAS=%8lld tot_CAS=%8lld | dRAS/load=%+6.2f  dCAS/load=%+6.2f\n",
               mnames[m], st[m].dcs_ras, st[m].dcs_cas,
               m ? (double)(st[m].dcs_ras - st[0].dcs_ras) / (REPS * N) : 0.0,
               m ? (double)(st[m].dcs_cas - st[0].dcs_cas) / (REPS * N) : 0.0);
    }
    ctr_resume();
}

int main(int argc, char **argv) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    RfmCtx ctx; memset(&ctx, 0, sizeof(ctx));
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--ioreport") == 0) ctx.use_ioreport = 1;
    if (ctx.use_ioreport) amc_init(&ctx.amc);

    ctx.tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx.buf  = mmap(NULL, MAIN_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx.tbuf[i] = (uint8_t)(i >> 14);
    for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)((i >> 14) ^ 0xA5);

    pthread_t th = ctr_start();
    for (int w = 0; w < 15; w++) evict_all_caches(ctx.tbuf);
    ctx.ns_per_tick = ctr_calibrate(40000000ULL);
    if (run_stage0(&ctx) != 0) return 1;
    fflush(stdout);
    cool_f6(ctx.tbuf); run_h1_row_policy(&ctx); fflush(stdout);
    cool_f6(ctx.tbuf); run_h2_fine_knee(&ctx);  fflush(stdout);
    run_h3_amc_diff(&ctx); fflush(stdout);
    ctr_stop(th);
    munmap(ctx.buf, MAIN_BUF_SZ); munmap(ctx.tbuf, TBUF_SZ);
    return 0;
}
