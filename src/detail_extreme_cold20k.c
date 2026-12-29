#include "rfm_common.h"
#include <unistd.h>

#define BIG_BUF_SZ     (3072UL * 1024 * 1024)
#define BIG_NPAGES     (BIG_BUF_SZ / PAGE_SZ)
#define BIG_SCAN_LIM   175003UL
#define BIG_TARGET_B0  16384

static uint64_t g_brng = 0x9e3779b97f4a7c15ULL;

static uint64_t med_u64_b(uint64_t *arr, int n) {
    uint64_t tmp[512];
    int m = n < 512 ? n : 512;
    memcpy(tmp, arr, (size_t)m * sizeof(uint64_t));
    qsort(tmp, (size_t)m, sizeof(uint64_t), cmp_u64);
    return tmp[m / 2];
}

static void pick_ctrl_b(uint8_t *buf, uint8_t *used, uint8_t **ca, uint8_t **cb) {
    for (int i = 0; i < 16; i++) {
        g_brng ^= g_brng << 13; g_brng ^= g_brng >> 7; g_brng ^= g_brng << 17;
        size_t pa = BIG_NPAGES - 16000 + (g_brng % 16000);
        g_brng ^= g_brng << 13; g_brng ^= g_brng >> 7; g_brng ^= g_brng << 17;
        size_t pb = BIG_NPAGES - 16000 + (g_brng % 16000);
        if (pb == pa) pb = BIG_NPAGES - 16000 + ((pa + 7919) % 16000);
        used[pa] = used[pb] = 5;
        ca[i] = buf + pa * PAGE_SZ + ((g_brng & 3) * 0x1000);
        cb[i] = buf + pb * PAGE_SZ + (((g_brng >> 2) & 3) * 0x1000);
    }
}

static void cool_f6_b(uint8_t *tbuf) {
    ctr_pause(); usleep(60000); ctr_resume();
    for (int w = 0; w < 6; w++) evict_all_caches(tbuf);
}

static uint64_t burst_mlp8(uint8_t **addrs, int start, int len) {
    uint64_t acc = 0;
    int i = start, end = start + len;
    for (; i + 8 <= end; i += 8) {
        acc ^= *(volatile uint64_t *)addrs[i+0] ^ *(volatile uint64_t *)addrs[i+1]
             ^ *(volatile uint64_t *)addrs[i+2] ^ *(volatile uint64_t *)addrs[i+3]
             ^ *(volatile uint64_t *)addrs[i+4] ^ *(volatile uint64_t *)addrs[i+5]
             ^ *(volatile uint64_t *)addrs[i+6] ^ *(volatile uint64_t *)addrs[i+7];
    }
    for (; i < end; i++) acc ^= *(volatile uint64_t *)addrs[i];
    return load_dep_barrier(acc);
}

static void verify_batch_b(uint8_t *buf, uint8_t *tbuf, uint8_t **bank0, int *n_b0,
                           uint8_t **raw, int *rcnt, uint8_t *used) {
    int n = *rcnt, pos = 0;
    while (pos < n && *n_b0 < BIG_TARGET_B0) {
        int W = *n_b0 < 512 ? *n_b0 : 512;
        int chunk = (n - pos) < W ? (n - pos) : W;
        uint8_t *w1[512], *w2[512], *ca[16], *cb[16];
        uint64_t t1[512], t2[512], ct[16];
        int bw = *n_b0 > W ? (*n_b0 - W) : 0;
        for (int i = 0; i < chunk; i++) {
            w1[i] = bank0[bw + ((i + 1) % W)];
            w2[i] = bank0[bw + ((i + 2) % W)];
        }
        uint64_t ref1 = 1, ref2 = 1; int ok = 0;
        for (int rt = 0; rt < 4; rt++) {
            pick_ctrl_b(buf, used, ca, cb); evict_all_caches(tbuf);
            warm_tlb(ca, 16); warm_tlb(cb, 16); warm_tlb(w1, chunk); warm_tlb(raw + pos, chunk);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
            for (int i = 0; i < chunk; i++) t1[i] = time_pair_cold(w1[i], raw[pos + i]);
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            ref1 = med_u64_b(ct, 16);
            if ((double)ref1 * ((double)(v1 - v0) / (double)(c1 - c0)) > 185.0) { cool_f6_b(tbuf); continue; }

            pick_ctrl_b(buf, used, ca, cb); evict_all_caches(tbuf);
            warm_tlb(ca, 16); warm_tlb(cb, 16); warm_tlb(w2, chunk); warm_tlb(raw + pos, chunk);
            v0 = rdcntvct(); c0 = rdctr();
            for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
            for (int i = 0; i < chunk; i++) t2[i] = time_pair_cold(w2[i], raw[pos + i]);
            v1 = rdcntvct(); c1 = rdctr();
            ref2 = med_u64_b(ct, 16);
            if ((double)ref2 * ((double)(v1 - v0) / (double)(c1 - c0)) > 185.0) { cool_f6_b(tbuf); continue; }
            ok = 1; break;
        }
        if (ok) {
            for (int i = 0; i < chunk && *n_b0 < BIG_TARGET_B0; i++) {
                if ((double)t1[i] > (double)ref1 * 1.32 && (double)t2[i] > (double)ref2 * 1.32) {
                    size_t pg = (size_t)(raw[pos + i] - buf) / PAGE_SZ;
                    if (!used[pg]) { used[pg] = 1; bank0[(*n_b0)++] = raw[pos + i]; }
                }
            }
        }
        pos += chunk;
    }
    *rcnt = 0;
}

static int collect_16k_bank0(uint8_t *buf, uint8_t *tbuf, uint8_t **bank0, uint8_t **spread) {
    uint64_t t0 = rdcntvct();
    uint8_t *used = calloc(BIG_NPAGES, 1);
    const int M = 192;
    uint8_t *addrs[192];
    uint64_t rng = 0x13579bdf2468ace0ULL;
    for (int i = 0; i < M; i++) {
        size_t pg = (size_t)i * 64 + (rng % 61);
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        addrs[i] = buf + pg * PAGE_SZ; used[pg] = 1;
    }
    double *pmin = malloc((size_t)M * M * sizeof(double));
    for (size_t k = 0; k < (size_t)M * M; k++) pmin[k] = 1e9;
    uint64_t rtk[96]; int ru[96], rv[96];
    for (int rep = 0; rep < 3; rep++) {
        for (int rd = 0; rd < M - 1; rd++) {
            if ((rd % 120) == 119) cool_f6_b(tbuf);
            evict_all_caches(tbuf); warm_tlb(addrs, M);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int k = 0; k < M / 2; k++) {
                int u = (k == 0) ? 0 : 1 + (rd + k) % (M - 1);
                int v = (k == 0) ? 1 + rd : 1 + (rd + (M - 1) - k) % (M - 1);
                ru[k] = u; rv[k] = v; rtk[k] = time_pair_cold(addrs[u], addrs[v]);
            }
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double ins = (double)(v1 - v0) / (double)(c1 - c0);
            for (int k = 0; k < M / 2; k++) {
                double ns = (double)rtk[k] * ins;
                int lo = ru[k] < rv[k] ? ru[k] : rv[k], hi = ru[k] < rv[k] ? rv[k] : ru[k];
                if (ns < pmin[lo * M + hi]) pmin[lo * M + hi] = ns;
            }
        }
    }
    size_t np = (size_t)M * (M - 1) / 2, ix = 0;
    double *ms = malloc(np * sizeof(double));
    for (int i = 0; i < M; i++) for (int j = i + 1; j < M; j++) ms[ix++] = pmin[i * M + j];
    qsort(ms, np, sizeof(double), cmp_dbl);
    double cut = ms[np / 2] * 1.35;
    int bc[32], bsz = 0;
    for (int i = 0; i < M; i++) {
        int c[32], sz = 1; c[0] = i;
        for (int j = 0; j < M && sz < 32; j++) {
            if (j == i) continue;
            int ok = 1;
            for (int k = 0; k < sz; k++) {
                int a = c[k], b = j, lo = a < b ? a : b, hi = a < b ? b : a;
                if (pmin[lo * M + hi] <= cut) { ok = 0; break; }
            }
            if (ok) c[sz++] = j;
        }
        if (sz > bsz) { bsz = sz; memcpy(bc, c, (size_t)sz * sizeof(int)); }
    }
    free(ms); free(pmin);
    int n_b0 = 0;
    for (int i = 0; i < bsz; i++) bank0[n_b0++] = addrs[bc[i]];
    printf("[16K COLLECT] Seed clique=%d (cut=%.1f ns)\n", bsz, cut);
    if (n_b0 < 3) { free(used); return -1; }

    uint8_t *raw[512], *cand[512], *ca[16], *cb[16];
    uint64_t bt[512], ct[16];
    int rcnt = 0, ev_cnt = 0;
    const size_t pstep = 49999;
    for (int oi = 0; oi < 24 && n_b0 < BIG_TARGET_B0; oi++) {
        size_t off = (size_t)(oi & 15) * 0x400 + ((oi >= 16) ? 0x200 : 0);
        size_t si = 0;
        while (si < BIG_SCAN_LIM && n_b0 < BIG_TARGET_B0) {
            int W = n_b0 < 512 ? n_b0 : 512;
            int cnt = 0;
            while (cnt < W && si < BIG_SCAN_LIM) {
                size_t pg = (si * pstep + (size_t)oi * 7919) % BIG_SCAN_LIM;
                si++;
                if (used[pg] == 0) cand[cnt++] = buf + pg * PAGE_SZ + off;
            }
            if (cnt == 0) break;
            if ((++ev_cnt % 150) == 0) cool_f6_b(tbuf);
            int bw = n_b0 > W ? (n_b0 - W) : 0;
            uint8_t **wptr = bank0 + bw;
            double ref = 1.0; int ok = 0;
            for (int rt = 0; rt < 4; rt++) {
                pick_ctrl_b(buf, used, ca, cb); evict_all_caches(tbuf);
                warm_tlb(ca, 16); warm_tlb(cb, 16); warm_tlb(wptr, cnt); warm_tlb(cand, cnt);
                uint64_t v0 = rdcntvct(), c0 = rdctr();
                for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
                for (int i = 0; i < cnt; i++) bt[i] = time_pair_cold(wptr[i], cand[i]);
                uint64_t v1 = rdcntvct(), c1 = rdctr();
                double ins = (double)(v1 - v0) / (double)(c1 - c0);
                double ct_ns = (double)med_u64_b(ct, 16) * ins;
                ref = (cnt >= 32) ? (double)med_u64_b(bt, cnt) : (double)med_u64_b(ct, 16);
                if (ct_ns <= 185.0) { ok = 1; break; }
                cool_f6_b(tbuf);
            }
            if (!ok) continue;
            for (int i = 0; i < cnt; i++) if ((double)bt[i] / ref > 1.32 && rcnt < 512) raw[rcnt++] = cand[i];
            int flim = n_b0 < 128 ? n_b0 : 128;
            if (rcnt >= flim) verify_batch_b(buf, tbuf, bank0, &n_b0, raw, &rcnt, used);
        }
        verify_batch_b(buf, tbuf, bank0, &n_b0, raw, &rcnt, used);
    }
    size_t sp = 19;
    for (int i = 0; i < n_b0; i++) {
        while (used[sp % BIG_SCAN_LIM]) sp = (sp + 1) % BIG_SCAN_LIM;
        used[sp % BIG_SCAN_LIM] = 4;
        spread[i] = buf + (sp % BIG_SCAN_LIM) * PAGE_SZ + ((size_t)(i & 15) * 0x400);
        sp = (sp + pstep) % BIG_SCAN_LIM;
    }
    uint8_t *vl[100]; int step = n_b0 / 100; if (step < 1) step = 1;
    for (int i = 0; i < 100; i++) vl[i] = bank0[(i * step) % n_b0];
    pick_ctrl_b(buf, used, ca, cb); evict_all_caches(tbuf);
    warm_tlb(ca, 16); warm_tlb(cb, 16); warm_tlb(vl, 100);
    for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
    double ref = (double)med_u64_b(ct, 16);
    int sok = 0;
    for (int i = 0; i < 50; i++) if ((double)time_pair_cold(vl[2*i], vl[2*i+1]) / ref > 1.30) sok++;
    free(used);
    printf("[16K COLLECT] Done in %.2fs: Bank0=%d distinct cold rows | 50-pair SBDR=%d/50 (%.1f%%)\n",
           (rdcntvct() - t0) / 1e9, n_b0, sok, 100.0 * sok / 50.0);
    return n_b0;
}

int main(int argc, char **argv) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    int use_ior = 0;
    for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--ioreport") == 0) use_ior = 1;
    AMCMon amc; memset(&amc, 0, sizeof(amc));
    if (use_ior) amc_init(&amc);

    uint8_t *buf  = mmap(NULL, BIG_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint8_t *tbuf = mmap(NULL, TBUF_SZ,    PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) tbuf[i] = (uint8_t)i;
    for (size_t i = 0; i < BIG_BUF_SZ; i += PAGE_SZ) buf[i] = (uint8_t)((i >> 14) ^ 0x5A);

    uint8_t **bank0  = malloc(BIG_TARGET_B0 * sizeof(uint8_t *));
    uint8_t **spread = malloc(BIG_TARGET_B0 * sizeof(uint8_t *));
    pthread_t th = ctr_start();
    for (int w = 0; w < 10; w++) evict_all_caches(tbuf);
    int N = collect_16k_bank0(buf, tbuf, bank0, spread);
    ctr_pause();
    if (N < 8192) { fprintf(stderr, "Collected only %d\n", N); return 1; }
    N = (N / 512) * 512;

    printf("\n=== TEST R: %d 100%%-COLD ZERO-REUSE PURE BANK-0 UNINTERRUPTED BURST ===\n", N);
    int nblk = N / 512;
    double blk_ns[64];
    for (int mode = 0; mode < 2; mode++) {
        uint8_t **arr = (mode == 0) ? bank0 : spread;
        const char *lbl = (mode == 0) ? "Bank0-16K-Cold" : "Spread-16K-Cold";
        evict_all_caches(tbuf);
        warm_tlb(arr, N); warm_ptrs(arr, N);
        CFDictionaryRef s1 = amc.enabled ? amc_snap(&amc) : NULL;
        uint64_t t0 = rdcntvct(), acc = 0;
        for (int b = 0; b < nblk; b++) {
            uint64_t b0 = rdcntvct();
            acc ^= burst_mlp8(arr, b * 512, 512);
            uint64_t b1 = rdcntvct();
            blk_ns[b] = (double)(b1 - b0) / 512.0;
        }
        uint64_t t1 = rdcntvct();
        CFDictionaryRef s2 = amc.enabled ? amc_snap(&amc) : NULL;
        g_sink += acc;
        double dur_us = (double)(t1 - t0) / 1000.0;
        double avg = (double)(t1 - t0) / (double)N;
        printf("  %-16s: N=%5d | dur=%7.2f us | avg=%5.2f ns/ACT (%5.1f ACT/3.9us)",
               lbl, N, dur_us, avg, 3900.0 / avg);
        if (s1 && s2) {
            AMCStats st = amc_diff(&amc, s1, s2);
            printf(" | DCS_RAS=%6lld (%.2f/load) CAS=%6lld",
                   (long long)st.dcs_ras, (double)st.dcs_ras / N, (long long)st.dcs_cas);
            CFRelease(s1); CFRelease(s2);
        }
        printf("\n    Octiles (ns/ACT):");
        int osz = nblk / 8;
        for (int o = 0; o < 8; o++) {
            double s = 0; for (int k = o * osz; k < (o + 1) * osz; k++) s += blk_ns[k];
            printf(" O%d=%.2f", o, s / osz);
        }
        double sorted[64]; memcpy(sorted, blk_ns, (size_t)nblk * sizeof(double));
        qsort(sorted, (size_t)nblk, sizeof(double), cmp_dbl);
        printf("\n    512-ACT blocks (%d): min=%.2f p50=%.2f p95=%.2f max=%.2f ns/ACT\n",
               nblk, sorted[0], sorted[nblk/2], sorted[nblk*95/100], sorted[nblk-1]);
    }
    ctr_stop(th);
    return 0;
}
