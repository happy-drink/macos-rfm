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
    uint64_t pair_p50;
    uint64_t pair_p99;
    uint64_t pair_p999;
    uint64_t sbdr_cut;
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
    size_t woff = (off < 8192) ? 8192 : 0; // opposite 8KB half of SAME 16KB page (diff DCS!)
    g_sink += *(volatile uint64_t *)(base + woff);
}

static inline uint64_t ci_pair_vct(uint8_t *pa_u8, uint8_t *pb_u8) {
    ci_warm_page_tlb(pa_u8);
    ci_warm_page_tlb(pb_u8);
    volatile uint64_t *pa = (volatile uint64_t *)pa_u8;
    volatile uint64_t *pb = (volatile uint64_t *)pb_u8;
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdcntvct();
    uint64_t va = *pa;
    uint64_t vb = *pb;
    uint64_t dep = va ^ vb;
    asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
    uint64_t b = rdcntvct();
    g_sink += va + vb;
    return b - a;
}

static uint64_t ci_med(uint64_t *a, int n) {
    uint64_t t[512]; int m = n < 512 ? n : 512;
    memcpy(t, a, (size_t)m * sizeof(uint64_t));
    qsort(t, (size_t)m, sizeof(uint64_t), cmp_u64);
    return t[m / 2];
}

static void ci_verify_3w(CiCtx *c, uint8_t **raw, int *rcnt, uint8_t *used, int anchor_lim) {
    int n = *rcnt, pos = 0;
    while (pos < n && c->n_b0 < CI_TARGET_B0) {
        int W = anchor_lim < 256 ? anchor_lim : 256;
        int ck = (n - pos) < W ? (n - pos) : W;
        uint8_t *w[3][256];
        uint64_t t[3][256];
        for (int r = 0; r < 3; r++) {
            for (int i = 0; i < ck; i++) w[r][i] = c->bank0[(i * 3 + r + 1) % anchor_lim];
            ci_evict(c); warm_tlb(w[r], ck); warm_tlb(raw + pos, ck);
            for (int i = 0; i < ck; i++) t[r][i] = ci_pair_vct(w[r][i], raw[pos + i]);
        }
        for (int i = 0; i < ck && c->n_b0 < CI_TARGET_B0; i++) {
            uint64_t mn = t[0][i];
            if (t[1][i] < mn) mn = t[1][i];
            if (t[2][i] < mn) mn = t[2][i];
            if (mn >= c->sbdr_cut) {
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

    // 1. Seed discovery (M=256 -> 32,640 pairs, 4-rep min: resolves 128, 256, and 512 banks!)
    const int M = 256;
    uint8_t *addrs[256];
    uint64_t rng = 0x13579bdf2468ace0ULL;
    for (int i = 0; i < M; i++) {
        size_t pg = (size_t)i * 64 + (rng % 61);
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        addrs[i] = c->buf + pg * PAGE_SZ; used[pg] = 1;
    }
    uint64_t *pmin = malloc((size_t)M * M * sizeof(uint64_t));
    for (size_t k = 0; k < (size_t)M * M; k++) pmin[k] = ~0ULL;
    for (int rep = 0; rep < 4; rep++) {
        for (int rd = 0; rd < M - 1; rd++) {
            ci_evict(c); warm_tlb(addrs, M);
            for (int k = 0; k < M / 2; k++) {
                int u = (k == 0) ? 0 : 1 + (rd + k) % (M - 1);
                int v = (k == 0) ? 1 + rd : 1 + (rd + (M - 1) - k) % (M - 1);
                uint64_t ns = ci_pair_vct(addrs[u], addrs[v]);
                int lo = u < v ? u : v, hi = u < v ? v : u;
                if (ns < pmin[lo * M + hi]) pmin[lo * M + hi] = ns;
            }
        }
    }
    size_t np = (size_t)M * (M - 1) / 2, ix = 0;
    uint64_t *ms = malloc(np * sizeof(uint64_t));
    for (int i = 0; i < M; i++) for (int j = i + 1; j < M; j++) ms[ix++] = pmin[i * M + j];
    qsort(ms, np, sizeof(uint64_t), cmp_u64);
    // Cap sbdr_cut using (p98, p99.5) chasm AND <= p50*1.85 so VM p99.9 noise never drags cut too high!
    uint64_t p98 = ms[np * 98 / 100];
    uint64_t p995 = ms[np * 995 / 1000];
    c->pair_p50  = ms[np / 2];
    c->pair_p99  = ms[np * 990 / 1000];
    c->pair_p999 = ms[np * 999 / 1000];
    uint64_t cut_hi = (uint64_t)((double)c->pair_p50 * 1.80);
    c->sbdr_cut = (p98 + p995) / 2;
    if (c->sbdr_cut > cut_hi) c->sbdr_cut = cut_hi;
    if (c->sbdr_cut <= p98) c->sbdr_cut = p98 + 45;
    if (c->sbdr_cut < c->pair_p50 + 60) c->sbdr_cut = c->pair_p50 + 60;

    // Print exact 42ns bucket histogram of 4-rep min pair latencies (shows true SBDR peak!)
    int hist[12] = {0};
    for (size_t k = 0; k < np; k++) {
        int b = (int)(ms[k] / 42);
        if (b < 0) b = 0;
        if (b > 11) b = 11;
        hist[b]++;
    }
    printf("[STAGE 0] Seed (M=%d, %zu pairs, 4-rep min):\n", M, np);
    printf("  p50=%llu p95=%llu p98=%llu p99.0=%llu p99.3=%llu p99.5=%llu p99.7=%llu p99.8=%llu p99.9=%llu max=%llu ns\n",
           (unsigned long long)ms[np/2], (unsigned long long)ms[np*95/100], (unsigned long long)p98,
           (unsigned long long)ms[np*990/1000], (unsigned long long)ms[np*993/1000],
           (unsigned long long)p995, (unsigned long long)ms[np*997/1000],
           (unsigned long long)ms[np*998/1000], (unsigned long long)ms[np*999/1000],
           (unsigned long long)ms[np-1]);
    printf("  42ns-hist:");
    for (int b = 1; b < 12; b++) if (hist[b] > 0) printf(" [%d]=%d", b * 42, hist[b]);
    printf("\n");

    int over_cut = 0;
    for (size_t k = 0; k < np; k++) if (ms[k] >= c->sbdr_cut) over_cut++;
    int bc[32], bsz = 0;
    for (int i = 0; i < M; i++) {
        int cl[32], sz = 1; cl[0] = i;
        for (int j = 0; j < M && sz < 32; j++) {
            if (j == i) continue;
            int ok = 1;
            for (int k = 0; k < sz; k++) {
                int a = cl[k], b = j, lo = a < b ? a : b, hi = a < b ? b : a;
                if (pmin[lo * M + hi] < c->sbdr_cut) { ok = 0; break; }
            }
            if (ok) cl[sz++] = j;
        }
        if (sz > bsz) { bsz = sz; memcpy(bc, cl, (size_t)sz * sizeof(int)); }
    }
    printf("  chasm_cut=%llu ns | pairs>=cut: %d/%zu (%.3f%% -> est ~%.0f banks) | clique=%d\n",
           (unsigned long long)c->sbdr_cut, over_cut, np, 100.0 * over_cut / np,
           over_cut > 0 ? (double)np / over_cut : 0.0, bsz);
    free(ms); free(pmin);
    if (bsz < 2) { free(used); return -1; }
    for (int i = 0; i < bsz; i++) c->bank0[c->n_b0++] = addrs[bc[i]];

    // 2. 2-rep-min screen + 3-witness verify (capped at 120s so CI stays fast!)
    uint8_t *cand[256], *raw[512];
    uint64_t b1[256], b2[256];
    int rcnt = 0;
    const size_t pstep = 39989;
    for (int oi = 0; oi < 24 && c->n_b0 < CI_TARGET_B0; oi++) {
        size_t off = (size_t)(oi & 15) * 0x400 + ((oi >= 16) ? 0x200 : 0);
        for (size_t si = 0; si < CI_SCAN_LIM && c->n_b0 < CI_TARGET_B0; ) {
            if ((rdcntvct() - t0) > 120000000000ULL) goto done_collect;
            int anchor = c->n_b0 < 256 ? c->n_b0 : 256;
            int cnt = 0;
            while (cnt < anchor && si < CI_SCAN_LIM) {
                size_t pg = (si * pstep + (size_t)oi * 7919) % CI_SCAN_LIM;
                si++;
                if (!used[pg]) cand[cnt++] = c->buf + pg * PAGE_SZ + off;
            }
            if (cnt == 0) break;
            ci_evict(c); warm_tlb(c->bank0, cnt); warm_tlb(cand, cnt);
            for (int i = 0; i < cnt; i++) b1[i] = ci_pair_vct(c->bank0[i], cand[i]);
            ci_evict(c); warm_tlb(c->bank0, cnt); warm_tlb(cand, cnt);
            for (int i = 0; i < cnt; i++) b2[i] = ci_pair_vct(c->bank0[(i + 1) % anchor], cand[i]);
            for (int i = 0; i < cnt; i++) {
                uint64_t mn = b1[i] < b2[i] ? b1[i] : b2[i];
                if (mn >= c->sbdr_cut && rcnt < 512) raw[rcnt++] = cand[i];
            }
            if (rcnt >= (anchor < 64 ? anchor : 64) || (si >= CI_SCAN_LIM && rcnt > 0)) {
                ci_verify_3w(c, raw, &rcnt, used, anchor);
            }
        }
        if (rcnt > 0) ci_verify_3w(c, raw, &rcnt, used, c->n_b0 < 256 ? c->n_b0 : 256);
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
    uint64_t vb[50], vs[50];
    for (int i = 0; i < nv; i++) { vb[i] = ~0ULL; vs[i] = ~0ULL; }
    for (int r = 0; r < 3; r++) {
        ci_evict(c);
        for (int i = 0; i < nv; i++) {
            warm_tlb(&c->bank0[2*i], 2); warm_tlb(&c->spread[2*i], 2);
            uint64_t ts = ci_pair_vct(c->spread[2*i], c->spread[2*i+1]);
            uint64_t tb = ci_pair_vct(c->bank0[2*i], c->bank0[2*i+1]);
            if (ts < vs[i]) vs[i] = ts;
            if (tb < vb[i]) vb[i] = tb;
        }
    }
    for (int i = 0; i < nv; i++) if (vb[i] >= c->sbdr_cut) sok++;
    printf("[STAGE 0] Done in %.2fs: Bank0=%d | ctrl_min_p50=%llu b0_min_p50=%llu ns | %d-pair SBDR=%d/%d (%.1f%%)\n",
           (double)(rdcntvct() - t0) / 1e9, c->n_b0,
           (unsigned long long)ci_med(vs, nv), (unsigned long long)ci_med(vb, nv),
           nv, sok, nv, nv > 0 ? 100.0 * sok / nv : 0.0);
    free(used);
    return c->n_b0 >= 64 ? 0 : -1;
}
