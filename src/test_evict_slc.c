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

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void measure_addrs(const char *label, uint8_t **addrs, int M, double ns_per_tick, double evict_ms) {
    // Warm TLB via +8192
    uint64_t w = 0;
    for (int i = 0; i < M; i++) w += *(volatile uint64_t *)(addrs[i] + 8192);
    g_sink += w;
    asm volatile("dsb sy\n\tisb" ::: "memory");

    uint64_t lats[256];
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
    int over85 = 0;
    for (int i = 0; i < M; i++) if (lats[i] * ns_per_tick > 85.0) over85++;
    printf("  %-34s (%5.2f ms): p10=%5.1f p50=%5.1f p90=%5.1f ns | >85ns: %3d/%d\n",
           label, evict_ms, lats[M/10]*ns_per_tick, lats[M/2]*ns_per_tick, lats[M*9/10]*ns_per_tick, over85, M);
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    atomic_store(&g_ctr.cnt, 0);
    atomic_store(&g_ctr.stop, 0);
    pthread_t th;
    pthread_create(&th, NULL, counter_thread, NULL);
    while (atomic_load(&g_ctr.cnt) < 100000) {}
    uint64_t t0 = rdcntvct(), c0 = rdctr();
    while (rdcntvct() - t0 < 20000000ULL) {}
    uint64_t t1 = rdcntvct(), c1 = rdctr();
    double ns_per_tick = (double)(t1 - t0) / (double)(c1 - c0);
    printf("Timer: %.4f ns/tick (%.1f MHz)\n", ns_per_tick, 1000.0/ns_per_tick);

    size_t bsz = 128 * 1024 * 1024;
    uint8_t *buf = mmap(NULL, bsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < bsz; i += 16384) buf[i] = (uint8_t)(i >> 14);

    size_t tsz = 96 * 1024 * 1024;
    uint8_t *tbuf = mmap(NULL, tsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < tsz; i += 16384) tbuf[i] = (uint8_t)i;

    const int M = 128;
    uint8_t *addrs[M];
    for (int i = 0; i < M; i++) addrs[i] = buf + (size_t)(i * 40 + 7) * 16384;

    // Measure hot L1 hit first
    for (int i = 0; i < M; i++) g_sink += *(volatile uint64_t *)addrs[i];
    measure_addrs("0. Hot L1/L2 baseline", addrs, M, ns_per_tick, 0.0);

    // Prepare random index table for 48MB (393216 cache lines)
    size_t n_lines = (48 * 1024 * 1024) / 128;
    uint32_t *ord = malloc(n_lines * sizeof(uint32_t));
    for (size_t i = 0; i < n_lines; i++) ord[i] = (uint32_t)i;
    uint64_t rng = 0x123456789abcdefULL;
    for (size_t i = n_lines - 1; i > 0; i--) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        size_t j = rng % (i + 1);
        uint32_t tmp = ord[i]; ord[i] = ord[j]; ord[j] = tmp;
    }

    // Method 1: Random READS of 32MB, 48MB (4-way unrolled)
    for (int mb = 24; mb <= 48; mb += 8) {
        for (int i = 0; i < M; i++) g_sink += *(volatile uint64_t *)addrs[i]; // make hot
        size_t cnt = (size_t)mb * 1024 * 1024 / 128;
        uint64_t s = rdcntvct();
        uint64_t acc = 0;
        for (size_t i = 0; i < cnt; i += 4) {
            acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i] * 128);
            acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i+1] * 128);
            acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i+2] * 128);
            acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i+3] * 128);
        }
        g_sink += acc;
        uint64_t e = rdcntvct();
        char lbl[64];
        snprintf(lbl, sizeof(lbl), "1. Random READ %dMB (1 pass)", mb);
        measure_addrs(lbl, addrs, M, ns_per_tick, (e-s)/1e6);
    }

    // Method 2: Random READS of 48MB (2 passes)
    {
        for (int i = 0; i < M; i++) g_sink += *(volatile uint64_t *)addrs[i];
        uint64_t s = rdcntvct();
        uint64_t acc = 0;
        for (int p = 0; p < 2; p++) {
            for (size_t i = 0; i < n_lines; i += 4) {
                acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i] * 128);
                acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i+1] * 128);
                acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i+2] * 128);
                acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i+3] * 128);
            }
        }
        g_sink += acc;
        uint64_t e = rdcntvct();
        measure_addrs("2. Random READ 48MB (2 passes)", addrs, M, ns_per_tick, (e-s)/1e6);
    }

    // Method 3: Sequential READ of 64MB and 96MB (1 pass and 2 passes)
    for (int mb = 48; mb <= 96; mb += 24) {
        for (int i = 0; i < M; i++) g_sink += *(volatile uint64_t *)addrs[i];
        uint64_t s = rdcntvct();
        uint64_t acc = 0;
        for (int p = 0; p < 2; p++) {
            for (size_t off = 0; off < (size_t)mb * 1024 * 1024; off += 128) {
                acc += *(volatile uint64_t *)(tbuf + off);
            }
        }
        g_sink += acc;
        uint64_t e = rdcntvct();
        char lbl[64];
        snprintf(lbl, sizeof(lbl), "3. Seq READ %dMB (2 passes)", mb);
        measure_addrs(lbl, addrs, M, ns_per_tick, (e-s)/1e6);
    }

    // Method 4: Pseudo-random stride (prime stride across 64MB, 1 pass & 2 passes, NO index array!)
    for (int mb = 32; mb <= 64; mb += 16) {
        for (int i = 0; i < M; i++) g_sink += *(volatile uint64_t *)addrs[i];
        size_t lines = (size_t)mb * 1024 * 1024 / 128;
        size_t mask = lines - 1; // power of 2 for 32/64MB!
        if (mb == 48) continue;
        uint64_t s = rdcntvct();
        uint64_t acc = 0;
        size_t idx = 0;
        for (size_t i = 0; i < lines; i++) {
            idx = (idx + 7919) & mask;
            acc += *(volatile uint64_t *)(tbuf + idx * 128);
        }
        g_sink += acc;
        uint64_t e = rdcntvct();
        char lbl[64];
        snprintf(lbl, sizeof(lbl), "4. Prime-stride READ %dMB (1p)", mb);
        measure_addrs(lbl, addrs, M, ns_per_tick, (e-s)/1e6);
    }

    // Method 5: Wait - what if we measure WITHOUT TLB-warm (or check if +8192 prefetched +0?!)?
    {
        for (int i = 0; i < M; i++) g_sink += *(volatile uint64_t *)addrs[i];
        uint64_t s = rdcntvct();
        uint64_t acc = 0;
        for (size_t i = 0; i < n_lines; i += 4) {
            acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i] * 128);
            acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i+1] * 128);
            acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i+2] * 128);
            acc += *(volatile uint64_t *)(tbuf + (size_t)ord[i+3] * 128);
        }
        g_sink += acc;
        uint64_t e = rdcntvct();
        // Measure WITHOUT +8192 TLB-warm!
        uint64_t lats[256];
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
        printf("  5. Random READ 48MB NO-TLB-warm (%5.2f ms): p10=%5.1f p50=%5.1f p90=%5.1f ns\n",
               (e-s)/1e6, lats[M/10]*ns_per_tick, lats[M/2]*ns_per_tick, lats[M*9/10]*ns_per_tick);
    }

    // Method 6: Test if addrs[i] is ALREADY DRAM at 55ns vs 110ns!!
    // Measure pointer-chase over 96MB using rdctr()!
    {
        size_t ch_n = (96 * 1024 * 1024) / 128;
        uint32_t *o2 = malloc(ch_n * sizeof(uint32_t));
        for (size_t i = 0; i < ch_n; i++) o2[i] = (uint32_t)i;
        for (size_t i = ch_n - 1; i > 0; i--) {
            rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
            size_t j = rng % (i + 1);
            uint32_t tmp = o2[i]; o2[i] = o2[j]; o2[j] = tmp;
        }
        for (size_t i = 0; i < ch_n; i++) {
            *(uint64_t *)(tbuf + (size_t)o2[i]*128) = (uint64_t)(tbuf + (size_t)o2[(i+1)%ch_n]*128);
        }
        free(o2);
        uint64_t *p = (uint64_t *)tbuf;
        for (int i = 0; i < 50000; i++) p = (uint64_t *)(*p);
        uint64_t lats[256];
        for (int i = 0; i < 256; i++) {
            asm volatile("dsb sy\n\tisb" ::: "memory");
            uint64_t a = rdctr();
            p = (uint64_t *)(*p);
            asm volatile("dsb sy" :: "r"(p) : "memory");
            uint64_t b = rdctr();
            lats[i] = b - a;
        }
        g_sink += (uint64_t)p;
        qsort(lats, 256, sizeof(uint64_t), cmp_u64);
        printf("  6. 96MB random chase (single load): p10=%5.1f p50=%5.1f p90=%5.1f ns\n",
               lats[25]*ns_per_tick, lats[128]*ns_per_tick, lats[230]*ns_per_tick);
    }

    atomic_store(&g_ctr.stop, 1);
    pthread_join(th, NULL);
    free(ord);
    munmap(buf, bsz); munmap(tbuf, tsz);
    return 0;
}
