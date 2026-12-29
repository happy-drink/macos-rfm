#include "rfm_common.h"
#include <unistd.h>

static uint64_t run_mlp8_burst(uint8_t **addrs, int n) {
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
    return load_dep_barrier(acc);
}

static void cool_and_warm_f6(uint8_t *tbuf) {
    ctr_pause();
    usleep(60000);
    ctr_resume();
    for (int w = 0; w < 6; w++) evict_all_caches(tbuf);
}

static int discover_seed_clique(RfmCtx *ctx, uint8_t *used_page) {
    const int M = 192, REPS = 3;
    uint8_t *addrs[M];
    uint64_t rng = 0x13579bdf2468ace0ULL;
    for (int i = 0; i < M; i++) {
        size_t pg = (size_t)i * 64 + (rng % 61);
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        addrs[i] = ctx->buf + pg * PAGE_SZ;
        used_page[pg] = 1;
    }

    double *pmin = malloc((size_t)M * M * sizeof(double));
    for (size_t k = 0; k < (size_t)M * M; k++) pmin[k] = 1e9;
    uint64_t rticks[M / 2];
    int ru[M / 2], rv[M / 2];

    for (int rep = 0; rep < REPS; rep++) {
        for (int round = 0; round < M - 1; round++) {
            if ((round % 120) == 119) cool_and_warm_f6(ctx->tbuf);
            evict_all_caches(ctx->tbuf);
            warm_tlb(addrs, M);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int k = 0; k < M / 2; k++) {
                int u = (k == 0) ? 0 : 1 + (round + k) % (M - 1);
                int v = (k == 0) ? 1 + round : 1 + (round + (M - 1) - k) % (M - 1);
                ru[k] = u; rv[k] = v;
                rticks[k] = time_pair_cold(addrs[u], addrs[v]);
            }
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double inst = (double)(v1 - v0) / (double)(c1 - c0);
            for (int k = 0; k < M / 2; k++) {
                double ns = (double)rticks[k] * inst;
                int lo = ru[k] < rv[k] ? ru[k] : rv[k], hi = ru[k] < rv[k] ? rv[k] : ru[k];
                if (ns < pmin[lo * M + hi]) pmin[lo * M + hi] = ns;
            }
        }
    }

    size_t npairs = (size_t)M * (M - 1) / 2, idx = 0;
    double *mins = malloc(npairs * sizeof(double));
    for (int i = 0; i < M; i++)
        for (int j = i + 1; j < M; j++)
            mins[idx++] = pmin[i * M + j];
    qsort(mins, npairs, sizeof(double), cmp_dbl);

    ctx->pair_p50 = mins[npairs / 2];
    ctx->ref_p50 = ctx->pair_p50;
    double sbdr_cut = ctx->pair_p50 * 1.35;

    int best_cliq[32], best_sz = 0;
    for (int i = 0; i < M; i++) {
        int cliq[32], sz = 1; cliq[0] = i;
        for (int j = 0; j < M && sz < 32; j++) {
            if (j == i) continue;
            int ok = 1;
            for (int c = 0; c < sz; c++) {
                int a = cliq[c], b = j, lo = a < b ? a : b, hi = a < b ? b : a;
                if (pmin[lo * M + hi] <= sbdr_cut) { ok = 0; break; }
            }
            if (ok) cliq[sz++] = j;
        }
        if (sz > best_sz) { best_sz = sz; memcpy(best_cliq, cliq, (size_t)sz * sizeof(int)); }
    }

    printf("[STAGE 0] Seed (M=%d, %d reps): p50=%.1f p98=%.1f p99.5=%.1f ns | cut=%.1f | clique=%d\n",
           M, REPS, ctx->pair_p50, mins[npairs * 98 / 100], mins[npairs * 995 / 1000], sbdr_cut, best_sz);
    for (int i = 0; i < best_sz && ctx->n_b0 < TARGET_B0; i++)
        ctx->bank0[ctx->n_b0++] = addrs[best_cliq[i]];
    free(mins); free(pmin);
    return best_sz >= 3 ? 0 : -1;
}

static uint64_t median_u64(uint64_t *arr, int n) {
    uint64_t tmp[256];
    memcpy(tmp, arr, (size_t)n * sizeof(uint64_t));
    qsort(tmp, (size_t)n, sizeof(uint64_t), cmp_u64);
    return tmp[n / 2];
}

static uint64_t g_ctrl_rng = 0x9e3779b97f4a7c15ULL;

static void pick_fresh_ctrl(RfmCtx *ctx, uint8_t *used_page, uint8_t **ca, uint8_t **cb) {
    for (int i = 0; i < 16; i++) {
        g_ctrl_rng ^= g_ctrl_rng << 13; g_ctrl_rng ^= g_ctrl_rng >> 7; g_ctrl_rng ^= g_ctrl_rng << 17;
        size_t pa = MAIN_NPAGES - 16000 + (g_ctrl_rng % 16000);
        g_ctrl_rng ^= g_ctrl_rng << 13; g_ctrl_rng ^= g_ctrl_rng >> 7; g_ctrl_rng ^= g_ctrl_rng << 17;
        size_t pb = MAIN_NPAGES - 16000 + (g_ctrl_rng % 16000);
        if (pb == pa) pb = MAIN_NPAGES - 16000 + ((pa + 7919) % 16000);
        used_page[pa] = used_page[pb] = 5;
        ca[i] = ctx->buf + pa * PAGE_SZ + ((g_ctrl_rng & 3) * 0x1000);
        cb[i] = ctx->buf + pb * PAGE_SZ + (((g_ctrl_rng >> 2) & 3) * 0x1000);
    }
}

// Dimensionless raw-tick ratio verification using 16 FRESH in-loop control pairs!
static void verify_raw_b0(RfmCtx *ctx, uint8_t **raw, int *raw_cnt, uint8_t *used_page) {
    int n = *raw_cnt;
    if (n <= 0) return;
    int pos = 0;
    while (pos < n && ctx->n_b0 < TARGET_B0) {
        int W = ctx->n_b0 < 256 ? ctx->n_b0 : 256;
        int chunk = (n - pos) < W ? (n - pos) : W;
        uint8_t *w1[256], *w2[256], *ca1[16], *cb1[16], *ca2[16], *cb2[16];
        uint64_t t1[256], t2[256], ct1[16], ct2[16];
        int base_w = ctx->n_b0 > W ? (ctx->n_b0 - W) : 0;
        for (int i = 0; i < chunk; i++) {
            w1[i] = ctx->bank0[base_w + ((i + 1) % W)];
            w2[i] = ctx->bank0[base_w + ((i + 2) % W)];
        }
        int retries = 0;
        uint64_t ref1 = 1, ref2 = 1;
        while (retries < 4) {
            pick_fresh_ctrl(ctx, used_page, ca1, cb1);
            evict_all_caches(ctx->tbuf);
            warm_tlb(ca1, 16); warm_tlb(cb1, 16);
            warm_tlb(w1, chunk); warm_tlb(raw + pos, chunk);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int i = 0; i < 16; i++) ct1[i] = time_pair_cold(ca1[i], cb1[i]);
            for (int i = 0; i < chunk; i++) t1[i] = time_pair_cold(w1[i], raw[pos + i]);
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            ref1 = median_u64(ct1, 16);
            double r1_ns = (double)ref1 * ((double)(v1 - v0) / (double)(c1 - c0));
            if (r1_ns > 185.0) { cool_and_warm_f6(ctx->tbuf); retries++; continue; }

            pick_fresh_ctrl(ctx, used_page, ca2, cb2);
            evict_all_caches(ctx->tbuf);
            warm_tlb(ca2, 16); warm_tlb(cb2, 16);
            warm_tlb(w2, chunk); warm_tlb(raw + pos, chunk);
            v0 = rdcntvct(); c0 = rdctr();
            for (int i = 0; i < 16; i++) ct2[i] = time_pair_cold(ca2[i], cb2[i]);
            for (int i = 0; i < chunk; i++) t2[i] = time_pair_cold(w2[i], raw[pos + i]);
            v1 = rdcntvct(); c1 = rdctr();
            ref2 = median_u64(ct2, 16);
            double r2_ns = (double)ref2 * ((double)(v1 - v0) / (double)(c1 - c0));
            if (r2_ns > 185.0) { cool_and_warm_f6(ctx->tbuf); retries++; continue; }
            break;
        }
        if (retries >= 4) { pos += chunk; continue; }

        for (int i = 0; i < chunk && ctx->n_b0 < TARGET_B0; i++) {
            if ((double)t1[i] > (double)ref1 * 1.32 && (double)t2[i] > (double)ref2 * 1.32) {
                size_t pg = (size_t)(raw[pos + i] - ctx->buf) / PAGE_SZ;
                if (!used_page[pg]) {
                    used_page[pg] = 1;
                    ctx->bank0[ctx->n_b0++] = raw[pos + i];
                }
            }
        }
        pos += chunk;
    }
    *raw_cnt = 0;
}

static int verify_ctrl_pool(RfmCtx *ctx, uint8_t **raw, int raw_cnt, uint8_t **dst, int dst_cap,
                            double r_lo, double r_hi, uint8_t *used_page) {
    int out = 0, pos = 0;
    uint64_t tk[256], ct[16];
    while (pos < raw_cnt && out < dst_cap) {
        int chunk = (raw_cnt - pos) < 256 ? (raw_cnt - pos) : 256;
        uint8_t *wits[256], *ca[16], *cb[16];
        int base_w = ctx->n_b0 > 256 ? (ctx->n_b0 - 256) : 0;
        for (int i = 0; i < chunk; i++) wits[i] = ctx->bank0[base_w + ((i * 13 + 3) % (ctx->n_b0 - base_w))];
        pick_fresh_ctrl(ctx, used_page, ca, cb);
        evict_all_caches(ctx->tbuf);
        warm_tlb(ca, 16); warm_tlb(cb, 16);
        warm_tlb(wits, chunk); warm_tlb(raw + pos, chunk);
        for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
        for (int i = 0; i < chunk; i++) tk[i] = time_pair_cold(wits[i], raw[pos + i]);
        double ref = (double)median_u64(ct, 16);
        for (int i = 0; i < chunk && out < dst_cap; i++) {
            double r = (double)tk[i] / ref;
            if (r >= r_lo && r <= r_hi) dst[out++] = raw[pos + i];
        }
        pos += chunk;
    }
    return out;
}

int run_stage0(RfmCtx *ctx) {
    uint64_t t0 = rdcntvct();
    uint8_t *used_page = calloc(MAIN_NPAGES, 1);
    if (discover_seed_clique(ctx, used_page) != 0) { free(used_page); return -1; }

    g_ctrl_rng = 0x9e3779b97f4a7c15ULL;
    const size_t offs[8] = {0x0000, 0x0800, 0x1000, 0x1800, 0x2000, 0x2800, 0x3000, 0x3800};
    uint8_t *raw_b0[512], *raw_bg[TARGET_SAMEBG * 2], *raw_dcs[TARGET_DIFFDCS * 2], *cand[256];
    int raw_b0_cnt = 0, raw_bg_cnt = 0, raw_dcs_cnt = 0, ev_cnt = 0;
    uint64_t bticks[256], ct[16];
    // Use prime scan_limit = 49531 (< MAIN_NPAGES - 16000) with coprime stride 19997 to defeat hardware prefetcher!
    const size_t scan_limit = 49531;
    const size_t perm_step  = 19997;

    for (int oi = 0; oi < 8 && ctx->n_b0 < TARGET_B0; oi++) {
        size_t step_i = 0;
        while (step_i < scan_limit && ctx->n_b0 < TARGET_B0) {
            int W = ctx->n_b0 < 256 ? ctx->n_b0 : 256;
            int cnt = 0;
            while (cnt < W && step_i < scan_limit) {
                size_t pg = (step_i * perm_step + (size_t)oi * 7919) % scan_limit;
                step_i++;
                if (used_page[pg] == 0) cand[cnt++] = ctx->buf + pg * PAGE_SZ + offs[oi];
            }
            if (cnt == 0) break;
            if ((++ev_cnt % 120) == 0) cool_and_warm_f6(ctx->tbuf);
            int base_w = ctx->n_b0 > W ? (ctx->n_b0 - W) : 0;
            uint8_t **wptr = ctx->bank0 + base_w;
            uint8_t *ca[16], *cb[16];
            double ref = 1.0;
            int f6_ok = 0;
            for (int rt = 0; rt < 4; rt++) {
                pick_fresh_ctrl(ctx, used_page, ca, cb);
                evict_all_caches(ctx->tbuf);
                warm_tlb(ca, 16); warm_tlb(cb, 16);
                warm_tlb(wptr, cnt); warm_tlb(cand, cnt);
                uint64_t v0 = rdcntvct(), c0 = rdctr();
                for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
                for (int i = 0; i < cnt; i++) bticks[i] = time_pair_cold(wptr[i], cand[i]);
                uint64_t v1 = rdcntvct(), c1 = rdctr();
                double ins = (double)(v1 - v0) / (double)(c1 - c0);
                double ct_ns = (double)median_u64(ct, 16) * ins;
                ref = (cnt >= 32) ? (double)median_u64(bticks, cnt) : (double)median_u64(ct, 16);
                if (ct_ns <= 185.0) { f6_ok = 1; break; }
                cool_and_warm_f6(ctx->tbuf);
            }
            if (!f6_ok) continue;

            for (int i = 0; i < cnt; i++) {
                double ratio = (double)bticks[i] / ref;
                size_t cpg = (size_t)(cand[i] - ctx->buf) / PAGE_SZ;
                if (ratio > 1.32) {
                    if (raw_b0_cnt < 512) raw_b0[raw_b0_cnt++] = cand[i];
                } else if (ctx->n_b0 >= 64 && ratio >= 1.10 && ratio <= 1.22 && raw_bg_cnt < TARGET_SAMEBG * 2) {
                    used_page[cpg] = 2; raw_bg[raw_bg_cnt++] = cand[i];
                } else if (ctx->n_b0 >= 64 && ratio < 1.03 && raw_dcs_cnt < TARGET_DIFFDCS * 2) {
                    used_page[cpg] = 3; raw_dcs[raw_dcs_cnt++] = cand[i];
                }
            }
            int flush_lim = ctx->n_b0 < 64 ? ctx->n_b0 : 64;
            if (raw_b0_cnt >= flush_lim) verify_raw_b0(ctx, raw_b0, &raw_b0_cnt, used_page);
        }
        verify_raw_b0(ctx, raw_b0, &raw_b0_cnt, used_page);
    }

    ctx->n_samebg = verify_ctrl_pool(ctx, raw_bg, raw_bg_cnt, ctx->same_bg, TARGET_SAMEBG, 1.09, 1.23, used_page);
    ctx->n_diffdcs = verify_ctrl_pool(ctx, raw_dcs, raw_dcs_cnt, ctx->diff_dcs, TARGET_DIFFDCS, 0.50, 1.04, used_page);

    size_t sp_pg = 13;
    for (int i = 0; i < TARGET_SPREAD; i++) {
        while (used_page[sp_pg % scan_limit] != 0) sp_pg = (sp_pg + 1) % scan_limit;
        size_t p = sp_pg % scan_limit;
        used_page[p] = 4;
        ctx->spread[ctx->n_spread++] = ctx->buf + p * PAGE_SZ + offs[i & 7];
        sp_pg = (sp_pg + 19997) % scan_limit;
    }

    // Disjoint 50-pair mutual SBDR check (raw tick ratio vs FRESH control pairs)
    int n_v = ctx->n_b0 >= 100 ? 50 : (ctx->n_b0 / 2);
    uint8_t *vlist[100];
    int step = ctx->n_b0 / (2 * n_v);
    if (step < 1) step = 1;
    for (int i = 0; i < 2 * n_v; i++) vlist[i] = ctx->bank0[(i * step) % ctx->n_b0];
    double rmin[50];
    for (int i = 0; i < n_v; i++) rmin[i] = 1e9;
    double last_ref_ns = 0.0, last_sbdr_med = 0.0;
    for (int r = 0; r < 2; r++) {
        uint8_t *ca[16], *cb[16];
        pick_fresh_ctrl(ctx, used_page, ca, cb);
        evict_all_caches(ctx->tbuf);
        warm_tlb(ca, 16); warm_tlb(cb, 16); warm_tlb(vlist, 2 * n_v);
        uint64_t v0 = rdcntvct(), c0 = rdctr();
        for (int i = 0; i < 16; i++) ct[i] = time_pair_cold(ca[i], cb[i]);
        for (int i = 0; i < n_v; i++) bticks[i] = time_pair_cold(vlist[2*i], vlist[2*i+1]);
        uint64_t v1 = rdcntvct(), c1 = rdctr();
        double ins = (double)(v1 - v0) / (double)(c1 - c0);
        uint64_t ref_tk = median_u64(ct, 16);
        last_ref_ns = (double)ref_tk * ins;
        last_sbdr_med = (double)median_u64(bticks, n_v) * ins;
        for (int i = 0; i < n_v; i++) {
            double rat = (double)bticks[i] / (double)ref_tk;
            if (rat < rmin[i]) rmin[i] = rat;
        }
    }
    free(used_page);
    int sbdr_ok = 0;
    for (int i = 0; i < n_v; i++) if (rmin[i] > 1.32) sbdr_ok++;
    printf("[STAGE 0] Done in %.2fs (ctrl=%.1fns sbdr_med=%.1fns): Bank0=%d | SameBG=%d | DiffDCS=%d | Spread=%d | %d-pair SBDR=%d/%d (%.1f%%)\n",
           (rdcntvct() - t0) / 1e9, last_ref_ns, last_sbdr_med,
           ctx->n_b0, ctx->n_samebg, ctx->n_diffdcs, ctx->n_spread,
           n_v, sbdr_ok, n_v, 100.0 * sbdr_ok / n_v);

    // Wall-clock + IOReport AMC verification (F6 active)
    uint8_t **sets[2] = {ctx->bank0, ctx->spread};
    int lens[2] = {ctx->n_b0, ctx->n_spread};
    const char *names[2] = {"Cold Bank0 MLP8", "Cold Spread MLP8"};
    printf("[STAGE 0] Wall-clock & IOReport AMC verification:\n");
    for (int s = 0; s < 2; s++) {
        evict_all_caches(ctx->tbuf);
        warm_tlb(sets[s], lens[s]); warm_ptrs(sets[s], lens[s]);
        CFDictionaryRef s1 = ctx->amc.enabled ? amc_snap(&ctx->amc) : NULL;
        uint64_t t_a = rdcntvct();
        g_sink += run_mlp8_burst(sets[s], lens[s]);
        uint64_t t_b = rdcntvct();
        CFDictionaryRef s2 = ctx->amc.enabled ? amc_snap(&ctx->amc) : NULL;
        AMCStats st; memset(&st, 0, sizeof(st));
        if (s1 && s2) { st = amc_diff(&ctx->amc, s1, s2); CFRelease(s1); CFRelease(s2); }
        amc_print(names[s], &st, lens[s], (double)(t_b - t_a));
    }
    return (ctx->n_b0 >= 800) ? 0 : -1;
}
