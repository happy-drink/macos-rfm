#include "rfm_common.h"
#include <unistd.h>

#define CI_TARGET_B0   1024
#define CI_SCAN_LIM    61991UL
#define CI_TBUF_MAX    (256UL * 1024 * 1024)

typedef struct {
    uint8_t *buf;
    uint8_t *tbuf;
    size_t evict_sz;
    int evict_passes;
    double pair_p50;
    double pair_p98;
    double pair_p995;
    double sbdr_cut;
    uint8_t *bank0[CI_TARGET_B0];
    int n_b0;
    uint8_t *spread[CI_TARGET_B0];
    int n_sp;
} CiCtx;

void ci_evict(CiCtx *c) {
    uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    uint8_t *tb = c->tbuf;
    size_t sz = c->evict_sz;
    for (int p = 0; p < c->evict_passes; p++) {
        for (size_t i = 0; i < sz; i += 512) {
            s0 += *(volatile uint64_t *)(tb + i);
            s1 += *(volatile uint64_t *)(tb + i + 128);
            s2 += *(volatile uint64_t *)(tb + i + 256);
            s3 += *(volatile uint64_t *)(tb + i + 384);
        }
    }
    g_sink += s0 + s1 + s2 + s3;
    asm volatile("dsb sy\n\tisb" ::: "memory");
}

static inline void ci_warm_page_tlb(uint8_t *addr) {
    uintptr_t base = (uintptr_t)addr & ~(uintptr_t)(PAGE_SZ - 1);
    size_t off = (uintptr_t)addr - base;
    g_sink += *(volatile uint64_t *)(base + ((off < 8192) ? 8192 : 0));
}

// Sub-ns counter_thread pair timer (immune to Stage-2 TLB miss; returns 0 on counter preemption)
static inline uint64_t ci_pair_ctr(uint8_t *pa_u8, uint8_t *pb_u8) {
    ci_warm_page_tlb(pa_u8);
    ci_warm_page_tlb(pb_u8);
    volatile uint64_t *pa = (volatile uint64_t *)pa_u8;
    volatile uint64_t *pb = (volatile uint64_t *)pb_u8;
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdctr();
    uint64_t va = *pa;
    uint64_t vb = *pb;
    uint64_t dep = va ^ vb;
    asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
    uint64_t b = rdctr();
    g_sink += va + vb;
    return (b > a) ? (b - a) : 0;
}

static double ci_med_d(double *a, int n) {
    double t[512]; int m = n < 512 ? n : 512;
    memcpy(t, a, (size_t)m * sizeof(double));
    qsort(t, (size_t)m, sizeof(double), cmp_dbl);
    return t[m / 2];
}

static void ci_verify_3w(CiCtx *c, uint8_t **raw, int *rcnt, uint8_t *used, int anchor_lim) {
    int n = *rcnt, pos = 0;
    while (pos < n && c->n_b0 < CI_TARGET_B0) {
        int W = anchor_lim < 128 ? anchor_lim : 128;
        int ck = (n - pos) < W ? (n - pos) : W;
        uint8_t *w[3][128];
        double t[3][128];
        uint64_t tk[128];
        for (int r = 0; r < 3; r++) {
            for (int i = 0; i < ck; i++) w[r][i] = c->bank0[(i * 3 + r + 1) % anchor_lim];
            ci_evict(c);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int i = 0; i < ck; i++) tk[i] = ci_pair_ctr(w[r][i], raw[pos + i]);
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double ins = (c1 > c0) ? (double)(v1 - v0) / (double)(c1 - c0) : 0.0;
            for (int i = 0; i < ck; i++) t[r][i] = (tk[i] > 0 && ins > 0.05 && ins < 2.0) ? (double)tk[i] * ins : 0.0;
        }
        for (int i = 0; i < ck && c->n_b0 < CI_TARGET_B0; i++) {
            if (t[0][i] >= c->sbdr_cut && t[1][i] >= c->sbdr_cut && t[2][i] >= c->sbdr_cut) {
                size_t pg = (size_t)(raw[pos + i] - c->buf) / PAGE_SZ;
                if (!used[pg]) { used[pg] = 1; c->bank0[c->n_b0++] = raw[pos + i]; }
            }
        }
        pos += ck;
    }
    *rcnt = 0;
}

int ci_collect_bank0(CiCtx *c) {
    uint64_t t0 = rdcntvct();
    uint8_t *used = calloc(MAIN_NPAGES, 1);

    // 1. Seed discovery (M=192 -> 18,336 pairs, 5-rep min at 0.4ns resolution!)
    const int M = 192;
    uint8_t *addrs[192];
    uint64_t rng = 0x13579bdf2468ace0ULL;
    for (int i = 0; i < M; i++) {
        size_t pg = (size_t)i * 64 + (rng % 61);
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        addrs[i] = c->buf + pg * PAGE_SZ; used[pg] = 1;
    }
    double *pmin = malloc((size_t)M * M * sizeof(double));
    for (size_t k = 0; k < (size_t)M * M; k++) pmin[k] = 1e9;
    uint64_t rtk[96]; int ru[96], rv[96];
    for (int rep = 0; rep < 5; rep++) {
        for (int rd = 0; rd < M - 1; rd++) {
            ci_evict(c);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int k = 0; k < M / 2; k++) {
                int u = (k == 0) ? 0 : 1 + (rd + k) % (M - 1);
                int v = (k == 0) ? 1 + rd : 1 + (rd + (M - 1) - k) % (M - 1);
                ru[k] = u; rv[k] = v; rtk[k] = ci_pair_ctr(addrs[u], addrs[v]);
            }
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            if (c1 <= c0) continue;
            double ins = (double)(v1 - v0) / (double)(c1 - c0);
            if (ins < 0.05 || ins > 2.0) continue;
            for (int k = 0; k < M / 2; k++) {
                if (rtk[k] < 10) continue; // reject counter_thread preemption
                double ns = (double)rtk[k] * ins;
                int lo = ru[k] < rv[k] ? ru[k] : rv[k], hi = ru[k] < rv[k] ? rv[k] : ru[k];
                if (ns < pmin[lo * M + hi]) pmin[lo * M + hi] = ns;
            }
        }
    }
    size_t np = (size_t)M * (M - 1) / 2, ix = 0;
    double *ms = malloc(np * sizeof(double));
    for (int i = 0; i < M; i++) for (int j = i + 1; j < M; j++) {
        double v = pmin[i * M + j];
        if (v < 1e8) ms[ix++] = v;
    }
    qsort(ms, ix, sizeof(double), cmp_dbl);
    c->pair_p50  = ms[ix / 2];
    c->pair_p98  = ms[ix * 98 / 100];
    c->pair_p995 = ms[ix * 995 / 1000];
    // Print fine 10ns histogram from 80..360ns to visually confirm bimodal SBDR peak!
    int h[30] = {0};
    for (size_t k = 0; k < ix; k++) {
        int b = (int)((ms[k] - 80.0) / 10.0);
        if (b < 0) b = 0;
        if (b > 29) b = 29;
        h[b]++;
    }
    printf("[STAGE 0] Seed (M=%d, %zu valid pairs, 5-rep min @ sub-ns):\n", M, ix);
    printf("  p10=%.1f p50=%.1f p90=%.1f p95=%.1f p98=%.1f p99.0=%.1f p99.3=%.1f p99.5=%.1f p99.8=%.1f max=%.1f ns\n",
           ms[ix/10], c->pair_p50, ms[ix*90/100], ms[ix*95/100], c->pair_p98,
           ms[ix*990/1000], ms[ix*993/1000], c->pair_p995, ms[ix*998/1000], ms[ix-1]);
    printf("  10ns-hist(80..370ns):");
    for (int b = 0; b < 30; b++) if (h[b] >= 5) printf(" [%d]=%d", 80 + b * 10, h[b]);
    printf("\n");

    // Pick chasm_cut = midpoint(p98, p99.5), bounded in [p50*1.28, p50*1.80]
    c->sbdr_cut = (c->pair_p98 + c->pair_p995) * 0.5;
    if (c->sbdr_cut < c->pair_p50 * 1.28) c->sbdr_cut = c->pair_p50 * 1.28;
    if (c->sbdr_cut > c->pair_p50 * 1.80) c->sbdr_cut = c->pair_p50 * 1.80;
    int over = 0;
    for (size_t k = 0; k < ix; k++) if (ms[k] >= c->sbdr_cut) over++;

    int bc[32], bsz = 0;
    for (int i = 0; i < M; i++) {
        int cl[32], sz = 1; cl[0] = i;
        for (int j = 0; j < M && sz < 32; j++) {
            if (j == i) continue;
            int ok = 1;
            for (int k = 0; k < sz; k++) {
                int a = cl[k], b = j, lo = a < b ? a : b, hi = a < b ? b : a;
                if (pmin[lo * M + hi] < c->sbdr_cut || pmin[lo * M + hi] > 1e8) { ok = 0; break; }
            }
            if (ok) cl[sz++] = j;
        }
        if (sz > bsz) { bsz = sz; memcpy(bc, cl, (size_t)sz * sizeof(int)); }
    }
    printf("  sbdr_cut=%.1f ns | pairs>=cut: %d/%zu (%.3f%% -> est ~%.0f banks) | clique=%d\n",
           c->sbdr_cut, over, ix, 100.0 * over / ix, over > 0 ? (double)ix / over : 0.0, bsz);
    free(ms); free(pmin);
    if (bsz < 2) { free(used); return -1; }
    for (int i = 0; i < bsz; i++) c->bank0[c->n_b0++] = addrs[bc[i]];

    // 2. 2-rep-min screen + 3-witness verify (capped at 90s)
    uint8_t *cand[128], *raw[256];
    uint64_t t1[128], t2[128];
    int rcnt = 0;
    const size_t pstep = 39989;
    for (int oi = 0; oi < 24 && c->n_b0 < CI_TARGET_B0; oi++) {
        size_t off = (size_t)(oi & 15) * 0x400 + ((oi >= 16) ? 0x200 : 0);
        for (size_t si = 0; si < CI_SCAN_LIM && c->n_b0 < CI_TARGET_B0; ) {
            if ((rdcntvct() - t0) > 90000000000ULL) goto done_collect;
            int anchor = c->n_b0 < 128 ? c->n_b0 : 128;
            int cnt = 0;
            while (cnt < anchor && si < CI_SCAN_LIM) {
                size_t pg = (si * pstep + (size_t)oi * 7919) % CI_SCAN_LIM;
                si++;
                if (!used[pg]) cand[cnt++] = c->buf + pg * PAGE_SZ + off;
            }
            if (cnt == 0) break;
            ci_evict(c);
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int i = 0; i < cnt; i++) t1[i] = ci_pair_ctr(c->bank0[i], cand[i]);
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double ins1 = (c1 > c0) ? (double)(v1 - v0) / (double)(c1 - c0) : 0.0;
            ci_evict(c);
            v0 = rdcntvct(); c0 = rdctr();
            for (int i = 0; i < cnt; i++) t2[i] = ci_pair_ctr(c->bank0[(i + 1) % anchor], cand[i]);
            v1 = rdcntvct(); c1 = rdctr();
            double ins2 = (c1 > c0) ? (double)(v1 - v0) / (double)(c1 - c0) : 0.0;
            if (ins1 < 0.05 || ins1 > 2.0 || ins2 < 0.05 || ins2 > 2.0) continue;
            for (int i = 0; i < cnt; i++) {
                double n1 = (double)t1[i] * ins1, n2 = (double)t2[i] * ins2;
                if (t1[i] >= 10 && t2[i] >= 10 && n1 >= c->sbdr_cut && n2 >= c->sbdr_cut && rcnt < 256)
                    raw[rcnt++] = cand[i];
            }
            if (rcnt >= (anchor < 48 ? anchor : 48) || (si >= CI_SCAN_LIM && rcnt > 0))
                ci_verify_3w(c, raw, &rcnt, used, anchor);
        }
        if (rcnt > 0) ci_verify_3w(c, raw, &rcnt, used, c->n_b0 < 128 ? c->n_b0 : 128);
    }
done_collect:
    ;
    size_t sp = 17;
    for (int i = 0; i < c->n_b0; i++) {
        while (used[sp % CI_SCAN_LIM]) sp = (sp + 1) % CI_SCAN_LIM;
        used[sp % CI_SCAN_LIM] = 4;
        c->spread[c->n_sp++] = c->buf + (sp % CI_SCAN_LIM) * PAGE_SZ + ((size_t)(i & 15) * 0x400);
        sp = (sp + pstep) % CI_SCAN_LIM;
    }
    int nv = c->n_b0 >= 100 ? 50 : c->n_b0 / 2, sok = 0;
    double vb[50], vs[50];
    for (int i = 0; i < nv; i++) { vb[i] = 1e9; vs[i] = 1e9; }
    for (int r = 0; r < 3; r++) {
        ci_evict(c);
        uint64_t v0 = rdcntvct(), c0 = rdctr();
        uint64_t ts[50], tb[50];
        for (int i = 0; i < nv; i++) {
            ts[i] = ci_pair_ctr(c->spread[2*i], c->spread[2*i+1]);
            tb[i] = ci_pair_ctr(c->bank0[2*i], c->bank0[2*i+1]);
        }
        uint64_t v1 = rdcntvct(), c1 = rdctr();
        double ins = (c1 > c0) ? (double)(v1 - v0) / (double)(c1 - c0) : 0.0;
        if (ins < 0.05 || ins > 2.0) continue;
        for (int i = 0; i < nv; i++) {
            if (ts[i] >= 10 && (double)ts[i] * ins < vs[i]) vs[i] = (double)ts[i] * ins;
            if (tb[i] >= 10 && (double)tb[i] * ins < vb[i]) vb[i] = (double)tb[i] * ins;
        }
    }
    for (int i = 0; i < nv; i++) if (vb[i] >= c->sbdr_cut && vb[i] < 1e8) sok++;
    printf("[STAGE 0] Done in %.2fs: Bank0=%d | ctrl_min_p50=%.1f b0_min_p50=%.1f ns | %d-pair SBDR=%d/%d (%.1f%%)\n",
           (double)(rdcntvct() - t0) / 1e9, c->n_b0, ci_med_d(vs, nv), ci_med_d(vb, nv),
           nv, sok, nv, nv > 0 ? 100.0 * sok / nv : 0.0);
    free(used);
    return c->n_b0 >= 64 ? 0 : -1;
}
