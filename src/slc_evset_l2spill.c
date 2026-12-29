#include "rfm_common.h"
#include <unistd.h>

static inline void dc_civac(void *p) {
    asm volatile("dc civac, %0" :: "r"(p) : "memory");
}

static double med_l2spill(uint8_t *target, uint8_t **ev, int n, int reps, double ns_t) {
    double ls[15];
    if (reps > 15) reps = 15;
    for (int r = 0; r < reps; r++) {
        g_sink += *(volatile uint64_t *)target;
        asm volatile("dsb sy\n\tisb" ::: "memory");
        dc_civac(target);
        asm volatile("dsb sy\n\tisb" ::: "memory");

        // 3 passes of clean LDR (overflows the SINGLE 16-way L2 set -> spills every line into SLC!)
        for (int pass = 0; pass < 3; pass++) {
            uint64_t s = 0;
            for (int i = 0; i < n; i++) s += *(volatile uint64_t *)ev[i];
            g_sink += s;
            asm volatile("dsb sy\n\tisb" ::: "memory");
        }
        warm_tlb(&target, 1);
        ls[r] = (double)time_single_cold(target) * ns_t;
    }
    qsort(ls, (size_t)reps, sizeof(double), cmp_dbl);
    return ls[reps / 2];
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    size_t bsz = 1024UL * 1024 * 1024; // 1.0 GB
    uint8_t *buf  = mmap(NULL, bsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint8_t *tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) tbuf[i] = (uint8_t)i;
    for (size_t i = 0; i < bsz; i += PAGE_SZ) buf[i] = (uint8_t)((i >> 14) ^ 0x3C);

    pthread_t th = ctr_start();
    for (int w = 0; w < 15; w++) evict_all_caches(tbuf);
    double ns_t = ctr_calibrate(40000000ULL);

    // Align target to 1MB boundary so 1MB-strided pages share VA[19:0] (and PA[13:0])
    uintptr_t base_aligned = ((uintptr_t)buf + 0xFFFFFUL) & ~0xFFFFFUL;
    uint8_t *target = (uint8_t *)base_aligned;

    g_sink += *(volatile uint64_t *)target;
    asm volatile("dsb sy\n\tisb" ::: "memory");
    dc_civac(target); asm volatile("dsb sy\n\tisb" ::: "memory");
    double slc_hit = (double)time_single_cold(target) * ns_t;
    evict_all_caches(tbuf); warm_tlb(&target, 1);
    double dram_miss = (double)time_single_cold(target) * ns_t;
    printf("[L2->SLC SPILL] Cal=%.4f | SLC_hit=%.1f ns | DRAM_miss=%.1f ns\n", ns_t, slc_hit, dram_miss);

    // Remember virtual pages map to random physical frames (PA[13:0] == VA[13:0], PA[19:14] random)!
    // So any stride of 16KB gives PA[13:0]=0, with 1/64 hitting target's L2 set (6 bits PA[19:14])!
    // Across 1.0 GB (65536 pages), ~1024 pages hit target's exact L2 set!
    uint8_t **pool = malloc(65536 * sizeof(uint8_t *));
    const int cnts[] = {1024, 2048, 4096, 8192, 16384, 32768};
    int found_n = 0;
    for (int ci = 0; ci < 6; ci++) {
        int n = cnts[ci];
        for (int i = 0; i < n; i++) pool[i] = buf + (size_t)(i + 128) * PAGE_SZ; // offset 0x0000!
        double lat = med_l2spill(target, pool, n, 5, ns_t);
        printf("  16KB-aligned pool n=%5d (%.1f MB) -> target lat = %6.1f ns\n",
               n, (double)n * 128.0 / (1024*1024), lat);
        if (lat > 95.0 && found_n == 0) found_n = n;
    }

    if (found_n > 0) {
        printf("\n[L2->SLC SPILL] Shrinking %d-line PA[13:0]=0 pool via group testing...\n", found_n);
        for (int i = 0; i < found_n; i++) pool[i] = buf + (size_t)(i + 128) * PAGE_SZ;
        uint8_t **tmp = malloc((size_t)found_n * sizeof(uint8_t *));
        int cur_n = found_n, rounds = 0, stuck = 0;
        while (cur_n > 64 && stuck < 2 && rounds < 300) {
            rounds++;
            int K = 64;
            int reduced = 0;
            for (int g = 0; g < K; g++) {
                int lo = g * cur_n / K, hi = (g + 1) * cur_n / K, tn = 0;
                for (int i = 0; i < lo; i++) tmp[tn++] = pool[i];
                for (int i = hi; i < cur_n; i++) tmp[tn++] = pool[i];
                if (med_l2spill(target, tmp, tn, 3, ns_t) > 95.0) {
                    memcpy(pool, tmp, (size_t)tn * sizeof(uint8_t *));
                    cur_n = tn; reduced = 1; break;
                }
            }
            if ((rounds % 10) == 0 || !reduced)
                printf("  round=%3d cur_n=%5d (reduced=%d)\n", rounds, cur_n, reduced);
            if (reduced) stuck = 0;
            else {
                uint64_t r = 0x13579bdfULL ^ (uint64_t)(rounds * 997);
                for (int i = cur_n - 1; i > 0; i--) {
                    r ^= r << 13; r ^= r >> 7; r ^= r << 17;
                    int j = (int)(r % (uint64_t)(i + 1));
                    uint8_t *sw = pool[i]; pool[i] = pool[j]; pool[j] = sw;
                }
                stuck++;
            }
        }
        double fl = med_l2spill(target, pool, cur_n, 11, ns_t);
        printf("[L2->SLC SPILL] FINAL cur_n=%d -> target reload = %.1f ns\n", cur_n, fl);
        free(tmp);
    }

    free(pool);
    ctr_stop(th);
    munmap(buf, bsz); munmap(tbuf, TBUF_SZ);
    return 0;
}
