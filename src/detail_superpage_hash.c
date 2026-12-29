#include "rfm_common.h"
#include <mach/vm_statistics.h>
#include <unistd.h>

static uint64_t burst_write_mlp8(uint8_t **addrs, int n, uint64_t val) {
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t t0 = rdcntvct();
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        *(volatile uint64_t *)addrs[i+0] = val + 0;
        *(volatile uint64_t *)addrs[i+1] = val + 1;
        *(volatile uint64_t *)addrs[i+2] = val + 2;
        *(volatile uint64_t *)addrs[i+3] = val + 3;
        *(volatile uint64_t *)addrs[i+4] = val + 4;
        *(volatile uint64_t *)addrs[i+5] = val + 5;
        *(volatile uint64_t *)addrs[i+6] = val + 6;
        *(volatile uint64_t *)addrs[i+7] = val + 7;
    }
    for (; i < n; i++) *(volatile uint64_t *)addrs[i] = val + (uint64_t)i;
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t t1 = rdcntvct();
    return t1 - t0;
}

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint8_t *tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) tbuf[i] = (uint8_t)i;
    pthread_t th = ctr_start();
    for (int w = 0; w < 10; w++) evict_all_caches(tbuf);
    double ns_t = ctr_calibrate(40000000ULL);

    printf("=== TEST U1: macOS ARM64 2MB Superpage Physical Address Bit-Hash Probe ===\n");
    size_t sp_sz = 16UL * 1024 * 1024; // 8 x 2MB superpages
    uint8_t *sp = mmap(NULL, sp_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON,
                       VM_FLAGS_SUPERPAGE_SIZE_2MB, 0);
    if (sp == MAP_FAILED) {
        printf("  VM_FLAGS_SUPERPAGE_SIZE_2MB: NOT SUPPORTED / DENIED (falling back to 16KB contiguous probe)\n");
        sp = mmap(NULL, sp_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    } else {
        printf("  VM_FLAGS_SUPERPAGE_SIZE_2MB: ALLOCATED at %p (16 MB contiguous!)\n", (void *)sp);
    }
    for (size_t i = 0; i < sp_sz; i += PAGE_SZ) sp[i] = (uint8_t)((i >> 14) ^ 0x77);

    // Measure single-bit offsets from sp[0]: bits 7..20 (128B .. 1MB)
    printf("  Single-bit pair(0, 2^b) latencies (9-rep median):\n");
    for (int b = 7; b <= 20; b++) {
        size_t off = 1UL << b;
        double ls[9];
        for (int r = 0; r < 9; r++) {
            evict_all_caches(tbuf);
            uint8_t *p0 = sp, *p1 = sp + off;
            warm_tlb(&p0, 1); warm_tlb(&p1, 1);
            ls[r] = (double)time_pair_cold(p0, p1) * ns_t;
        }
        qsort(ls, 9, sizeof(double), cmp_dbl);
        printf("    bit %2d (off=%7zu B): p50=%5.1f ns%s\n",
               b, off, ls[4], ls[4] > 180.0 ? "  <-- SBDR (SAME BANK, DIFF ROW!)" :
               (ls[4] > 142.0 ? "  <-- SAME-BG / SAME-ROW" : ""));
    }

    // Measure 2-bit XOR pairs (2^i ^ 2^j) for i,j in 8..20 to detect XOR bank hash functions!
    printf("  2-bit SBDR candidates pair(0, 2^i | 2^j) with p50 > 185 ns:\n");
    int hits = 0;
    for (int i = 8; i <= 19; i++) {
        for (int j = i + 1; j <= 20; j++) {
            size_t off = (1UL << i) | (1UL << j);
            double ls[5];
            for (int r = 0; r < 5; r++) {
                evict_all_caches(tbuf);
                uint8_t *p0 = sp, *p1 = sp + off;
                warm_tlb(&p0, 1); warm_tlb(&p1, 1);
                ls[r] = (double)time_pair_cold(p0, p1) * ns_t;
            }
            qsort(ls, 5, sizeof(double), cmp_dbl);
            if (ls[2] > 185.0) {
                printf("    bits (%2d,%2d) off=0x%06zx: p50=%5.1f ns [SBDR!]\n", i, j, off, ls[2]);
                hits++;
            }
        }
    }
    if (hits == 0) printf("    (none found in 2-bit pairs up to 2MB)\n");

    // TEST U2: Bank-0 Pure Cold WRITE (RFO + dirty writeback) vs READ Burst Sweep!
    printf("\n=== TEST U2: Pure Cold Bank-0 WRITE vs READ Burst Sweep (N=128..1792) ===\n");
    RfmCtx ctx; memset(&ctx, 0, sizeof(ctx));
    ctx.buf = mmap(NULL, MAIN_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx.tbuf = tbuf; ctx.ns_per_tick = ns_t;
    for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)(i >> 14);
    if (run_stage0(&ctx) == 0) {
        ctr_pause();
        const int Ns[] = {128, 256, 512, 1024, 1536, 1792};
        printf("  %5s | %9s %8s | %9s %8s | %9s %8s\n",
               "N", "B0_WR_us", "ns/ACT", "B0_RD_us", "ns/ACT", "SP_WR_us", "ns/wr");
        for (int ni = 0; ni < 6; ni++) {
            int N = Ns[ni] <= ctx.n_b0 ? Ns[ni] : ctx.n_b0;
            uint64_t bw[9], br[9], sw[9];
            for (int r = 0; r < 9; r++) {
                evict_all_caches(tbuf); warm_tlb(ctx.bank0, N); warm_ptrs(ctx.bank0, N);
                bw[r] = burst_write_mlp8(ctx.bank0, N, (uint64_t)r * 997);
                evict_all_caches(tbuf); warm_tlb(ctx.bank0, N); warm_ptrs(ctx.bank0, N);
                uint64_t t0 = rdcntvct(), acc = 0;
                for (int i = 0; i < N; i += 8)
                    acc ^= *(volatile uint64_t *)ctx.bank0[i+0] ^ *(volatile uint64_t *)ctx.bank0[i+1]
                         ^ *(volatile uint64_t *)ctx.bank0[i+2] ^ *(volatile uint64_t *)ctx.bank0[i+3]
                         ^ *(volatile uint64_t *)ctx.bank0[i+4] ^ *(volatile uint64_t *)ctx.bank0[i+5]
                         ^ *(volatile uint64_t *)ctx.bank0[i+6] ^ *(volatile uint64_t *)ctx.bank0[i+7];
                g_sink += load_dep_barrier(acc);
                br[r] = rdcntvct() - t0;
                evict_all_caches(tbuf); warm_tlb(ctx.spread, N); warm_ptrs(ctx.spread, N);
                sw[r] = burst_write_mlp8(ctx.spread, N, (uint64_t)r * 997);
            }
            qsort(bw, 9, sizeof(uint64_t), cmp_u64);
            qsort(br, 9, sizeof(uint64_t), cmp_u64);
            qsort(sw, 9, sizeof(uint64_t), cmp_u64);
            printf("  %5d | %9.2f %8.2f | %9.2f %8.2f | %9.2f %8.2f\n",
                   N, bw[4]/1000.0, (double)bw[4]/N, br[4]/1000.0, (double)br[4]/N,
                   sw[4]/1000.0, (double)sw[4]/N);
        }
    }
    ctr_stop(th);
    return 0;
}
