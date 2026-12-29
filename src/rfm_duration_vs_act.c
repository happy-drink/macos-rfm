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

static uint64_t burst_paced(uint8_t **addrs, int n, uint64_t spin_per_8) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdcntvct(), acc = 0;
    for (int i = 0; i + 8 <= n; i += 8) {
        acc ^= *(volatile uint64_t *)addrs[i+0] ^ *(volatile uint64_t *)addrs[i+1]
             ^ *(volatile uint64_t *)addrs[i+2] ^ *(volatile uint64_t *)addrs[i+3]
             ^ *(volatile uint64_t *)addrs[i+4] ^ *(volatile uint64_t *)addrs[i+5]
             ^ *(volatile uint64_t *)addrs[i+6] ^ *(volatile uint64_t *)addrs[i+7];
        if (spin_per_8 > 0) {
            acc = load_dep_barrier(acc);
            spin_ns(spin_per_8);
        }
    }
    g_sink += load_dep_barrier(acc);
    return rdcntvct() - a;
}

static void cool_f6(uint8_t *tbuf) {
    ctr_pause(); usleep(50000); ctr_resume();
    for (int w = 0; w < 6; w++) evict_all_caches(tbuf);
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

    // Discriminator: separate ACT count vs Burst Duration!
    struct { const char *name; int n; uint64_t sp8; int use_spread; } conds[] = {
        {"0:Idle(0)",          0,    0, 0},
        {"1:B0(48) fast",     48,    0, 0},
        {"2:B0(48) ~6.5us",   48,  500, 0},
        {"3:B0(96) fast",     96,    0, 0},
        {"4:B0(32) ~8.5us",   32, 1500, 0},
        {"5:B0(128) fast",   128,    0, 0},
        {"6:B0(128) ~16us",  128,  450, 0},
        {"7:B0(256) fast",   256,    0, 0},
        {"8:Spread(128) ~8u",128,  380, 1},
    };
    const int NC = (int)(sizeof(conds) / sizeof(conds[0]));
    const int N_PROBE = 200, REPS = 50;
    uint8_t **probes = ctx->bank0 + (ctx->n_b0 - 400);
    uint64_t tk[N_PROBE], ts[N_PROBE];
    double *all_l = malloc((size_t)REPS * N_PROBE * sizeof(double));
    double *all_t = malloc((size_t)REPS * N_PROBE * sizeof(double));
    double *sr    = malloc((size_t)REPS * N_PROBE * sizeof(double));

    printf("\n================ TEST E: Duration vs ACT-Count Discriminator (50 reps x 200 probes) ================\n");
    printf("  %-18s | %6s | %5s | %8s | %7s %7s | %6s %6s\n",
           "Condition", "dur_us", "p50", "0-1us(%)", "1-5us", "5-30us", "amp01", "amp530");

    for (int ci = 0; ci < NC; ci++) {
        if ((ci % 2) == 0) cool_f6(ctx->tbuf);
        double dsum = 0.0;
        for (int r = 0; r < REPS; r++) {
            evict_all_caches(ctx->tbuf);
            warm_tlb(probes, N_PROBE);
            if (conds[ci].n > 0) {
                uint8_t **src = conds[ci].use_spread ? ctx->spread : ctx->bank0;
                warm_tlb(src, conds[ci].n);
                dsum += (double)burst_paced(src, conds[ci].n, conds[ci].sp8);
            }
            uint64_t v0 = rdcntvct(), c0 = rdctr();
            for (int i = 0; i < N_PROBE; i++) {
                uint64_t a = rdctr();
                volatile uint64_t *p = (volatile uint64_t *)probes[i];
                uint64_t v = *p, dep = v;
                asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
                uint64_t b = rdctr();
                g_sink += v;
                tk[i] = b - a; ts[i] = a - c0;
            }
            uint64_t v1 = rdcntvct(), c1 = rdctr();
            double ins = (double)(v1 - v0) / (double)(c1 - c0);
            for (int i = 0; i < N_PROBE; i++) {
                all_l[r * N_PROBE + i] = tk[i] * ins;
                all_t[r * N_PROBE + i] = ts[i] * ins / 1000.0;
            }
        }
        size_t tot = (size_t)REPS * N_PROBE;
        memcpy(sr, all_l, tot * sizeof(double));
        qsort(sr, tot, sizeof(double), cmp_dbl);
        double p50 = sr[tot / 2];
        int b01 = 0, b15 = 0, b530 = 0;
        double sum_a01 = 0.0, sum_a530 = 0.0;
        for (size_t k = 0; k < tot; k++) {
            double ex = all_l[k] - p50;
            double t  = all_t[k];
            if (ex > 80.0) {
                if (t < 1.0) { b01++; sum_a01 += ex; }
                else if (t < 5.0) b15++;
                else { b530++; sum_a530 += ex; }
            }
        }
        printf("  %-18s | %6.2f | %5.1f | %3d(%3d%%) | %7d %7d | %6.1f %6.1f\n",
               conds[ci].name, (dsum / REPS) / 1000.0, p50,
               b01, b01 * 100 / REPS, b15, b530,
               b01 ? sum_a01 / b01 : 0.0, b530 ? sum_a530 / b530 : 0.0);
    }

    free(all_l); free(all_t); free(sr);
    ctr_stop(th);
    munmap(ctx->buf, LONG_BUF_SZ); munmap(ctx->tbuf, TBUF_SZ); free(ctx);
    return 0;
}
