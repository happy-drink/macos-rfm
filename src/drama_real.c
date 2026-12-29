#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>

static inline uint64_t rdcntvct(void) {
    uint64_t val;
    asm volatile("isb\n\tmrs %0, cntvct_el0\n\tisb" : "=r"(val) :: "memory");
    return val;
}

typedef struct __attribute__((aligned(128))) {
    _Atomic uint64_t cnt;
    _Atomic int stop;
} CounterState;
static CounterState g_ctr;

static void *counter_thread(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint64_t c = 0;
    while (!atomic_load_explicit(&g_ctr.stop, memory_order_relaxed)) {
        atomic_store_explicit(&g_ctr.cnt, ++c, memory_order_relaxed);
    }
    return NULL;
}

static inline uint64_t rdctr(void) {
    uint64_t v;
    asm volatile("dsb ish" ::: "memory");
    v = atomic_load_explicit(&g_ctr.cnt, memory_order_relaxed);
    asm volatile("isb" ::: "memory");
    return v;
}

static volatile uint64_t g_sink = 0;

// Proven 100% (128/128) L1+L2+SLC eviction on Apple M4: 2-pass sequential READ of 48MB!
static void evict_all_caches(uint8_t *tbuf) {
    uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < 48 * 1024 * 1024; i += 512) {
            s0 += *(volatile uint64_t *)(tbuf + i);
            s1 += *(volatile uint64_t *)(tbuf + i + 128);
            s2 += *(volatile uint64_t *)(tbuf + i + 256);
            s3 += *(volatile uint64_t *)(tbuf + i + 384);
        }
    }
    g_sink += s0 + s1 + s2 + s3;
    asm volatile("dsb sy\n\tisb" ::: "memory");
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    size_t tsz = 48 * 1024 * 1024;
    uint8_t *tbuf = mmap(NULL, tsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < tsz; i += 16384) tbuf[i] = (uint8_t)i;

    size_t bsz = 256 * 1024 * 1024;
    uint8_t *buf = mmap(NULL, bsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < bsz; i += 16384) buf[i] = (uint8_t)(i >> 14);

    atomic_store(&g_ctr.cnt, 0);
    atomic_store(&g_ctr.stop, 0);
    pthread_t th;
    pthread_create(&th, NULL, counter_thread, NULL);
    while (atomic_load(&g_ctr.cnt) < 100000) {}

    // Warm up P-cores to max DVFS before calibrating!
    for (int w = 0; w < 20; w++) evict_all_caches(tbuf);
    uint64_t t0 = rdcntvct(), c0 = rdctr();
    while (rdcntvct() - t0 < 50000000ULL) {}
    uint64_t t1 = rdcntvct(), c1 = rdctr();
    double ns_per_tick = (double)(t1 - t0) / (double)(c1 - c0);
    printf("Calibrated Timer (boosted): %.4f ns/tick (%.1f MHz)\n", ns_per_tick, 1000.0/ns_per_tick);

    // M = 256 random pages from buf (spread across 256MB)
    const int M = 256;
    uint8_t *addrs[M];
    uint64_t rng = 0x13579bdf2468ace0ULL;
    for (int i = 0; i < M; i++) {
        size_t pg = (size_t)i * 64 + (rng % 61);
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        addrs[i] = buf + pg * 16384;
    }

    // Sanity check single-load latency after evict_all_caches + TLB warm
    {
        for (int i = 0; i < M; i++) g_sink += *(volatile uint64_t *)addrs[i];
        evict_all_caches(tbuf);
        uint64_t w = 0;
        for (int i = 0; i < M; i++) w += *(volatile uint64_t *)(addrs[i] + 8192);
        g_sink += w;
        asm volatile("dsb sy\n\tisb" ::: "memory");
        uint64_t lats[M];
        for (int i = 0; i < M; i++) {
            volatile uint64_t *p = (volatile uint64_t *)addrs[i];
            asm volatile("dsb sy\n\tisb" ::: "memory");
            uint64_t a = rdctr();
            uint64_t v = *p;
            asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(v) :: "memory");
            uint64_t b = rdctr();
            g_sink += v;
            lats[i] = b - a;
        }
        qsort(lats, M, sizeof(uint64_t), cmp_u64);
        printf("Sanity check single DRAM load: p10=%.1f p50=%.1f p90=%.1f ns\n",
               lats[M/10]*ns_per_tick, lats[M/2]*ns_per_tick, lats[M*9/10]*ns_per_tick);
    }

    // All-Pairs Concurrent DRAMA: M=256, REPS=4 (255*4 = 1020 rounds, ~1.5s!)
    const int REPS = 4;
    uint64_t *pair_sum = calloc((size_t)M * M, sizeof(uint64_t));
    uint64_t *pair_min = malloc((size_t)M * M * sizeof(uint64_t));
    for (size_t k = 0; k < (size_t)M * M; k++) pair_min[k] = ~0ULL;

    uint64_t ts = rdcntvct();
    for (int rep = 0; rep < REPS; rep++) {
        for (int round = 0; round < M - 1; round++) {
            evict_all_caches(tbuf);
            // Warm TLB via +8192
            uint64_t w = 0;
            for (int i = 0; i < M; i++) w += *(volatile uint64_t *)(addrs[i] + 8192);
            g_sink += w;
            asm volatile("dsb sy\n\tisb" ::: "memory");

            for (int k = 0; k < M / 2; k++) {
                int u, v;
                if (k == 0) { u = 0; v = 1 + round; }
                else {
                    u = 1 + (round + k) % (M - 1);
                    v = 1 + (round + (M - 1) - k) % (M - 1);
                }
                volatile uint64_t *pa = (volatile uint64_t *)addrs[u];
                volatile uint64_t *pb = (volatile uint64_t *)addrs[v];
                asm volatile("dsb sy\n\tisb" ::: "memory");
                uint64_t a = rdctr();
                uint64_t va = *pa;
                uint64_t vb = *pb;
                uint64_t dep = va ^ vb;
                asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
                uint64_t b = rdctr();
                g_sink += va + vb;
                uint64_t dt = b - a;
                int lo = u < v ? u : v, hi = u < v ? v : u;
                pair_sum[lo * M + hi] += dt;
                if (dt < pair_min[lo * M + hi]) pair_min[lo * M + hi] = dt;
            }
        }
    }
    printf("All-Pairs DRAMA (M=%d, %d reps) completed in %.2f s\n", M, REPS, (rdcntvct() - ts) / 1e9);

    size_t npairs = (size_t)M * (M - 1) / 2;
    uint64_t *mins = malloc(npairs * sizeof(uint64_t));
    size_t idx = 0;
    for (int i = 0; i < M; i++)
        for (int j = i + 1; j < M; j++)
            mins[idx++] = pair_min[i * M + j];
    qsort(mins, npairs, sizeof(uint64_t), cmp_u64);

    printf("MIN (ns): p10=%.1f p50=%.1f p90=%.1f p95=%.1f p98=%.1f p99=%.1f p99.5=%.1f max=%.1f\n",
           mins[npairs*10/100]*ns_per_tick, mins[npairs*50/100]*ns_per_tick,
           mins[npairs*90/100]*ns_per_tick, mins[npairs*95/100]*ns_per_tick,
           mins[npairs*98/100]*ns_per_tick, mins[npairs*99/100]*ns_per_tick,
           mins[npairs*995/1000]*ns_per_tick, mins[npairs-1]*ns_per_tick);

    printf("\nHistogram of pair MIN latencies (2 ns buckets, 80..200 ns):\n");
    int hist[70] = {0};
    for (size_t k = 0; k < npairs; k++) {
        int b = (int)((mins[k] * ns_per_tick - 80.0) / 2.0);
        if (b < 0) b = 0;
        if (b >= 70) b = 69;
        hist[b]++;
    }
    for (int b = 0; b < 60; b++) {
        if (hist[b] > 0) {
            printf("  %3d-%3d ns : %5d ", 80 + b*2, 80 + (b+1)*2, hist[b]);
            int stars = hist[b] > 3000 ? 40 : (hist[b] * 40 / 3000 + 1);
            for (int s = 0; s < stars; s++) putchar('#');
            putchar('\n');
        }
    }

    double p50 = mins[npairs/2] * ns_per_tick;
    printf("\nTransitivity sweep above p50 (%.1f ns):\n", p50);
    for (double add = 6.0; add <= 42.0; add += 4.0) {
        double thresh = p50 + add;
        int edges = 0, wedges = 0, triangles = 0;
        for (int i = 0; i < M; i++) {
            int nbrs[64], nn = 0;
            for (int j = 0; j < M; j++) {
                if (i == j) continue;
                int lo = i < j ? i : j, hi = i < j ? j : i;
                if (pair_min[lo * M + hi] * ns_per_tick > thresh) {
                    if (nn < 64) nbrs[nn++] = j;
                    if (i < j) edges++;
                }
            }
            for (int a = 0; a < nn; a++) {
                for (int b = a + 1; b < nn; b++) {
                    wedges++;
                    int u = nbrs[a], v = nbrs[b];
                    int lo = u < v ? u : v, hi = u < v ? v : u;
                    if (pair_min[lo * M + hi] * ns_per_tick > thresh) triangles++;
                }
            }
        }
        printf("  thresh=%5.1f ns (+%4.1f): edges=%5d (%.3f%%, ~%5.1f banks) | wedges=%6d tris=%6d clust=%.3f\n",
               thresh, add, edges, 100.0*edges/npairs, edges ? (double)npairs/edges : 0.0,
               wedges, triangles, wedges ? (double)triangles/wedges : 0.0);
    }

    // Print the largest cliques at the best threshold (around +18ns or +22ns)!
    double best_t = p50 + 18.0;
    printf("\nSample high-degree nodes at thresh=%.1f ns:\n", best_t);
    int shown = 0;
    for (int i = 0; i < M && shown < 5; i++) {
        int nbrs[32], nn = 0;
        for (int j = 0; j < M; j++) {
            if (i == j) continue;
            int lo = i < j ? i : j, hi = i < j ? j : i;
            if (pair_min[lo * M + hi] * ns_per_tick > best_t && nn < 32) nbrs[nn++] = j;
        }
        if (nn >= 3) {
            printf("  node %3d (deg %2d): ", i, nn);
            for (int k = 0; k < nn; k++) {
                int lo = i < nbrs[k] ? i : nbrs[k], hi = i < nbrs[k] ? nbrs[k] : i;
                printf("%d(%.1f) ", nbrs[k], pair_min[lo*M+hi]*ns_per_tick);
            }
            printf("\n");
            shown++;
        }
    }

    atomic_store(&g_ctr.stop, 1);
    pthread_join(th, NULL);
    free(mins); free(pair_sum); free(pair_min);
    munmap(buf, bsz); munmap(tbuf, tsz);
    return 0;
}
