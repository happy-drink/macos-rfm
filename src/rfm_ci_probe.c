#include "rfm_common.h"
#include <unistd.h>

// Zero-counter-thread, CNTVCT-only Apple Silicon (M1/M2/M3/M4 & VM-safe) RFM probe
#define CI_TARGET_B0   1024
#define CI_SCAN_LIM    59999UL

static uint64_t g_crng = 0x243f6a8885a308d3ULL;

static inline uint64_t time_pair_vct(uint8_t *pa_u8, uint8_t *pb_u8) {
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

static inline uint64_t time_single_vct(uint8_t *addr) {
    volatile uint64_t *p = (volatile uint64_t *)addr;
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdcntvct();
    uint64_t v = *p;
    uint64_t dep = v;
    asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
    uint64_t b = rdcntvct();
    g_sink += v;
    return b - a;
}

static uint64_t med_u64_ci(uint64_t *a, int n) {
    uint64_t t[512]; int m = n < 512 ? n : 512;
    memcpy(t, a, (size_t)m * sizeof(uint64_t));
    qsort(t, (size_t)m, sizeof(uint64_t), cmp_u64);
    return t[m / 2];
}

static uint64_t burst_mlp8_vct(uint8_t **addrs, int n) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t t0 = rdcntvct(), acc = 0;
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        acc ^= *(volatile uint64_t *)addrs[i+0] ^ *(volatile uint64_t *)addrs[i+1]
             ^ *(volatile uint64_t *)addrs[i+2] ^ *(volatile uint64_t *)addrs[i+3]
             ^ *(volatile uint64_t *)addrs[i+4] ^ *(volatile uint64_t *)addrs[i+5]
             ^ *(volatile uint64_t *)addrs[i+6] ^ *(volatile uint64_t *)addrs[i+7];
    }
    for (; i < n; i++) acc ^= *(volatile uint64_t *)addrs[i];
    acc = load_dep_barrier(acc);
    uint64_t t1 = rdcntvct();
    g_sink += acc;
    return t1 - t0;
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint64_t frq = 0; asm volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    printf("[CI-RFM] cntfrq_el0 = %llu Hz (%.2f ns/tick)\n", (unsigned long long)frq, 1e9 / (double)frq);

    uint8_t *buf  = mmap(NULL, MAIN_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint8_t *tbuf = mmap(NULL, TBUF_SZ,     PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) tbuf[i] = (uint8_t)i;
    for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) buf[i] = (uint8_t)((i >> 14) ^ 0x5A);
    uint8_t *used = calloc(MAIN_NPAGES, 1);

    // 1. Seed discovery (M=160, 4 reps min-filter to defeat VM preemption!)
    const int M = 160;
    uint8_t *addrs[160];
    uint64_t rng = 0x13579bdf2468ace0ULL;
    for (int i = 0; i < M; i++) {
        size_t pg = (size_t)i * 64 + (rng % 61);
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        addrs[i] = buf + pg * PAGE_SZ; used[pg] = 1;
    }
    uint64_t *pmin = malloc((size_t)M * M * sizeof(uint64_t));
    for (size_t k = 0; k < (size_t)M * M; k++) pmin[k] = ~0ULL;
    for (int rep = 0; rep < 4; rep++) {
        for (int rd = 0; rd < M - 1; rd++) {
            evict_all_caches(tbuf); warm_tlb(addrs, M);
            for (int k = 0; k < M / 2; k++) {
                int u = (k == 0) ? 0 : 1 + (rd + k) % (M - 1);
                int v = (k == 0) ? 1 + rd : 1 + (rd + (M - 1) - k) % (M - 1);
                uint64_t ns = time_pair_vct(addrs[u], addrs[v]);
                int lo = u < v ? u : v, hi = u < v ? v : u;
                if (ns < pmin[lo * M + hi]) pmin[lo * M + hi] = ns;
            }
        }
    }
    size_t np = (size_t)M * (M - 1) / 2, ix = 0;
    uint64_t *ms = malloc(np * sizeof(uint64_t));
    for (int i = 0; i < M; i++) for (int j = i + 1; j < M; j++) ms[ix++] = pmin[i * M + j];
    qsort(ms, np, sizeof(uint64_t), cmp_u64);
    uint64_t pair_p50 = ms[np / 2];
    uint64_t cut = (uint64_t)((double)pair_p50 * 1.38);
    if (cut < pair_p50 + 60) cut = pair_p50 + 60;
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
    printf("[STAGE 0] Seed (M=%d, 4 reps): p50=%llu p98=%llu p99.5=%llu ns | cut=%llu | clique=%d\n",
           M, (unsigned long long)pair_p50, (unsigned long long)ms[np*98/100],
           (unsigned long long)ms[np*995/1000], (unsigned long long)cut, bsz);
    free(ms); free(pmin);
    if (bsz < 3) { printf("[ABORT] No SBDR clique found.\n"); return 1; }

    static uint8_t *bank0[CI_TARGET_B0], *spread[CI_TARGET_B0];
    int n_b0 = 0;
    for (int i = 0; i < bsz; i++) bank0[n_b0++] = addrs[bc[i]];

    // 2. Fast relative-threshold collection with 2-witness verification (no hardcoded 185ns gate!)
    uint64_t t_col = rdcntvct();
    uint8_t *cand[256], *raw[512];
    uint64_t bt[256], t1[256], t2[256];
    int rcnt = 0;
    const size_t pstep = 39989;
    for (int oi = 0; oi < 16 && n_b0 < CI_TARGET_B0; oi++) {
        size_t off = (size_t)oi * 0x400;
        for (size_t si = 0; si < CI_SCAN_LIM && n_b0 < CI_TARGET_B0; ) {
            int W = n_b0 < 256 ? n_b0 : 256;
            int cnt = 0;
            while (cnt < W && si < CI_SCAN_LIM) {
                size_t pg = (si * pstep + (size_t)oi * 7919) % CI_SCAN_LIM;
                si++;
                if (!used[pg]) cand[cnt++] = buf + pg * PAGE_SZ + off;
            }
            if (cnt == 0) break;
            uint8_t **wptr = bank0 + (n_b0 > W ? (n_b0 - W) : 0);
            evict_all_caches(tbuf); warm_tlb(wptr, cnt); warm_tlb(cand, cnt);
            for (int i = 0; i < cnt; i++) bt[i] = time_pair_vct(wptr[i], cand[i]);
            uint64_t ref = cnt >= 16 ? med_u64_ci(bt, cnt) : pair_p50;
            if (ref > pair_p50 * 2) continue; // skip noisy hypervisor batch
            uint64_t thr = (uint64_t)((double)ref * 1.38);
            if (thr < ref + 60) thr = ref + 60;
            for (int i = 0; i < cnt; i++) if (bt[i] >= thr && rcnt < 512) raw[rcnt++] = cand[i];

            if (rcnt >= (n_b0 < 64 ? n_b0 : 64) || (si >= CI_SCAN_LIM && rcnt > 0)) {
                int pos = 0;
                while (pos < rcnt && n_b0 < CI_TARGET_B0) {
                    int vw = n_b0 < 256 ? n_b0 : 256;
                    int ck = (rcnt - pos) < vw ? (rcnt - pos) : vw;
                    int bw = n_b0 > vw ? (n_b0 - vw) : 0;
                    uint8_t *w1[256], *w2[256];
                    for (int i = 0; i < ck; i++) {
                        w1[i] = bank0[bw + ((i + 1) % vw)];
                        w2[i] = bank0[bw + ((i + 2) % vw)];
                    }
                    evict_all_caches(tbuf); warm_tlb(w1, ck); warm_tlb(raw + pos, ck);
                    for (int i = 0; i < ck; i++) t1[i] = time_pair_vct(w1[i], raw[pos + i]);
                    evict_all_caches(tbuf); warm_tlb(w2, ck); warm_tlb(raw + pos, ck);
                    for (int i = 0; i < ck; i++) t2[i] = time_pair_vct(w2[i], raw[pos + i]);
                    for (int i = 0; i < ck && n_b0 < CI_TARGET_B0; i++) {
                        if (t1[i] >= cut && t2[i] >= cut) {
                            size_t pg = (size_t)(raw[pos + i] - buf) / PAGE_SZ;
                            if (!used[pg]) { used[pg] = 1; bank0[n_b0++] = raw[pos + i]; }
                        }
                    }
                    pos += ck;
                }
                rcnt = 0;
            }
        }
    }
    // Build Spread control & verify 50-pair SBDR purity
    size_t sp = 17;
    for (int i = 0; i < n_b0; i++) {
        while (used[sp % CI_SCAN_LIM]) sp = (sp + 1) % CI_SCAN_LIM;
        used[sp % CI_SCAN_LIM] = 4;
        spread[i] = buf + (sp % CI_SCAN_LIM) * PAGE_SZ + ((size_t)(i & 7) * 0x800);
        sp = (sp + pstep) % CI_SCAN_LIM;
    }
    int nv = n_b0 >= 100 ? 50 : n_b0 / 2, sok = 0;
    uint64_t v_b0[50], v_sp[50];
    evict_all_caches(tbuf);
    for (int i = 0; i < nv; i++) {
        warm_tlb(&bank0[2*i], 2); warm_tlb(&spread[2*i], 2);
        v_sp[i] = time_pair_vct(spread[2*i], spread[2*i+1]);
        v_b0[i] = time_pair_vct(bank0[2*i], bank0[2*i+1]);
    }
    uint64_t vref = med_u64_ci(v_sp, nv);
    for (int i = 0; i < nv; i++) if (v_b0[i] >= (uint64_t)((double)vref * 1.32)) sok++;
    printf("[STAGE 0] Collected Bank0=%d in %.2fs | ctrl_med=%llu b0_med=%llu ns | %d-pair SBDR=%d/%d (%.1f%%)\n",
           n_b0, (double)(rdcntvct() - t_col) / 1e9,
           (unsigned long long)vref, (unsigned long long)med_u64_ci(v_b0, nv),
           nv, sok, nv, 100.0 * sok / nv);

    // 3. Burst-Length Sweep (N=16..n_b0, 12 reps median via pure CNTVCT_EL0!)
    printf("\n=== STAGE 2 (VM-Safe CNTVCT): Bank0 vs Spread Burst-Length Sweep ===\n");
    printf("  %5s | %9s %8s %8s | %9s %8s | %7s\n", "N", "B0_us", "ns/ACT", "dT/dN", "SP_us", "ns/ld", "ACT/3.9");
    const int Ns[] = {16, 32, 64, 128, 192, 256, 384, 512, 768, 1024};
    double prev_b = 0.0; int prev_n = 0;
    for (int ni = 0; ni < 10; ni++) {
        int N = Ns[ni]; if (N > n_b0) break;
        uint64_t bts[12], sts[12];
        for (int r = 0; r < 12; r++) {
            evict_all_caches(tbuf); warm_tlb(bank0, N); warm_ptrs(bank0, N);
            bts[r] = burst_mlp8_vct(bank0, N);
            evict_all_caches(tbuf); warm_tlb(spread, N); warm_ptrs(spread, N);
            sts[r] = burst_mlp8_vct(spread, N);
        }
        double b_ns = (double)med_u64_ci(bts, 12), s_ns = (double)med_u64_ci(sts, 12);
        double dtdn = (ni == 0) ? (b_ns / N) : ((b_ns - prev_b) / (double)(N - prev_n));
        printf("  %5d | %9.2f %8.2f %8.2f | %9.2f %8.2f | %7.1f\n",
               N, b_ns / 1000.0, b_ns / N, dtdn, s_ns / 1000.0, s_ns / N, 3900.0 / (b_ns / N));
        prev_b = b_ns; prev_n = N;
    }

    // 4. Serialized Bank0 REFpb + Anomaly Trace (512 loads x 10 trials)
    printf("\n=== STAGE 1 (VM-Safe CNTVCT): Serialized Bank0 Latency & Spike Profile ===\n");
    int NS = n_b0 >= 512 ? 512 : n_b0;
    uint64_t *ls = malloc((size_t)(10 * NS) * sizeof(uint64_t));
    int n_ls = 0;
    for (int tr = 0; tr < 10; tr++) {
        evict_all_caches(tbuf); warm_tlb(bank0, NS);
        for (int i = 0; i < NS; i++) ls[n_ls++] = time_single_vct(bank0[i]);
    }
    qsort(ls, (size_t)n_ls, sizeof(uint64_t), cmp_u64);
    uint64_t p50 = ls[n_ls / 2];
    int s100 = 0, s180 = 0;
    for (int i = 0; i < n_ls; i++) { if (ls[i] > p50 + 100) s100++; if (ls[i] > p50 + 180) s180++; }
    printf("  Bank0 (%d loads): p10=%llu p50=%llu p90=%llu p95=%llu p99=%llu max=%llu ns | >p50+100:%d >p50+180:%d\n",
           n_ls, (unsigned long long)ls[n_ls/10], (unsigned long long)p50, (unsigned long long)ls[n_ls*9/10],
           (unsigned long long)ls[n_ls*95/100], (unsigned long long)ls[n_ls*99/100], (unsigned long long)ls[n_ls-1],
           s100, s180);
    free(ls); free(used); (void)g_crng;
    return 0;
}
