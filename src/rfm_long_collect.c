#include "rfm_common.h"
#include <unistd.h>

#define LONG_BUF_SZ     (2048UL * 1024 * 1024)
#define LONG_NPAGES     (LONG_BUF_SZ / PAGE_SZ)
#define LONG_TARGET_B0  6144
#define LONG_SCAN_LIM   115007UL  // prime < LONG_NPAGES - 16000

typedef struct {
    uint8_t *buf;
    uint8_t *tbuf;
    double ns_per_tick;
    uint8_t *bank0[LONG_TARGET_B0];
    int n_b0;
    uint8_t *spread[LONG_TARGET_B0];
    int n_spread;
} LongCtx;

static uint64_t g_lrng = 0x517cc1b727220a95ULL;

static uint64_t med_u64(uint64_t *arr, int n) {
    uint64_t tmp[512];
    int m = n < 512 ? n : 512;
    memcpy(tmp, arr, (size_t)m * sizeof(uint64_t));
    qsort(tmp, (size_t)m, sizeof(uint64_t), cmp_u64);
    return tmp[m / 2];
}

static void pick_ctrl(LongCtx *ctx, uint8_t *used, uint8_t **ca, uint8_t **cb) {
    for (int i = 0; i < 16; i++) {
        g_lrng ^= g_lrng << 13; g_lrng ^= g_lrng >> 7; g_lrng ^= g_lrng << 17;
        size_t pa = LONG_NPAGES - 16000 + (g_lrng % 16000);
        g_lrng ^= g_lrng << 13; g_lrng ^= g_lrng >> 7; g_lrng ^= g_lrng << 17;
        size_t pb = LONG_NPAGES - 16000 + (g_lrng % 16000);
        if (pb == pa) pb = LONG_NPAGES - 16000 + ((pa + 7919) % 16000);
        used[pa] = used[pb] = 5;
        ca[i] = ctx->buf + pa * PAGE_SZ + ((g_lrng & 3) * 0x1000);
        cb[i] = ctx->buf + pb * PAGE_SZ + (((g_lrng >> 2) & 3) * 0x1000);
    }
}

static void cool_f6_long(uint8_t *tbuf) {
    ctr_pause(); usleep(60000); ctr_resume();
    for (int w = 0; w < 6; w++) evict_all_caches(tbuf);
}

static int seed_clique_long(LongCtx *ctx, uint8_t *used) {
    const int M = 192, REPS = 3;
    uint8_t *addrs[M];
    uint64_t rng = 0x13579bdf2468ace0ULL;
    for (int i = 0; i < M; i++) {
        size_t pg = (size_t)i * 64 + (rng % 61);
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        addrs[i] = ctx->buf + pg * PAGE_SZ;
        used[pg] = 1;
    }
    double *pmin = malloc((size_t)M * M * sizeof(double));
    for (size_t k = 0; k < (size_t)M * M; k++) pmin[k] = 1e9;
    uint64_t rtk[M / 2]; int ru[M / 2], rv[M / 2];

    for (int rep = 0; rep < REPS; rep++) {
        for (int rnd = 0; rnd < M - 1; rnd++) {
            if ((rnd % 120) == 119) cool_f6_long(ctx->tbuf);
            evict_all_caches(ctx->tbuf); warm_tlb(addrs, M);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int k = 0; k < M / 2; k++) {
                int u = (k == 0) ? 0 : 1 + (rnd + k) % (M - 1);
                int v = (k == 0) ? 1 + rnd : 1 + (rnd + (M - 1) - k) % (M - 1);
                ru[k] = u; rv[k] = v; rtk[k] = time_pair_cold(addrs[u], addrs[v]);
            }
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double ins = (double)(v1 - v0) / (double)(c1 - c0);
            for (int k = 0; k < M / 2; k++) {
                double ns = rtk[k] * ins;
                int lo = ru[k] < rv[k] ? ru[k] : rv[k], hi = ru[k] < rv[k] ? rv[k] : ru[k];
                if (ns < pmin[lo * M + hi]) pmin[lo * M + hi] = ns;
            }
        }
    }
    size_t np = (size_t)M * (M - 1) / 2, idx = 0;
    double *ms = malloc(np * sizeof(double));
    for (int i = 0; i < M; i++) for (int j = i + 1; j < M; j++) ms[idx++] = pmin[i * M + j];
    qsort(ms, np, sizeof(double), cmp_dbl);
    double cut = ms[np / 2] * 1.35;

    int best[32], bsz = 0;
    for (int i = 0; i < M; i++) {
        int c[32], sz = 1; c[0] = i;
        for (int j = 0; j < M && sz < 32; j++) {
            if (j == i) continue;
            int ok = 1;
            for (int q = 0; q < sz; q++) {
                int a = c[q], b = j, lo = a < b ? a : b, hi = a < b ? b : a;
                if (pmin[lo * M + hi] <= cut) { ok = 0; break; }
            }
            if (ok) c[sz++] = j;
        }
        if (sz > bsz) { bsz = sz; memcpy(best, c, (size_t)sz * sizeof(int)); }
    }
    printf("[COLLECT] Seed M=%d: p50=%.1f p99.5=%.1f | clique=%d\n", M, ms[np/2], ms[np*995/1000], bsz);
    for (int i = 0; i < bsz; i++) ctx->bank0[ctx->n_b0++] = addrs[best[i]];
    free(ms); free(pmin);
    return bsz >= 3 ? 0 : -1;
}

static void verify_batch(LongCtx *ctx, uint8_t **raw, int *rcnt, uint8_t *used) {
    int n = *rcnt, pos = 0;
    while (pos < n && ctx->n_b0 < LONG_TARGET_B0) {
        int W = ctx->n_b0 < 512 ? ctx->n_b0 : 512;
        int chunk = (n - pos) < W ? (n - pos) : W;
        uint8_t *w1[512], *w2[512], *ca[16], *cb[16];
        uint64_t t1[512], t2[512], ct[16];
        int bw = ctx->n_b0 > W ? (ctx->n_b0 - W) : 0;
        for (int i = 0; i < chunk; i++) {
            w1[i] = ctx->bank0[bw + ((i + 1) % W)];
            w2[i] = ctx->bank0[bw + ((i + 2) % W)];
        }
        uint64_t ref1 = 1, ref2 = 1;
        int ok = 0;
        for (int rt = 0; rt < 4; rt++) {
            pick_ctrl(ctx, used, ca, cb);
            evict_all_caches(ctx->tbuf);
            warm_tlb(ca, 16); warm_tlb(cb, 16); warm_tlb(w1, chunk); warm_tlb(raw + pos, chunk);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
            for (int i = 0; i < chunk; i++) t1[i] = time_pair_cold(w1[i], raw[pos + i]);
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            ref1 = med_u64(ct, 16);
            if ((double)ref1 * ((double)(v1 - v0) / (double)(c1 - c0)) > 185.0) { cool_f6_long(ctx->tbuf); continue; }

            pick_ctrl(ctx, used, ca, cb);
            evict_all_caches(ctx->tbuf);
            warm_tlb(ca, 16); warm_tlb(cb, 16); warm_tlb(w2, chunk); warm_tlb(raw + pos, chunk);
            v0 = rdcntvct(); c0 = rdctr();
            for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
            for (int i = 0; i < chunk; i++) t2[i] = time_pair_cold(w2[i], raw[pos + i]);
            v1 = rdcntvct(); c1 = rdctr();
            ref2 = med_u64(ct, 16);
            if ((double)ref2 * ((double)(v1 - v0) / (double)(c1 - c0)) > 185.0) { cool_f6_long(ctx->tbuf); continue; }
            ok = 1; break;
        }
        if (ok) {
            for (int i = 0; i < chunk && ctx->n_b0 < LONG_TARGET_B0; i++) {
                if ((double)t1[i] > (double)ref1 * 1.32 && (double)t2[i] > (double)ref2 * 1.32) {
                    size_t pg = (size_t)(raw[pos + i] - ctx->buf) / PAGE_SZ;
                    if (!used[pg]) { used[pg] = 1; ctx->bank0[ctx->n_b0++] = raw[pos + i]; }
                }
            }
        }
        pos += chunk;
    }
    *rcnt = 0;
}

int collect_long_pools(LongCtx *ctx) {
    uint64_t t0 = rdcntvct();
    uint8_t *used = calloc(LONG_NPAGES, 1);
    if (seed_clique_long(ctx, used) != 0) { free(used); return -1; }

    const size_t offs[16] = {
        0x0000, 0x0400, 0x0800, 0x0C00, 0x1000, 0x1400, 0x1800, 0x1C00,
        0x2000, 0x2400, 0x2800, 0x2C00, 0x3000, 0x3400, 0x3800, 0x3C00
    };
    uint8_t *raw[512], *cand[512], *ca[16], *cb[16];
    uint64_t bt[512], ct[16];
    int rcnt = 0, ev_cnt = 0;
    const size_t pstep = 49999;

    for (int oi = 0; oi < 16 && ctx->n_b0 < LONG_TARGET_B0; oi++) {
        size_t si = 0;
        while (si < LONG_SCAN_LIM && ctx->n_b0 < LONG_TARGET_B0) {
            int W = ctx->n_b0 < 512 ? ctx->n_b0 : 512;
            int cnt = 0;
            while (cnt < W && si < LONG_SCAN_LIM) {
                size_t pg = (si * pstep + (size_t)oi * 7919) % LONG_SCAN_LIM;
                si++;
                if (used[pg] == 0) cand[cnt++] = ctx->buf + pg * PAGE_SZ + offs[oi];
            }
            if (cnt == 0) break;
            if ((++ev_cnt % 150) == 0) cool_f6_long(ctx->tbuf);
            int bw = ctx->n_b0 > W ? (ctx->n_b0 - W) : 0;
            uint8_t **wptr = ctx->bank0 + bw;
            double ref = 1.0; int ok = 0;
            for (int rt = 0; rt < 4; rt++) {
                pick_ctrl(ctx, used, ca, cb);
                evict_all_caches(ctx->tbuf);
                warm_tlb(ca, 16); warm_tlb(cb, 16); warm_tlb(wptr, cnt); warm_tlb(cand, cnt);
                uint64_t v0 = rdcntvct(), c0 = rdctr();
                for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
                for (int i = 0; i < cnt; i++) bt[i] = time_pair_cold(wptr[i], cand[i]);
                uint64_t v1 = rdcntvct(), c1 = rdctr();
                double ins = (double)(v1 - v0) / (double)(c1 - c0);
                double ct_ns = (double)med_u64(ct, 16) * ins;
                ref = (cnt >= 32) ? (double)med_u64(bt, cnt) : (double)med_u64(ct, 16);
                if (ct_ns <= 185.0) { ok = 1; break; }
                cool_f6_long(ctx->tbuf);
            }
            if (!ok) continue;
            for (int i = 0; i < cnt; i++) {
                if ((double)bt[i] / ref > 1.32 && rcnt < 512) raw[rcnt++] = cand[i];
            }
            int flim = ctx->n_b0 < 128 ? ctx->n_b0 : 128;
            if (rcnt >= flim) verify_batch(ctx, raw, &rcnt, used);
        }
        verify_batch(ctx, raw, &rcnt, used);
    }

    size_t sp = 17;
    for (int i = 0; i < LONG_TARGET_B0; i++) {
        while (used[sp % LONG_SCAN_LIM] != 0) sp = (sp + 1) % LONG_SCAN_LIM;
        used[sp % LONG_SCAN_LIM] = 4;
        ctx->spread[ctx->n_spread++] = ctx->buf + (sp % LONG_SCAN_LIM) * PAGE_SZ + offs[i & 15];
        sp = (sp + pstep) % LONG_SCAN_LIM;
    }

    // Disjoint 50-pair verification across entire pool
    uint8_t *vl[100]; int step = ctx->n_b0 / 100; if (step < 1) step = 1;
    for (int i = 0; i < 100; i++) vl[i] = ctx->bank0[(i * step) % ctx->n_b0];
    pick_ctrl(ctx, used, ca, cb);
    evict_all_caches(ctx->tbuf);
    warm_tlb(ca, 16); warm_tlb(cb, 16); warm_tlb(vl, 100);
    for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
    double ref = (double)med_u64(ct, 16);
    int sok = 0;
    for (int i = 0; i < 50; i++) if ((double)time_pair_cold(vl[2*i], vl[2*i+1]) / ref > 1.30) sok++;
    free(used);
    printf("[COLLECT] Done in %.2fs: Bank0=%d | Spread=%d | 50-pair SBDR=%d/50 (%.1f%%)\n",
           (rdcntvct() - t0) / 1e9, ctx->n_b0, ctx->n_spread, sok, 100.0 * sok / 50.0);
    return ctx->n_b0 >= 4096 ? 0 : -1;
}
