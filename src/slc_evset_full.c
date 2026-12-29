#include "rfm_common.h"
#include <unistd.h>

static inline void dc_civac(void *p) {
    asm volatile("dc civac, %0" :: "r"(p) : "memory");
}

// Test if accessing ev[0..n-1] (2 passes + optional civac) evicts target from SLC to DRAM
static double check_evict(uint8_t *target, uint8_t **ev, int n, int use_civac, int dirty, double ns_t) {
    // Make sure target starts cold -> load once (fresh RRPV!) -> civac to SLC
    // Wait: just load target + civac; if it was evicted, reload is ~120ns, else ~35-55ns.
    g_sink += *(volatile uint64_t *)target;
    asm volatile("dsb sy\n\tisb" ::: "memory");
    dc_civac(target);
    asm volatile("dsb sy\n\tisb" ::: "memory");

    for (int pass = 0; pass < 2; pass++) {
        uint64_t s = 0;
        if (dirty) {
            for (int i = 0; i < n; i++) *(volatile uint64_t *)ev[i] = (uint64_t)(pass ^ i);
        } else {
            for (int i = 0; i < n; i++) s += *(volatile uint64_t *)ev[i];
        }
        g_sink += s;
        asm volatile("dsb sy" ::: "memory");
        if (use_civac) {
            for (int i = 0; i < n; i++) dc_civac(ev[i]);
            asm volatile("dsb sy\n\tisb" ::: "memory");
        }
    }
    warm_tlb(&target, 1);
    return (double)time_single_cold(target) * ns_t;
}

static double med_evict(uint8_t *target, uint8_t **ev, int n, int use_civac, int dirty, int reps, double ns_t) {
    double ls[15];
    if (reps > 15) reps = 15;
    for (int r = 0; r < reps; r++) ls[r] = check_evict(target, ev, n, use_civac, dirty, ns_t);
    qsort(ls, (size_t)reps, sizeof(double), cmp_dbl);
    return ls[reps / 2];
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    size_t bsz = 64UL * 1024 * 1024;
    uint8_t *buf  = mmap(NULL, bsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    uint8_t *tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) tbuf[i] = (uint8_t)i;
    for (size_t i = 0; i < bsz; i += PAGE_SZ) buf[i] = (uint8_t)((i >> 14) ^ 0x3C);

    pthread_t th = ctr_start();
    for (int w = 0; w < 15; w++) evict_all_caches(tbuf);
    double ns_t = ctr_calibrate(40000000ULL);
    uint8_t *target = buf + 17 * PAGE_SZ;

    g_sink += *(volatile uint64_t *)target;
    asm volatile("dsb sy\n\tisb" ::: "memory");
    dc_civac(target); asm volatile("dsb sy\n\tisb" ::: "memory");
    double slc_hit = (double)time_single_cold(target) * ns_t;
    evict_all_caches(tbuf); warm_tlb(&target, 1);
    double dram_miss = (double)time_single_cold(target) * ns_t;
    double thresh = 90.0;
    printf("[SLC FULL] Cal=%.4f | SLC_hit=%.1f ns | DRAM_miss=%.1f ns | thresh=%.1f ns\n",
           ns_t, slc_hit, dram_miss, thresh);

    // Test pool sizes from 8192 lines (1MB) up to 262144 lines (32MB) with clean vs dirty + civac!
    const int sizes[] = {8192, 16384, 32768, 65536, 131072, 262144};
    uint8_t **pool = malloc(262144 * sizeof(uint8_t *));
    int best_n = 0, best_civac = 0, best_dirty = 0;
    for (int si = 0; si < 6; si++) {
        int n = sizes[si];
        // Spread lines uniformly across buf (128B each, skipping target's page)
        int k = 0;
        for (size_t off = 64 * PAGE_SZ; off < bsz && k < n; off += 128) pool[k++] = buf + off;
        double l_clean_noc = med_evict(target, pool, k, 0, 0, 5, ns_t);
        double l_clean_civ = med_evict(target, pool, k, 1, 0, 5, ns_t);
        double l_dirty_civ = med_evict(target, pool, k, 1, 1, 5, ns_t);
        printf("  n=%6d (%4.1f MB) | clean_noCiv=%5.1f | clean_Civ=%5.1f | dirty_Civ=%5.1f ns\n",
               k, (double)k * 128.0 / (1024*1024), l_clean_noc, l_clean_civ, l_dirty_civ);
        if (best_n == 0) {
            if (l_clean_civ > thresh) { best_n = k; best_civac = 1; best_dirty = 0; }
            else if (l_dirty_civ > thresh) { best_n = k; best_civac = 1; best_dirty = 1; }
            else if (l_clean_noc > thresh) { best_n = k; best_civac = 0; best_dirty = 0; }
        }
    }

    if (best_n > 0) {
        printf("\n[SLC FULL] Starting group-testing reduction from n=%d (civac=%d, dirty=%d)...\n",
               best_n, best_civac, best_dirty);
        int k = 0;
        for (size_t off = 64 * PAGE_SZ; off < bsz && k < best_n; off += 128) pool[k++] = buf + off;
        uint8_t **tmp = malloc((size_t)best_n * sizeof(uint8_t *));
        int cur_n = best_n, rounds = 0, stuck = 0;
        while (cur_n > 64 && stuck < 2 && rounds < 200) {
            rounds++;
            // Switch to civac=1 once cur_n < 131072 (16MB L2) so lines still reach SLC!
            int civ = best_civac || (cur_n < 131072);
            int K = (cur_n > 2000) ? 16 : 24;
            int reduced = 0;
            for (int g = 0; g < K; g++) {
                int lo = g * cur_n / K, hi = (g + 1) * cur_n / K, tn = 0;
                for (int i = 0; i < lo; i++) tmp[tn++] = pool[i];
                for (int i = hi; i < cur_n; i++) tmp[tn++] = pool[i];
                if (med_evict(target, tmp, tn, civ, best_dirty, 3, ns_t) > thresh) {
                    memcpy(pool, tmp, (size_t)tn * sizeof(uint8_t *));
                    cur_n = tn; reduced = 1; break;
                }
            }
            if ((rounds % 10) == 0 || !reduced)
                printf("  round=%3d cur_n=%6d (civ=%d, reduced=%d)\n", rounds, cur_n, civ, reduced);
            if (reduced) stuck = 0;
            else {
                // If clean civac failed below 16MB L2, try dirty=1!
                if (!best_dirty && cur_n < 131072) {
                    best_dirty = 1;
                    printf("  -> switching to dirty=1 + civac=1 at cur_n=%d\n", cur_n);
                } else {
                    stuck++;
                }
            }
        }
        printf("[SLC FULL] Final cur_n=%d -> reload lat = %.1f ns\n",
               cur_n, med_evict(target, pool, cur_n, 1, best_dirty, 9, ns_t));
        free(tmp);
    }

    free(pool);
    ctr_stop(th);
    munmap(buf, bsz); munmap(tbuf, TBUF_SZ);
    return 0;
}
