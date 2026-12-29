#include "rfm_common.h"
#include <unistd.h>

static void stage_cool_f6(uint8_t *tbuf) {
    ctr_pause();
    usleep(120000);
    ctr_resume();
    for (int w = 0; w < 6; w++) evict_all_caches(tbuf);
}

int main(int argc, char **argv) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    RfmCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    int stage0_only = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--ioreport") == 0) ctx.use_ioreport = 1;
        if (strcmp(argv[i], "--stage0-only") == 0) stage0_only = 1;
    }

    if (ctx.use_ioreport) {
        if (amc_init(&ctx.amc)) {
            printf("[INIT] IOReport AMC Stats enabled.\n");
        } else {
            printf("[INIT] WARNING: IOReport init failed; running without AMC counters.\n");
        }
    }

    ctx.tbuf = mmap(NULL, TBUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    ctx.buf  = mmap(NULL, MAIN_BUF_SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (ctx.tbuf == MAP_FAILED || ctx.buf == MAP_FAILED) {
        perror("mmap");
        return 1;
    }

    uint64_t t_fault = rdcntvct();
    for (size_t i = 0; i < TBUF_SZ; i += PAGE_SZ) ctx.tbuf[i] = (uint8_t)(i >> 14);
    for (size_t i = 0; i < MAIN_BUF_SZ; i += PAGE_SZ) ctx.buf[i] = (uint8_t)((i >> 14) ^ 0xA5);
    printf("[INIT] Faulted 1.0 GB main buffer + 48 MB eviction buffer in %.2f s.\n",
           (rdcntvct() - t_fault) / 1e9);

    pthread_t ctr_th = ctr_start();

    // Warm up P-cores to peak DVFS before timer calibration
    for (int w = 0; w < 20; w++) evict_all_caches(ctx.tbuf);
    double init_ns = ctr_calibrate(50000000ULL);
    ctx.ns_per_tick = init_ns;
    printf("[INIT] Pre-run timer calibration: %.4f ns/tick (%.1f MHz)\n",
           init_ns, 1000.0 / init_ns);
    fflush(stdout);

    if (run_stage0(&ctx) != 0) {
        fprintf(stderr, "[ERROR] Stage 0 failed to collect sufficient bank addresses.\n");
        ctr_stop(ctr_th);
        munmap(ctx.buf, MAIN_BUF_SZ);
        munmap(ctx.tbuf, TBUF_SZ);
        return 1;
    }
    fflush(stdout);

    if (stage0_only) {
        ctr_stop(ctr_th);
        munmap(ctx.buf, MAIN_BUF_SZ);
        munmap(ctx.tbuf, TBUF_SZ);
        return 0;
    }
    stage_cool_f6(ctx.tbuf);
    run_stage1(&ctx);
    fflush(stdout);

    stage_cool_f6(ctx.tbuf);
    run_stage2(&ctx);
    fflush(stdout);

    stage_cool_f6(ctx.tbuf);
    run_stage3(&ctx);
    fflush(stdout);

    stage_cool_f6(ctx.tbuf);
    run_stage4(&ctx);
    fflush(stdout);

    double post_ns = ctr_calibrate(50000000ULL);
    double drift_pct = fabs(post_ns - init_ns) / init_ns * 100.0;
    printf("\n[DONE] Post-run timer calibration: %.4f ns/tick (%.1f MHz), drift vs init = %.2f%%\n",
           post_ns, 1000.0 / post_ns, drift_pct);
    printf("[DONE] g_sink = %llu\n", (unsigned long long)g_sink);

    ctr_stop(ctr_th);
    munmap(ctx.buf, MAIN_BUF_SZ);
    munmap(ctx.tbuf, TBUF_SZ);
    return 0;
}
