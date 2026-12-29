#include "rfm_common.h"
#include <dlfcn.h>

volatile uint64_t g_sink = 0;
CounterState g_ctr;

static void *counter_thread_fn(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    uint64_t c = 0;
    while (!atomic_load_explicit(&g_ctr.stop, memory_order_relaxed)) {
        if (atomic_load_explicit(&g_ctr.paused, memory_order_acquire)) {
            pthread_mutex_lock(&g_ctr.mu);
            atomic_store_explicit(&g_ctr.awake, 0, memory_order_release);
            while (atomic_load_explicit(&g_ctr.paused, memory_order_acquire) &&
                   !atomic_load_explicit(&g_ctr.stop, memory_order_acquire)) {
                pthread_cond_wait(&g_ctr.cv, &g_ctr.mu);
            }
            pthread_mutex_unlock(&g_ctr.mu);
            if (atomic_load_explicit(&g_ctr.stop, memory_order_relaxed)) break;
            atomic_store_explicit(&g_ctr.awake, 1, memory_order_release);
        }
        for (int k = 0; k < 256; k++) {
            atomic_store_explicit(&g_ctr.cnt, ++c, memory_order_relaxed);
        }
    }
    return NULL;
}

pthread_t ctr_start(void) {
    memset(&g_ctr, 0, sizeof(g_ctr));
    pthread_mutex_init(&g_ctr.mu, NULL);
    pthread_cond_init(&g_ctr.cv, NULL);
    atomic_store(&g_ctr.cnt, 0);
    atomic_store(&g_ctr.stop, 0);
    atomic_store(&g_ctr.paused, 0);
    atomic_store(&g_ctr.awake, 1);
    g_ctr.started = 1;
    pthread_t th;
    pthread_create(&th, NULL, counter_thread_fn, NULL);
    while (atomic_load(&g_ctr.cnt) < 100000) {}
    return th;
}

void ctr_pause(void) {
    if (!g_ctr.started) return;
    atomic_store_explicit(&g_ctr.paused, 1, memory_order_release);
}

void ctr_resume(void) {
    if (!g_ctr.started) return;
    if (!atomic_load_explicit(&g_ctr.paused, memory_order_relaxed)) return;
    pthread_mutex_lock(&g_ctr.mu);
    atomic_store_explicit(&g_ctr.paused, 0, memory_order_release);
    pthread_cond_signal(&g_ctr.cv);
    pthread_mutex_unlock(&g_ctr.mu);
    while (!atomic_load_explicit(&g_ctr.awake, memory_order_acquire)) {}
    uint64_t c0 = atomic_load_explicit(&g_ctr.cnt, memory_order_relaxed);
    while (atomic_load_explicit(&g_ctr.cnt, memory_order_relaxed) - c0 < 4096) {}
}

void ctr_stop(pthread_t th) {
    if (!g_ctr.started) return;
    pthread_mutex_lock(&g_ctr.mu);
    atomic_store_explicit(&g_ctr.stop, 1, memory_order_release);
    atomic_store_explicit(&g_ctr.paused, 0, memory_order_release);
    pthread_cond_signal(&g_ctr.cv);
    pthread_mutex_unlock(&g_ctr.mu);
    pthread_join(th, NULL);
    g_ctr.started = 0;
}

double ctr_calibrate(uint64_t window_ns) {
    uint64_t t0 = rdcntvct(), c0 = rdctr();
    while (rdcntvct() - t0 < window_ns) {}
    uint64_t t1 = rdcntvct(), c1 = rdctr();
    return (double)(t1 - t0) / (double)(c1 - c0);
}

// Empirically validated 100% (128/128) L1+L2+SLC eviction on Apple M4
void evict_all_caches(uint8_t *tbuf) {
    uint64_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < TBUF_SZ; i += 512) {
            s0 += *(volatile uint64_t *)(tbuf + i);
            s1 += *(volatile uint64_t *)(tbuf + i + 128);
            s2 += *(volatile uint64_t *)(tbuf + i + 256);
            s3 += *(volatile uint64_t *)(tbuf + i + 384);
        }
    }
    g_sink += s0 + s1 + s2 + s3;
    asm volatile("dsb sy\n\tisb" ::: "memory");
}

// Flush private 128KB L1D on a secondary P-core
void evict_l1d_local(uint8_t *tbuf) {
    uint64_t s = 0;
    for (size_t i = 0; i < 512 * 1024; i += 128) {
        s += *(volatile uint64_t *)(tbuf + i);
    }
    g_sink += s;
    asm volatile("dsb sy\n\tisb" ::: "memory");
}

// Warm DTLB via same 16KB page, distinct DRAM bank (offset ^ 0x2000)
void warm_tlb(uint8_t **addrs, int n) {
    uint64_t w = 0;
    for (int i = 0; i < n; i++) {
        uintptr_t p = (uintptr_t)addrs[i] ^ 0x2000UL;
        w += *(volatile uint64_t *)p;
    }
    g_sink += w;
    asm volatile("dsb sy\n\tisb" ::: "memory");
}

void warm_ptrs(uint8_t **addrs, int n) {
    uintptr_t s = 0;
    for (int i = 0; i < n; i += 16) s ^= (uintptr_t)addrs[i];
    g_sink += (uint64_t)s;
    asm volatile("dsb sy\n\tisb" ::: "memory");
}

void spin_ns(uint64_t ns) {
    uint64_t t0 = rdcntvct();
    while (rdcntvct() - t0 < ns) {}
}

int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

int cmp_dbl(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int amc_init(AMCMon *m) {
    memset(m, 0, sizeof(*m));
    void *lib = dlopen("/usr/lib/libIOReport.dylib", RTLD_NOW);
    if (!lib) return 0;
    IOReportCopyChannelsInGroup_t pCopy = dlsym(lib, "IOReportCopyChannelsInGroup");
    IOReportCreateSubscription_t pSub = dlsym(lib, "IOReportCreateSubscription");
    m->pSamp = dlsym(lib, "IOReportCreateSamples");
    m->pDelta = dlsym(lib, "IOReportCreateSamplesDelta");
    m->pIter = dlsym(lib, "IOReportIterate");
    m->pChName = dlsym(lib, "IOReportChannelGetChannelName");
    m->pVal = dlsym(lib, "IOReportSimpleGetIntegerValue");
    if (!pCopy || !pSub || !m->pSamp || !m->pDelta || !m->pIter || !m->pChName || !m->pVal) return 0;
    CFDictionaryRef ch = pCopy(CFSTR("AMC Stats"), NULL, 0, 0, 0);
    if (!ch) return 0;
    CFMutableDictionaryRef mch = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, ch);
    m->sub = pSub(NULL, mch, &m->sub_ch, 0, NULL);
    CFRelease(mch);
    CFRelease(ch);
    if (!m->sub) return 0;
    m->enabled = 1;
    return 1;
}

CFDictionaryRef amc_snap(AMCMon *m) {
    if (!m->enabled) return NULL;
    return m->pSamp(m->sub, m->sub_ch, NULL);
}

AMCStats amc_diff(AMCMon *m, CFDictionaryRef s1, CFDictionaryRef s2) {
    __block AMCStats st;
    memset(&st, 0, sizeof(st));
    if (!m->enabled || !s1 || !s2) return st;
    CFDictionaryRef d = m->pDelta(s1, s2, NULL);
    m->pIter(d, ^int(CFDictionaryRef item) {
        CFStringRef name = m->pChName(item);
        char cname[64] = {0};
        if (name) CFStringGetCString(name, cname, sizeof(cname), kCFStringEncodingUTF8);
        int64_t v = m->pVal(item, 0);
        if (strcmp(cname, "DCS RD") == 0) st.dcs_rd = v;
        else if (strcmp(cname, "DCS WR") == 0) st.dcs_wr = v;
        else if (strcmp(cname, "DCS CAS") == 0) st.dcs_cas = v;
        else if (strcmp(cname, "DCS RAS") == 0) st.dcs_ras = v;
        else if (strcmp(cname, "PCPU DCS RD") == 0) st.pcpu_rd = v;
        else if (strcmp(cname, "PCPU DCS WR") == 0) st.pcpu_wr = v;
        else if (strncmp(cname, "DCS F", 5) == 0 && cname[5] >= '1' && cname[5] <= '6') {
            int f = cname[5] - '0';
            if (strcmp(cname + 6, " CAS") == 0) st.f_cas[f] = v;
            else if (strcmp(cname + 6, " RAS") == 0) st.f_ras[f] = v;
        }
        return 0;
    });
    CFRelease(d);
    return st;
}

void amc_print(const char *label, const AMCStats *st, int expected_loads, double elapsed_ns) {
    int dom_f = 0;
    int64_t best_ras = -1;
    for (int f = 1; f <= 6; f++) {
        if (st->f_ras[f] > best_ras) { best_ras = st->f_ras[f]; dom_f = f; }
    }
    double ns_per_load = expected_loads > 0 ? elapsed_ns / expected_loads : 0.0;
    double acts_per_trefi = elapsed_ns > 0 ? (double)expected_loads * 3900.0 / elapsed_ns : 0.0;
    printf("  %-22s: T=%7.2f us | %.2f ns/load (%.1f ACT/3.9us) | RAS=%lld CAS=%lld PCPU_RD=%lld | dom=F%d(RAS=%lld)\n",
           label, elapsed_ns / 1000.0, ns_per_load, acts_per_trefi,
           st->dcs_ras, st->dcs_cas, st->pcpu_rd, dom_f, best_ras);
}
