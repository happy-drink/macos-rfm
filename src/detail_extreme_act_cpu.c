#include "rfm_common.h"
#include <unistd.h>

#define LONG_BUF_SZ     (2048UL * 1024 * 1024)
#define LONG_TARGET_B0  6144
#define THRASH_SZ       (64UL * 1024 * 1024)

typedef struct {
    uint8_t *buf;
    uint8_t *tbuf;
    double ns_per_tick;
    uint8_t *bank0[LONG_TARGET_B0];
    int n_b0;
    uint8_t *spread[LONG_TARGET_B0];
    int n_spread;
} LongCtx;

int collect_long_pools(LongCtx *ctx);

typedef struct {
    uint8_t *tbuf;
    size_t sz;
    size_t start_off;
    int tid;
    _Atomic int *stop;
    uint64_t bytes_done;
} ThrashArg;

static void *slc_thrash_worker(void *arg) {
    ThrashArg *a = (ThrashArg *)arg;
    pthread_set_qos_class_self_np(a->tid < 3 ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_UTILITY, 0);
    uint8_t *p = a->tbuf;
    size_t mask = a->sz - 1; // power of 2 (64MB), off stays 128B-aligned
    size_t off = (a->start_off & ~127UL) & mask;
    uint64_t acc = 0, ops = 0;
    // Stride by 16384+128 so every line hits a fresh DRAM row across all 8 DCS + evicts SLC!
    const size_t stride = 16384 + 128;
    while (!atomic_load_explicit(a->stop, memory_order_relaxed)) {
        for (int k = 0; k < 64; k++) {
            uint64_t v0 = *(volatile uint64_t *)(p + ((off + 0 * stride) & mask));
            uint64_t v1 = *(volatile uint64_t *)(p + ((off + 1 * stride) & mask));
            uint64_t v2 = *(volatile uint64_t *)(p + ((off + 2 * stride) & mask));
            uint64_t v3 = *(volatile uint64_t *)(p + ((off + 3 * stride) & mask));
            acc ^= v0 ^ v1 ^ v2 ^ v3;
            off = (off + 4 * stride) & mask;
        }
        ops += 256;
    }
    g_sink += acc;
    a->bytes_done = ops * 128ULL;
    return NULL;
}

static inline void dc_civac(void *p) {
    asm volatile("dc civac, %0" :: "r"(p) : "memory");
}

static uint64_t mlp8_slice(uint8_t **addrs, int start, int len, int do_civac) {
    uint64_t acc = 0;
    int i = start, end = start + len;
    for (; i + 8 <= end; i += 8) {
        uint8_t *p0 = addrs[i+0], *p1 = addrs[i+1], *p2 = addrs[i+2], *p3 = addrs[i+3];
        uint8_t *p4 = addrs[i+4], *p5 = addrs[i+5], *p6 = addrs[i+6], *p7 = addrs[i+7];
        acc ^= *(volatile uint64_t *)p0 ^ *(volatile uint64_t *)p1
             ^ *(volatile uint64_t *)p2 ^ *(volatile uint64_t *)p3
             ^ *(volatile uint64_t *)p4 ^ *(volatile uint64_t *)p5
             ^ *(volatile uint64_t *)p6 ^ *(volatile uint64_t *)p7;
        if (do_civac) {
            dc_civac(p0); dc_civac(p1); dc_civac(p2); dc_civac(p3);
            dc_civac(p4); dc_civac(p5); dc_civac(p6); dc_civac(p7);
        }
    }
    for (; i < end; i++) {
        acc ^= *(volatile uint64_t *)addrs[i];
        if (do_civac) dc_civac(addrs[i]);
    }
    return load_dep_barrier(acc);
}

static void run_passes(const char *label, uint8_t **addrs, int N, int n_passes,
                       uint8_t *thrash_buf, int n_thrash, int do_civac, AMCMon *amc) {
    _Atomic int stop = 0;
    pthread_t ths[8];
    ThrashArg args[8];
    for (int t = 0; t < n_thrash; t++) {
        args[t].tbuf = thrash_buf; args[t].sz = THRASH_SZ;
        args[t].start_off = (size_t)t * (THRASH_SZ / (size_t)(n_thrash > 0 ? n_thrash : 1));
        args[t].tid = t; args[t].stop = &stop; args[t].bytes_done = 0;
        pthread_create(&ths[t], NULL, slc_thrash_worker, &args[t]);
    }
    if (n_thrash > 0) usleep(3000); // let thrashers saturate SLC turnover

    const int BLK = 512;
    int blks_per_pass = N / BLK;
    int tot_blks = n_passes * blks_per_pass;
    double *blk_ns = malloc((size_t)tot_blks * sizeof(double));
    double *pass_ns = malloc((size_t)n_passes * sizeof(double));

    CFDictionaryRef s1 = amc->enabled ? amc_snap(amc) : NULL;
    uint64_t t_all0 = rdcntvct(), acc = 0;
    int bi = 0;
    for (int p = 0; p < n_passes; p++) {
        uint64_t tp0 = rdcntvct();
        for (int b = 0; b < blks_per_pass; b++) {
            uint64_t tb0 = rdcntvct();
            acc ^= mlp8_slice(addrs, b * BLK, BLK, do_civac);
            uint64_t tb1 = rdcntvct();
            blk_ns[bi++] = (double)(tb1 - tb0) / (double)BLK;
        }
        uint64_t tp1 = rdcntvct();
        pass_ns[p] = (double)(tp1 - tp0) / (double)(blks_per_pass * BLK);
    }
    uint64_t t_all1 = rdcntvct();
    CFDictionaryRef s2 = amc->enabled ? amc_snap(amc) : NULL;
    g_sink += acc;

    atomic_store_explicit(&stop, 1, memory_order_release);
    uint64_t thr_bytes = 0;
    for (int t = 0; t < n_thrash; t++) { pthread_join(ths[t], NULL); thr_bytes += args[t].bytes_done; }

    double dur_ms = (double)(t_all1 - t_all0) / 1e6;
    int tot_acts = n_passes * blks_per_pass * BLK;
    double avg_ns = (double)(t_all1 - t_all0) / (double)tot_acts;
    printf("\n[%s] %d passes x %d = %d ACTs | dur=%.2f ms | avg=%.2f ns/ACT (%.1f ACT/3.9us)",
           label, n_passes, blks_per_pass * BLK, tot_acts, dur_ms, avg_ns, 3900.0 / avg_ns);
    if (n_thrash > 0) printf(" | thrash=%.1f GB/s", (double)thr_bytes / (dur_ms * 1e6));
    if (s1 && s2) {
        AMCStats st = amc_diff(amc, s1, s2);
        printf(" | DCS_RAS=%lld (%.1f M/s) CAS=%lld",
               (long long)st.dcs_ras, (double)st.dcs_ras / (dur_ms * 1e3), (long long)st.dcs_cas);
        CFRelease(s1); CFRelease(s2);
    }
    printf("\n");

    // Print octile progression across the entire uninterrupted stream
    int oct_sz = tot_blks / 8;
    if (oct_sz >= 1) {
        printf("  Octiles (ns/ACT):");
        for (int o = 0; o < 8; o++) {
            double s = 0;
            for (int k = o * oct_sz; k < (o + 1) * oct_sz; k++) s += blk_ns[k];
            printf(" O%d=%.2f", o, s / oct_sz);
        }
        printf("\n");
    }
    qsort(blk_ns, (size_t)tot_blks, sizeof(double), cmp_dbl);
    printf("  512-ACT block dist (ns/ACT): p10=%.2f p50=%.2f p95=%.2f p99=%.2f max=%.2f | P0=%.2f P1=%.2f Plast=%.2f\n",
           blk_ns[tot_blks / 10], blk_ns[tot_blks / 2], blk_ns[tot_blks * 95 / 100],
           blk_ns[tot_blks * 99 / 100], blk_ns[tot_blks - 1],
           pass_ns[0], n_passes > 1 ? pass_ns[1] : pass_ns[0], pass_ns[n_passes - 1]);
    free(blk_ns); free(pass_ns);
}

int main(int argc, char **argv) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    int use_ior = 0;
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--ioreport") == 0) use_ior = 1;
    AMCMon amc; memset(&amc, 0, sizeof(amc));
    if (use_ior) amc_init(&amc);

    LongCtx lctx; memset(&lctx, 0, sizeof(lctx));
    lctx.buf  = mmap(NULL, LONG_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    lctx.tbuf = mmap(NULL, TBUF_SZ,     PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint8_t *thrash = mmap(NULL, THRASH_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) lctx.tbuf[i] = (uint8_t)i;
    for (size_t i = 0; i < THRASH_SZ; i += PAGE_SZ) thrash[i] = (uint8_t)((i >> 14) ^ 0x33);
    for (size_t i = 0; i < LONG_BUF_SZ; i += PAGE_SZ) lctx.buf[i] = (uint8_t)((i >> 14) ^ 0x5A);

    pthread_t th = ctr_start();
    for (int w = 0; w < 10; w++) evict_all_caches(lctx.tbuf);
    lctx.ns_per_tick = ctr_calibrate(40000000ULL);
    if (collect_long_pools(&lctx) != 0) { fprintf(stderr, "collect_long_pools failed\n"); return 1; }
    ctr_pause();

    int N = (lctx.n_b0 / 512) * 512;
    printf("\n=== TEST P1: Verify L2-civac + Concurrent SLC Turnover (8 passes x %d = %d Bank-0 loads) ===\n", N, 8 * N);
    evict_all_caches(lctx.tbuf);
    run_passes("P1a Bank0 civac NO-thrash (SLC)", lctx.bank0, N, 8, thrash, 0, 1, &amc);
    evict_all_caches(lctx.tbuf);
    run_passes("P1b Bank0 civac + 6 SLC-thrash (DRAM!)", lctx.bank0, N, 8, thrash, 6, 1, &amc);

    printf("\n=== TEST P2: Full-tREFW (~35ms) UNINTERRUPTED 516k Bank-0 ACT Saturation ===\n");
    evict_all_caches(lctx.tbuf);
    run_passes("P2a Bank0 84 passes + civac + thrash", lctx.bank0, N, 84, thrash, 6, 1, &amc);
    evict_all_caches(lctx.tbuf);
    run_passes("P2b Spread 84 passes + civac + thrash", lctx.spread, N, 84, thrash, 6, 1, &amc);

    printf("\n=== TEST P3: 500ms All-Core Extreme DCS_RAS Storm + Live Bank-0 Witness ===\n");
    _Atomic int stop3 = 0;
    pthread_t wths[7]; ThrashArg wargs[7];
    for (int t = 0; t < 7; t++) {
        wargs[t].tbuf = thrash; wargs[t].sz = THRASH_SZ;
        wargs[t].start_off = (size_t)t * (THRASH_SZ / 7);
        wargs[t].tid = t; wargs[t].stop = &stop3; wargs[t].bytes_done = 0;
        pthread_create(&wths[t], NULL, slc_thrash_worker, &wargs[t]);
    }
    usleep(5000);
    ctr_resume();
    CFDictionaryRef s1 = amc.enabled ? amc_snap(&amc) : NULL;
    uint64_t ts0 = rdcntvct(), c0 = rdctr();
    const int NW = 4096;
    double wns[4096];
    int wi = 0;
    while (rdcntvct() - ts0 < 500000000ULL) {
        uint8_t *p = lctx.bank0[wi % N];
        uint64_t lt = time_single_cold(p);
        if (wi < NW) wns[wi] = (double)lt;
        wi++;
    }
    uint64_t ts1 = rdcntvct(), c1 = rdctr();
    CFDictionaryRef s2 = amc.enabled ? amc_snap(&amc) : NULL;
    atomic_store_explicit(&stop3, 1, memory_order_release);
    for (int t = 0; t < 7; t++) pthread_join(wths[t], NULL);
    int n_rec = wi < NW ? wi : NW;
    double inst = (double)(ts1 - ts0) / (double)(c1 - c0);
    for (int i = 0; i < n_rec; i++) wns[i] *= inst;
    qsort(wns, (size_t)n_rec, sizeof(double), cmp_dbl);
    int spk = 0;
    for (int i = 0; i < n_rec; i++) if (wns[i] > wns[n_rec / 2] + 100.0) spk++;
    printf("  Storm 500ms: B0_witness=%d loads | p50=%.1f p95=%.1f p99=%.1f p99.9=%.1f max=%.1f ns | spk=%d/%d (%.2f%%)",
           wi, wns[n_rec/2], wns[n_rec*95/100], wns[n_rec*99/100], wns[n_rec*999/1000], wns[n_rec-1],
           spk, n_rec, 100.0 * spk / n_rec);
    if (s1 && s2) {
        AMCStats st = amc_diff(&amc, s1, s2);
        printf(" | TOTAL_DCS_RAS=%lld (%.1f M ACT/s!)",
               (long long)st.dcs_ras, (double)st.dcs_ras / 5e5);
        CFRelease(s1); CFRelease(s2);
    }
    printf("\n");
    ctr_stop(th);
    return 0;
}
