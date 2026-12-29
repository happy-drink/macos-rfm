#include "rfm_common.h"
#include <unistd.h>

#define CI_TARGET_B0   1024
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

void ci_evict(CiCtx *c);
int ci_collect_bank0(CiCtx *c);

static inline void ci_warm_page_tlb_p(uint8_t *addr) {
    uintptr_t base = (uintptr_t)addr & ~(uintptr_t)(PAGE_SZ - 1);
    size_t off = (uintptr_t)addr - base;
    g_sink += *(volatile uint64_t *)(base + ((off < 8192) ? 8192 : 0));
}

static inline uint64_t ci_single_vct(uint8_t *addr) {
    ci_warm_page_tlb_p(addr);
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

static uint64_t ci_burst_slice(uint8_t **addrs, int start, int len) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t t0 = rdcntvct(), acc = 0;
    int i = start, end = start + len;
    for (; i + 8 <= end; i += 8) {
        acc ^= *(volatile uint64_t *)addrs[i+0] ^ *(volatile uint64_t *)addrs[i+1]
             ^ *(volatile uint64_t *)addrs[i+2] ^ *(volatile uint64_t *)addrs[i+3]
             ^ *(volatile uint64_t *)addrs[i+4] ^ *(volatile uint64_t *)addrs[i+5]
             ^ *(volatile uint64_t *)addrs[i+6] ^ *(volatile uint64_t *)addrs[i+7];
    }
    for (; i < end; i++) acc ^= *(volatile uint64_t *)addrs[i];
    acc = load_dep_barrier(acc);
    uint64_t t1 = rdcntvct();
    g_sink += acc;
    return t1 - t0;
}

static uint64_t med_arr(uint64_t *a, int n) {
    uint64_t t[128]; int m = n < 128 ? n : 128;
    memcpy(t, a, (size_t)m * sizeof(uint64_t));
    qsort(t, (size_t)m, sizeof(uint64_t), cmp_u64);
    return t[m / 2];
}

static void auto_size_slc(CiCtx *c) {
    printf("=== SLC SIZE AUTO-DISCOVERY (64-page cold median after eviction) ===\n");
    uint8_t *pts[64];
    for (int i = 0; i < 64; i++) pts[i] = c->buf + (size_t)(200 + i * 37) * PAGE_SZ;
    // Warm CPU frequency first
    c->evict_sz = 64UL * 1024 * 1024; c->evict_passes = 1;
    for (int w = 0; w < 4; w++) ci_evict(c);

    const size_t mbs[] = {16, 32, 48, 64, 96, 128, 192, 256};
    uint64_t lats[8];
    for (int mi = 0; mi < 8; mi++) {
        c->evict_sz = mbs[mi] * 1024UL * 1024UL;
        c->evict_passes = (mbs[mi] <= 64) ? 2 : 1;
        // Bring all 64 targets hot into L1/L2/SLC first
        for (int i = 0; i < 64; i++) g_sink += *(volatile uint64_t *)pts[i];
        asm volatile("dsb sy\n\tisb" ::: "memory");
        uint64_t e0 = rdcntvct();
        ci_evict(c);
        uint64_t e1 = rdcntvct();
        warm_tlb(pts, 64);
        uint64_t ls[64];
        for (int i = 0; i < 64; i++) ls[i] = ci_single_vct(pts[i]);
        qsort(ls, 64, sizeof(uint64_t), cmp_u64);
        lats[mi] = ls[32];
        printf("  evict=%3zu MB (%d pass, %5.2f ms) -> target_p50=%4llu ns (p90=%4llu ns)\n",
               mbs[mi], c->evict_passes, (double)(e1 - e0) / 1e6,
               (unsigned long long)lats[mi], (unsigned long long)ls[57]);
    }
    // Pick smallest >=48MB that reaches >= 90% of the 256MB DRAM plateau!
    uint64_t plateau = lats[7];
    if (lats[6] > plateau) plateau = lats[6];
    int pick = 7;
    for (int mi = 2; mi < 8; mi++) {
        if (lats[mi] * 10 >= plateau * 9) { pick = mi; break; }
    }
    c->evict_sz = mbs[pick] * 1024UL * 1024UL;
    c->evict_passes = (mbs[pick] <= 128) ? 2 : 1;
    printf("  -> Selected evict_sz = %zu MB (%d pass), DRAM plateau = %llu ns\n\n",
           mbs[pick], c->evict_passes, (unsigned long long)plateau);
}

static void run_stage1_ref(CiCtx *c) {
    printf("\n=== STAGE 1: Positive Control (Serialized Bank0 REFpb Detection) ===\n");
    int NS = c->n_b0 >= 512 ? 512 : c->n_b0;
    uint64_t *ls = malloc((size_t)(12 * NS) * sizeof(uint64_t));
    uint64_t *ts = malloc((size_t)(12 * NS) * sizeof(uint64_t));
    int n_ls = 0;
    for (int tr = 0; tr < 12; tr++) {
        ci_evict(c); warm_tlb(c->bank0, NS);
        uint64_t t_base = rdcntvct();
        for (int i = 0; i < NS; i++) {
            uint64_t t_now = rdcntvct() - t_base;
            uint64_t d = ci_single_vct(c->bank0[i]);
            ls[n_ls] = d; ts[n_ls] = (uint64_t)tr * 1000000000ULL + t_now;
            n_ls++;
        }
    }
    uint64_t *sr = malloc((size_t)n_ls * sizeof(uint64_t));
    memcpy(sr, ls, (size_t)n_ls * sizeof(uint64_t));
    qsort(sr, (size_t)n_ls, sizeof(uint64_t), cmp_u64);
    uint64_t p50 = sr[n_ls / 2];
    uint64_t spk_thr = p50 + 75;
    int bins[24] = {0}, spk_cnt = 0;
    uint64_t prev_t = 0; int prev_tr = -1;
    for (int i = 0; i < n_ls; i++) {
        if (ls[i] >= spk_thr) {
            spk_cnt++;
            int tr = (int)(ts[i] / 1000000000ULL);
            uint64_t t = ts[i] % 1000000000ULL;
            if (tr == prev_tr && t > prev_t) {
                int b = (int)((t - prev_t) / 500);
                if (b >= 0 && b < 24) bins[b]++;
            }
            prev_tr = tr; prev_t = t;
        }
    }
    printf("  Bank0 (%d loads): p10=%llu p50=%llu p90=%llu p95=%llu p99=%llu max=%llu ns | spk(>=p50+75)=%d\n",
           n_ls, (unsigned long long)sr[n_ls/10], (unsigned long long)p50,
           (unsigned long long)sr[n_ls*9/10], (unsigned long long)sr[n_ls*95/100],
           (unsigned long long)sr[n_ls*99/100], (unsigned long long)sr[n_ls-1], spk_cnt);
    printf("  Inter-spike dt histogram (0.5us bins, 0..12us):");
    for (int b = 0; b < 24; b++) if (bins[b] >= 3) printf(" [%.1f-%.1f]=%d", b*0.5, (b+1)*0.5, bins[b]);
    printf("\n");
    free(ls); free(ts); free(sr);
}

static void run_stage2_burst(CiCtx *c) {
    printf("\n=== STAGE 2: Bank0 vs Spread Burst-Length Sweep (15-rep median CNTVCT) ===\n");
    printf("  %5s | %9s %8s %8s | %9s %8s | %7s\n", "N", "B0_us", "ns/ACT", "dT/dN", "SP_us", "ns/ld", "ACT/3.9");
    const int Ns[] = {16, 32, 64, 128, 256, 384, 512, 768, 1024};
    double prev_b = 0; int prev_n = 0;
    for (int ni = 0; ni < 9; ni++) {
        int N = Ns[ni]; if (N > c->n_b0) break;
        uint64_t bts[15], sts[15];
        for (int r = 0; r < 15; r++) {
            ci_evict(c); warm_tlb(c->bank0, N); warm_ptrs(c->bank0, N);
            bts[r] = ci_burst_slice(c->bank0, 0, N);
            ci_evict(c); warm_tlb(c->spread, N); warm_ptrs(c->spread, N);
            sts[r] = ci_burst_slice(c->spread, 0, N);
        }
        double b_ns = (double)med_arr(bts, 15), s_ns = (double)med_arr(sts, 15);
        double dtdn = (ni == 0) ? (b_ns / N) : ((b_ns - prev_b) / (double)(N - prev_n));
        printf("  %5d | %9.2f %8.2f %8.2f | %9.2f %8.2f | %7.1f\n",
               N, b_ns / 1000.0, b_ns / N, dtdn, s_ns / 1000.0, s_ns / N, 3900.0 / (b_ns / N));
        prev_b = b_ns; prev_n = N;
    }
    int N = (c->n_b0 / 8) * 8, osz = N / 8;
    if (osz >= 8) {
        double oct[8] = {0};
        for (int r = 0; r < 9; r++) {
            ci_evict(c); warm_tlb(c->bank0, N); warm_ptrs(c->bank0, N);
            for (int o = 0; o < 8; o++) oct[o] += (double)ci_burst_slice(c->bank0, o * osz, osz) / (double)osz;
        }
        printf("  Full Bank0 (%d rows, %d/octile) Octiles (ns/ACT):", N, osz);
        for (int o = 0; o < 8; o++) printf(" O%d=%.2f", o, oct[o] / 9.0);
        printf("\n");
    }
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint64_t frq = 0; asm volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    printf("[CI-RFM v3] cntfrq_el0 = %llu Hz (%.2f ns/tick)\n", (unsigned long long)frq, 1e9 / (double)frq);

    CiCtx ctx; memset(&ctx, 0, sizeof(ctx));
    ctx.buf  = mmap(NULL, MAIN_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx.tbuf = mmap(NULL, CI_TBUF_MAX, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < CI_TBUF_MAX; i += PAGE_SZ) ctx.tbuf[i] = (uint8_t)i;
    for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)((i >> 14) ^ 0x5A);

    auto_size_slc(&ctx);
    pthread_t th = ctr_start();
    int rc = ci_collect_bank0(&ctx);
    ctr_pause();
    if (rc != 0) { printf("[ABORT] Bank0 collection failed.\n"); ctr_stop(th); return 1; }
    run_stage1_ref(&ctx);
    run_stage2_burst(&ctx);
    ctr_stop(th);
    return 0;
}
