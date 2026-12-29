#include "rfm_common.h"
#include <unistd.h>

#define LONG_BUF_SZ     (2048UL * 1024 * 1024)
#define LONG_NPAGES     (LONG_BUF_SZ / PAGE_SZ)
#define LONG_TARGET_B0  6144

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

typedef struct {
    uint8_t *base;
    size_t len;
    _Atomic int *run;
} HeatArg;

static void *heater_fn(void *p) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    HeatArg *a = (HeatArg *)p;
    uint64_t s = 0;
    while (atomic_load_explicit(a->run, memory_order_relaxed)) {
        for (size_t i = 0; i < a->len; i += 512) {
            s += *(volatile uint64_t *)(a->base + i)
               + *(volatile uint64_t *)(a->base + i + 128)
               + *(volatile uint64_t *)(a->base + i + 256)
               + *(volatile uint64_t *)(a->base + i + 384);
        }
    }
    g_sink += s;
    return NULL;
}

static void heat_for_ms(uint8_t *buf, int ms) {
    _Atomic int run = 1;
    HeatArg ha[4];
    pthread_t th[4];
    size_t slice = 64UL * 1024 * 1024;
    for (int i = 0; i < 4; i++) {
        ha[i].base = buf + (size_t)(i + 1) * slice;
        ha[i].len  = slice;
        ha[i].run  = &run;
        pthread_create(&th[i], NULL, heater_fn, &ha[i]);
    }
    usleep((useconds_t)ms * 1000U);
    atomic_store_explicit(&run, 0, memory_order_release);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
}

// Measure current REFpb period (0.125us fine bins across 1.5..11.0us!)
static double sample_refpb(LongCtx *ctx, const char *label) {
    const int N = 450, TR = 12;
    uint8_t **pr = ctx->bank0 + 1000;
    uint64_t tk[N], ts[N];
    double *al = malloc((size_t)TR * N * sizeof(double));
    double *at = malloc((size_t)TR * N * sizeof(double));
    double *sr = malloc((size_t)TR * N * sizeof(double));
    for (int tr = 0; tr < TR; tr++) {
        evict_all_caches(ctx->tbuf); warm_tlb(pr, N);
        uint64_t v0 = rdcntvct(), c0 = rdctr();
        for (int i = 0; i < N; i++) {
            uint64_t a = rdctr();
            volatile uint64_t *p = (volatile uint64_t *)pr[i];
            uint64_t v = *p, dep = v;
            asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
            uint64_t b = rdctr();
            g_sink += v; tk[i] = b - a; ts[i] = a - c0;
        }
        uint64_t v1 = rdcntvct(), c1 = rdctr();
        double ins = (double)(v1 - v0) / (double)(c1 - c0);
        for (int i = 0; i < N; i++) {
            al[tr * N + i] = tk[i] * ins;
            at[tr * N + i] = ts[i] * ins / 1000.0;
        }
    }
    size_t tot = (size_t)TR * N;
    memcpy(sr, al, tot * sizeof(double));
    qsort(sr, tot, sizeof(double), cmp_dbl);
    double p50 = sr[tot / 2];

    // Fine 0.125us bins from 1.50us to 11.00us (76 bins)
    int hist[80] = {0};
    double dts[1024]; int ndt = 0;
    for (int tr = 0; tr < TR; tr++) {
        double pt = -1.0;
        for (int i = 0; i < N; i++) {
            if (al[tr * N + i] > p50 + 85.0) {
                if (pt >= 0.0) {
                    double dt = at[tr * N + i] - pt;
                    if (dt >= 1.5 && dt < 11.0) {
                        int b = (int)((dt - 1.5) / 0.125);
                        if (b >= 0 && b < 76) hist[b]++;
                        if (ndt < 1024) dts[ndt++] = dt;
                    }
                }
                pt = at[tr * N + i];
            }
        }
    }
    int best_b = 0, best_c = 0;
    for (int b = 0; b < 75; b++) {
        int s = hist[b] + hist[b + 1];
        if (s > best_c) { best_c = s; best_b = b; }
    }
    // Compute exact mean inside [peak - 0.3us, peak + 0.3us]
    double pk_est = 1.5 + (best_b + 1.0) * 0.125;
    double sum = 0.0; int cnt = 0;
    for (int k = 0; k < ndt; k++) {
        if (fabs(dts[k] - pk_est) < 0.35) { sum += dts[k]; cnt++; }
    }
    double pk_exact = cnt > 0 ? (sum / cnt) : pk_est;
    printf("  %-14s | p50=%5.1fns p99=%5.1fns | REFpb peak = %5.3f us (%2d/%3d hits in +-0.35us)\n",
           label, p50, sr[tot*99/100], pk_exact, cnt, ndt);
    free(al); free(at); free(sr);
    return pk_exact;
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    LongCtx *ctx = calloc(1, sizeof(LongCtx));
    ctx->tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx->buf  = mmap(NULL, LONG_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx->tbuf[i] = (uint8_t)(i >> 14);
    for (size_t i = 0; i < LONG_BUF_SZ; i += PAGE_SZ) ctx->buf[i] = (uint8_t)((i >> 14) ^ 0xA5);

    pthread_t th = ctr_start();
    for (int w = 0; w < 15; w++) evict_all_caches(ctx->tbuf);
    ctx->ns_per_tick = ctr_calibrate(40000000ULL);
    if (collect_long_pools(ctx) != 0) return 1;
    fflush(stdout);

    printf("\n================ TEST J1: 4-Thread Thermal Warmup REFpb Curve (0s -> 20s) ================\n");
    sample_refpb(ctx, "Heat t= 0.0s"); fflush(stdout);
    for (int step = 1; step <= 8; step++) {
        ctr_pause();
        heat_for_ms(ctx->buf, 2500);
        ctr_resume();
        char lbl[32]; snprintf(lbl, sizeof(lbl), "Heat t=%4.1fs", step * 2.5);
        sample_refpb(ctx, lbl); fflush(stdout);
    }

    printf("\n================ TEST J2: Peak-Temp Bank0(6144) Q1..Q4 RFM Check ================\n");
    ctr_pause();
    const int BNs[] = {256, 1536, 3072, 4608, 6144};
    double bp[5];
    for (int bi = 0; bi < 5; bi++) {
        int N = BNs[bi]; double ts[12];
        for (int r = 0; r < 12; r++) {
            evict_all_caches(ctx->tbuf); warm_tlb(ctx->bank0, N < 1800 ? N : 1800);
            ts[r] = (double)burst_rd(ctx->bank0, N);
        }
        qsort(ts, 12, sizeof(double), cmp_dbl); bp[bi] = ts[6];
        printf("  PeakTemp Bank0 N=%4d: T_p50=%7.2f us (%.2f ns/ACT)\n", N, bp[bi]/1000.0, bp[bi]/N);
    }
    printf("  [PeakTemp Quarter Slopes] Q1=%.2f | Q2=%.2f | Q3=%.2f | Q4=%.2f ns/ACT\n",
           (bp[1]-bp[0])/1280.0, (bp[2]-bp[1])/1536.0, (bp[3]-bp[2])/1536.0, (bp[4]-bp[3])/1536.0);
    fflush(stdout);

    printf("\n================ TEST J3: Cooldown REFpb Recovery Curve (0s -> 15s) ================\n");
    for (int step = 1; step <= 5; step++) {
        usleep(3000000);
        ctr_resume();
        for (int w = 0; w < 5; w++) evict_all_caches(ctx->tbuf);
        char lbl[32]; snprintf(lbl, sizeof(lbl), "Cool +%2ds", step * 3);
        sample_refpb(ctx, lbl); fflush(stdout);
        ctr_pause();
    }

    ctr_stop(th);
    munmap(ctx->buf, LONG_BUF_SZ); munmap(ctx->tbuf, TBUF_SZ); free(ctx);
    return 0;
}
