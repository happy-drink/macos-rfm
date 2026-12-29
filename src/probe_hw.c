#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>
#include <dlfcn.h>
#include <sys/mman.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/vm_statistics.h>
#include <pthread/qos.h>
#include <CoreFoundation/CoreFoundation.h>

static sigjmp_buf jmpbuf;
static volatile int got_sig = 0;

static void sig_handler(int sig) {
    got_sig = sig;
    siglongjmp(jmpbuf, 1);
}

static inline uint64_t rdcntvct(void) {
    uint64_t val;
    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(val) :: "memory");
    return val;
}

static inline uint64_t rdcntfrq(void) {
    uint64_t val;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(val));
    return val;
}

// IOReport dynamic types
typedef CFDictionaryRef (*IOReportCopyChannelsInGroup_t)(CFStringRef group, CFStringRef subgroup, uint64_t a, uint64_t b, uint64_t c);
typedef void* (*IOReportCreateSubscription_t)(void* a, CFMutableDictionaryRef channels, CFMutableDictionaryRef* sub, uint64_t d, CFTypeRef e);
typedef CFDictionaryRef (*IOReportCreateSamples_t)(void* sub, CFMutableDictionaryRef channels, CFTypeRef a);
typedef CFDictionaryRef (*IOReportCreateSamplesDelta_t)(CFDictionaryRef s1, CFDictionaryRef s2, CFTypeRef a);
typedef int (*IOReportIterate_t)(CFDictionaryRef samples, int (^block)(CFDictionaryRef));
typedef CFStringRef (*IOReportChannelGetChannelName_t)(CFDictionaryRef ch);
typedef CFStringRef (*IOReportChannelGetGroup_t)(CFDictionaryRef ch);
typedef CFStringRef (*IOReportChannelGetSubGroup_t)(CFDictionaryRef ch);
typedef int (*IOReportChannelGetFormat_t)(CFDictionaryRef ch);
typedef int64_t (*IOReportSimpleGetIntegerValue_t)(CFDictionaryRef ch, int32_t idx);

static void test_dc_instruction(const char *name, void (*fn)(void *), void *addr) {
    struct sigaction sa, old_ill, old_segv, old_bus;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sig_handler;
    sigaction(SIGILL, &sa, &old_ill);
    sigaction(SIGSEGV, &sa, &old_segv);
    sigaction(SIGBUS, &sa, &old_bus);

    got_sig = 0;
    if (sigsetjmp(jmpbuf, 1) == 0) {
        fn(addr);
        printf("  %-12s : ALLOWED (no fault)\n", name);
    } else {
        printf("  %-12s : TRAPPED (signal %d)\n", name, got_sig);
    }

    sigaction(SIGILL, &old_ill, NULL);
    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGBUS, &old_bus, NULL);
}

static void do_dc_civac(void *p) { asm volatile("dc civac, %0; dsb sy; isb" :: "r"(p) : "memory"); }
static void do_dc_cvac(void *p)  { asm volatile("dc cvac, %0; dsb sy; isb" :: "r"(p) : "memory"); }
static void do_dc_cvau(void *p)  { asm volatile("dc cvau, %0; dsb sy; isb" :: "r"(p) : "memory"); }
static void do_dc_cvap(void *p)  { asm volatile("dc cvap, %0; dsb sy; isb" :: "r"(p) : "memory"); }
static void do_dc_zva(void *p)   { asm volatile("dc zva, %0; dsb sy; isb" :: "r"(p) : "memory"); }
static void do_ic_ivau(void *p)  { asm volatile("ic ivau, %0; dsb sy; isb" :: "r"(p) : "memory"); }

int main(void) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    uint64_t frq = rdcntfrq();
    printf("=== Timer ===\n");
    printf("CNTFRQ_EL0 = %llu Hz (1 tick = %.3f ns)\n", frq, 1e9 / (double)frq);

    void *buf = mmap(NULL, 64 * 1024 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (buf == MAP_FAILED) { perror("mmap"); return 1; }
    memset(buf, 0x55, 4096);

    printf("\n=== Cache Maintenance Instructions in EL0 ===\n");
    test_dc_instruction("dc civac", do_dc_civac, buf);
    test_dc_instruction("dc cvac",  do_dc_cvac,  buf);
    test_dc_instruction("dc cvau",  do_dc_cvau,  buf);
    test_dc_instruction("dc cvap",  do_dc_cvap,  buf);
    test_dc_instruction("dc zva",   do_dc_zva,   buf);
    test_dc_instruction("ic ivau",  do_ic_ivau,  buf);

    printf("\n=== Superpage Test ===\n");
    void *sp = mmap(NULL, 4 * 1024 * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, VM_FLAGS_SUPERPAGE_SIZE_2MB, 0);
    if (sp == MAP_FAILED) {
        perror("  mmap 2MB superpage");
    } else {
        printf("  mmap 2MB superpage: SUCCESS (%p)\n", sp);
        munmap(sp, 4 * 1024 * 1024);
    }

    printf("\n=== IOReport AMC Stats Test ===\n");
    void *lib = dlopen("/usr/lib/libIOReport.dylib", RTLD_NOW);
    if (!lib) {
        printf("  dlopen libIOReport failed: %s\n", dlerror());
        return 0;
    }
    IOReportCopyChannelsInGroup_t pCopy = dlsym(lib, "IOReportCopyChannelsInGroup");
    IOReportCreateSubscription_t pSub = dlsym(lib, "IOReportCreateSubscription");
    IOReportCreateSamples_t pSamp = dlsym(lib, "IOReportCreateSamples");
    IOReportCreateSamplesDelta_t pDelta = dlsym(lib, "IOReportCreateSamplesDelta");
    IOReportIterate_t pIter = dlsym(lib, "IOReportIterate");
    IOReportChannelGetChannelName_t pChName = dlsym(lib, "IOReportChannelGetChannelName");
    IOReportSimpleGetIntegerValue_t pVal = dlsym(lib, "IOReportSimpleGetIntegerValue");

    if (!pCopy || !pSub || !pSamp || !pDelta || !pIter || !pChName || !pVal) {
        printf("  Failed to resolve IOReport symbols\n");
        return 0;
    }

    CFDictionaryRef ch = pCopy(CFSTR("AMC Stats"), NULL, 0, 0, 0);
    if (!ch) {
        printf("  IOReportCopyChannelsInGroup(AMC Stats) returned NULL\n");
        return 0;
    }
    CFMutableDictionaryRef mch = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, ch);
    CFMutableDictionaryRef sub_ch = NULL;
    void *sub = pSub(NULL, mch, &sub_ch, 0, NULL);
    if (!sub) {
        printf("  IOReportCreateSubscription returned NULL\n");
        return 0;
    }

    // Touch 64MB strided by 128B (to force DRAM access)
    uint8_t *p = (uint8_t *)buf;
    for (size_t i = 0; i < 64 * 1024 * 1024; i += 16384) p[i] = (uint8_t)i;

    CFDictionaryRef s1 = pSamp(sub, sub_ch, NULL);
    volatile uint64_t acc = 0;
    // Stride 4096 across 64MB (16384 accesses, far exceeding 16MB L2 + 8MB SLC)
    for (size_t i = 0; i < 64 * 1024 * 1024; i += 4096) {
        acc += p[i];
    }
    CFDictionaryRef s2 = pSamp(sub, sub_ch, NULL);
    CFDictionaryRef delta = pDelta(s1, s2, NULL);

    printf("  acc=%llu; IOReport AMC Stats non-zero deltas:\n", acc);
    pIter(delta, ^int(CFDictionaryRef item) {
        CFStringRef name = pChName(item);
        char cname[128] = {0};
        if (name) CFStringGetCString(name, cname, sizeof(cname), kCFStringEncodingUTF8);
        int64_t v = pVal(item, 0);
        if (v != 0 && (strstr(cname, "DCS") || strstr(cname, "PCPU") || strstr(cname, "ECPU"))) {
            printf("    %-24s : %lld\n", cname, v);
        }
        return 0;
    });

    munmap(buf, 64 * 1024 * 1024);
    return 0;
}
