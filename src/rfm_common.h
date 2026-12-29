#ifndef RFM_COMMON_H
#define RFM_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <sys/mman.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <CoreFoundation/CoreFoundation.h>

#define PAGE_SZ         16384UL
#define TBUF_SZ         (48UL * 1024 * 1024)
#define MAIN_BUF_SZ     (1024UL * 1024 * 1024)
#define MAIN_NPAGES     (MAIN_BUF_SZ / PAGE_SZ)

#define TARGET_B0       1792
#define TARGET_SAMEBG   256
#define TARGET_DIFFDCS  256
#define TARGET_SPREAD   1792

extern volatile uint64_t g_sink;

static inline uint64_t rdcntvct(void) {
    uint64_t val, frq;
    asm volatile("isb\n\tmrs %0, cntvct_el0\n\tmrs %1, cntfrq_el0\n\tisb"
                 : "=r"(val), "=r"(frq) :: "memory");
    if (frq == 1000000000ULL) return val;
    return (uint64_t)(((__uint128_t)val * 1000000000ULL) / frq);
}

typedef struct __attribute__((aligned(128))) {
    _Atomic uint64_t cnt;
    _Atomic int stop;
    _Atomic int paused;
    _Atomic int awake;
    int started;
    pthread_mutex_t mu;
    pthread_cond_t cv;
} CounterState;

extern CounterState g_ctr;

static inline uint64_t rdctr(void) {
    uint64_t v;
    asm volatile("dsb ish" ::: "memory");
    v = atomic_load_explicit(&g_ctr.cnt, memory_order_relaxed);
    asm volatile("isb" ::: "memory");
    return v;
}

static inline uint64_t load_dep_barrier(uint64_t dep) {
    asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
    return dep;
}

static inline uint64_t time_single_cold(uint8_t *addr) {
    volatile uint64_t *p = (volatile uint64_t *)addr;
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdctr();
    uint64_t v = *p;
    uint64_t dep = v;
    asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
    uint64_t b = rdctr();
    g_sink += v;
    return b - a;
}

static inline uint64_t time_pair_cold(uint8_t *pa_u8, uint8_t *pb_u8) {
    volatile uint64_t *pa = (volatile uint64_t *)pa_u8;
    volatile uint64_t *pb = (volatile uint64_t *)pb_u8;
    asm volatile("dsb sy\n\tisb" ::: "memory");
    uint64_t a = rdctr();
    uint64_t va = *pa;
    uint64_t vb = *pb;
    uint64_t dep = va ^ vb;
    asm volatile("eor %0, %0, %0\n\tcbnz %0, .\n\tdsb sy" : "+r"(dep) :: "memory");
    uint64_t b = rdctr();
    g_sink += va + vb;
    return b - a;
}

// IOReport AMC telemetry
typedef CFDictionaryRef (*IOReportCopyChannelsInGroup_t)(CFStringRef, CFStringRef, uint64_t, uint64_t, uint64_t);
typedef void* (*IOReportCreateSubscription_t)(void*, CFMutableDictionaryRef, CFMutableDictionaryRef*, uint64_t, CFTypeRef);
typedef CFDictionaryRef (*IOReportCreateSamples_t)(void*, CFMutableDictionaryRef, CFTypeRef);
typedef CFDictionaryRef (*IOReportCreateSamplesDelta_t)(CFDictionaryRef, CFDictionaryRef, CFTypeRef);
typedef int (*IOReportIterate_t)(CFDictionaryRef, int (^)(CFDictionaryRef));
typedef CFStringRef (*IOReportChannelGetChannelName_t)(CFDictionaryRef);
typedef int64_t (*IOReportSimpleGetIntegerValue_t)(CFDictionaryRef, int32_t);

typedef struct {
    void *sub;
    CFMutableDictionaryRef sub_ch;
    IOReportCreateSamples_t pSamp;
    IOReportCreateSamplesDelta_t pDelta;
    IOReportIterate_t pIter;
    IOReportChannelGetChannelName_t pChName;
    IOReportSimpleGetIntegerValue_t pVal;
    int enabled;
} AMCMon;

typedef struct {
    int64_t dcs_rd, dcs_wr, dcs_cas, dcs_ras, pcpu_rd, pcpu_wr;
    int64_t f_cas[7], f_ras[7];
} AMCStats;

typedef struct {
    uint8_t *buf;
    uint8_t *tbuf;
    double ns_per_tick;
    int use_ioreport;
    AMCMon amc;

    double pair_p50;
    double ref_p50;
    double sbdr_thresh;
    double bg_lo;
    double bg_hi;

    uint8_t *bank0[TARGET_B0];
    int n_b0;
    uint8_t *same_bg[TARGET_SAMEBG];
    int n_samebg;
    uint8_t *diff_dcs[TARGET_DIFFDCS];
    int n_diffdcs;
    uint8_t *spread[TARGET_SPREAD];
    int n_spread;

    double s2_b0_1400_ns;
} RfmCtx;

// Infrastructure functions (rfm_infra.c)
pthread_t ctr_start(void);
void ctr_pause(void);
void ctr_resume(void);
void ctr_stop(pthread_t th);
double ctr_calibrate(uint64_t window_ns);
void evict_all_caches(uint8_t *tbuf);
void evict_l1d_local(uint8_t *tbuf);
void warm_tlb(uint8_t **addrs, int n);
void warm_ptrs(uint8_t **addrs, int n);
void spin_ns(uint64_t ns);
int cmp_u64(const void *a, const void *b);
int cmp_dbl(const void *a, const void *b);
int amc_init(AMCMon *m);
CFDictionaryRef amc_snap(AMCMon *m);
AMCStats amc_diff(AMCMon *m, CFDictionaryRef s1, CFDictionaryRef s2);
void amc_print(const char *label, const AMCStats *st, int expected_loads, double elapsed_ns);

// Stage entry points
int run_stage0(RfmCtx *ctx);
void run_stage1(RfmCtx *ctx);
void run_stage2(RfmCtx *ctx);
void run_stage3(RfmCtx *ctx);
void run_stage4(RfmCtx *ctx);

#endif
