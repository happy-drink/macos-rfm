#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <dlfcn.h>
#include <CoreFoundation/CoreFoundation.h>

typedef CFDictionaryRef (*IOReportCopyAllChannels_t)(uint64_t a, uint64_t b);
typedef CFDictionaryRef (*IOReportCopyChannelsInGroup_t)(CFStringRef g, CFStringRef sg, uint64_t a, uint64_t b, uint64_t c);
typedef int (*IOReportIterate_t)(CFDictionaryRef samples, int (^block)(CFDictionaryRef));
typedef CFStringRef (*IOReportChannelGetStr_t)(CFDictionaryRef ch);

static char g_seen[128][64];
static int g_nseen = 0;

int main(void) {
    void *lib = dlopen("/usr/lib/libIOReport.dylib", RTLD_NOW);
    if (!lib) { printf("dlopen failed: %s\n", dlerror()); return 1; }

    IOReportCopyAllChannels_t pAll = dlsym(lib, "IOReportCopyAllChannels");
    IOReportCopyChannelsInGroup_t pGrp = dlsym(lib, "IOReportCopyChannelsInGroup");
    IOReportIterate_t pIter = dlsym(lib, "IOReportIterate");
    IOReportChannelGetStr_t pGetGrp = dlsym(lib, "IOReportChannelGetGroup");
    IOReportChannelGetStr_t pGetSub = dlsym(lib, "IOReportChannelGetSubGroup");
    IOReportChannelGetStr_t pGetName = dlsym(lib, "IOReportChannelGetChannelName");

    if (!pAll || !pGrp || !pIter || !pGetGrp || !pGetSub || !pGetName) {
        printf("Missing IOReport symbols\n");
        return 1;
    }

    printf("=== 1. ALL IOReport Groups (unique) ===\n");
    CFDictionaryRef all = pAll(0, 0);
    if (!all) { printf("IOReportCopyAllChannels returned NULL\n"); return 1; }

    __block int total_ch = 0;
    pIter(all, ^int(CFDictionaryRef item) {
        total_ch++;
        CFStringRef g = pGetGrp(item);
        char gs[64] = {0};
        if (g) CFStringGetCString(g, gs, sizeof(gs), kCFStringEncodingUTF8);
        int found = 0;
        for (int i = 0; i < g_nseen; i++) if (strcmp(g_seen[i], gs) == 0) { found = 1; break; }
        if (!found && g_nseen < 128) {
            strncpy(g_seen[g_nseen++], gs, 63);
            printf("  Group: %s\n", gs);
        }
        return 0;
    });
    printf("Total channels across all groups: %d\n\n", total_ch);

    printf("=== 2. ALL Channels in 'AMC Stats' ===\n");
    CFDictionaryRef amc = pGrp(CFSTR("AMC Stats"), NULL, 0, 0, 0);
    if (amc) {
        pIter(amc, ^int(CFDictionaryRef item) {
            CFStringRef sg = pGetSub(item), nm = pGetName(item);
            char sgs[64] = {0}, nms[128] = {0};
            if (sg) CFStringGetCString(sg, sgs, sizeof(sgs), kCFStringEncodingUTF8);
            if (nm) CFStringGetCString(nm, nms, sizeof(nms), kCFStringEncodingUTF8);
            printf("  [%-24s] %s\n", sgs, nms);
            return 0;
        });
        CFRelease(amc);
    }

    printf("\n=== 3. Any channel matching RFM/REF/TRR/RAA/MR4/DRAM/DCS/MCC/MEM/ACT/THROT ===\n");
    pIter(all, ^int(CFDictionaryRef item) {
        CFStringRef g = pGetGrp(item), sg = pGetSub(item), nm = pGetName(item);
        char gs[64] = {0}, sgs[64] = {0}, nms[128] = {0};
        if (g) CFStringGetCString(g, gs, sizeof(gs), kCFStringEncodingUTF8);
        if (sg) CFStringGetCString(sg, sgs, sizeof(sgs), kCFStringEncodingUTF8);
        if (nm) CFStringGetCString(nm, nms, sizeof(nms), kCFStringEncodingUTF8);
        if (strcmp(gs, "AMC Stats") == 0) return 0; // already printed above
        if (strcasestr(nms, "rfm") || strcasestr(nms, "ref") || strcasestr(nms, "trr") ||
            strcasestr(nms, "raa") || strcasestr(nms, "mr4") || strcasestr(nms, "dram") ||
            strcasestr(nms, "dcs") || strcasestr(nms, "mcc") || strcasestr(nms, "amcc") ||
            strcasestr(nms, "throt") || strcasestr(gs, "AMC") || strcasestr(gs, "DRAM") ||
            strcasestr(gs, "MCC") || strcasestr(gs, "DCS") || strcasestr(gs, "Mem")) {
            printf("  [%s / %s] %s\n", gs, sgs, nms);
        }
        return 0;
    });

    CFRelease(all);
    return 0;
}
