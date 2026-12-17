/*
 * GPU power and clock frequency from IOReport, the private framework that
 * powermetrics is built on. Unlike powermetrics it does not need root.
 *
 * The library is loaded with dlopen so that mpstop still runs (without
 * power/frequency) if Apple ever moves or changes it.
 *
 * SPDX-License-Identifier: MIT
 */
#include "mpstop.h"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct __IOReportSubscriptionCF *IOReportSubscriptionRef;

static struct {
    CFDictionaryRef (*CopyChannelsInGroup)(CFStringRef, CFStringRef, uint64_t, uint64_t, uint64_t);
    void (*MergeChannels)(CFDictionaryRef, CFDictionaryRef, CFTypeRef);
    IOReportSubscriptionRef (*CreateSubscription)(void *, CFMutableDictionaryRef, CFMutableDictionaryRef *, uint64_t, CFTypeRef);
    CFDictionaryRef (*CreateSamples)(IOReportSubscriptionRef, CFMutableDictionaryRef, CFTypeRef);
    CFDictionaryRef (*CreateSamplesDelta)(CFDictionaryRef, CFDictionaryRef, CFTypeRef);
    CFStringRef (*ChannelGetGroup)(CFDictionaryRef);
    CFStringRef (*ChannelGetSubGroup)(CFDictionaryRef);
    CFStringRef (*ChannelGetChannelName)(CFDictionaryRef);
    CFStringRef (*ChannelGetUnitLabel)(CFDictionaryRef);
    int64_t (*SimpleGetIntegerValue)(CFDictionaryRef, int32_t);
    int32_t (*StateGetCount)(CFDictionaryRef);
    CFStringRef (*StateGetNameForIndex)(CFDictionaryRef, int32_t);
    int64_t (*StateGetResidency)(CFDictionaryRef, int32_t);
} R;

static void *g_lib;
static IOReportSubscriptionRef g_sub;
static CFMutableDictionaryRef g_subbed;
static CFMutableDictionaryRef g_channels;
static CFDictionaryRef g_prev;
static double g_prev_t;

#define LOAD(field, sym)                                   \
    do {                                                   \
        *(void **)(&R.field) = dlsym(g_lib, "IOReport" sym); \
        if (!R.field) return -1;                           \
    } while (0)

static int load_symbols(void) {
    g_lib = dlopen("/usr/lib/libIOReport.dylib", RTLD_LAZY);
    if (!g_lib) return -1;
    LOAD(CopyChannelsInGroup, "CopyChannelsInGroup");
    LOAD(MergeChannels, "MergeChannels");
    LOAD(CreateSubscription, "CreateSubscription");
    LOAD(CreateSamples, "CreateSamples");
    LOAD(CreateSamplesDelta, "CreateSamplesDelta");
    LOAD(ChannelGetGroup, "ChannelGetGroup");
    LOAD(ChannelGetSubGroup, "ChannelGetSubGroup");
    LOAD(ChannelGetChannelName, "ChannelGetChannelName");
    LOAD(ChannelGetUnitLabel, "ChannelGetUnitLabel");
    LOAD(SimpleGetIntegerValue, "SimpleGetIntegerValue");
    LOAD(StateGetCount, "StateGetCount");
    LOAD(StateGetNameForIndex, "StateGetNameForIndex");
    LOAD(StateGetResidency, "StateGetResidency");
    return 0;
}

static void add_group(const char *group, const char *subgroup) {
    CFStringRef g = CFStringCreateWithCString(NULL, group, kCFStringEncodingUTF8);
    CFStringRef sg = subgroup ? CFStringCreateWithCString(NULL, subgroup, kCFStringEncodingUTF8) : NULL;
    CFDictionaryRef ch = R.CopyChannelsInGroup(g, sg, 0, 0, 0);
    if (ch) {
        if (!g_channels) g_channels = CFDictionaryCreateMutableCopy(NULL, 0, ch);
        else R.MergeChannels(g_channels, ch, NULL);
        CFRelease(ch);
    }
    CFRelease(g);
    if (sg) CFRelease(sg);
}

int ioreport_init(void) {
    if (load_symbols() != 0) return -1;
    add_group("Energy Model", NULL);
    add_group("GPU Stats", "GPU Performance States");
    if (!g_channels) return -1;
    g_sub = R.CreateSubscription(NULL, g_channels, &g_subbed, 0, NULL);
    if (!g_sub || !g_subbed) return -1;
    g_prev = R.CreateSamples(g_sub, g_subbed, NULL);
    g_prev_t = now_s();
    return g_prev ? 0 : -1;
}

static bool cfeq(CFStringRef a, const char *b) {
    if (!a) return false;
    char buf[128];
    if (!CFStringGetCString(a, buf, sizeof(buf), kCFStringEncodingUTF8)) return false;
    return strcmp(buf, b) == 0;
}

static double unit_to_joules(CFStringRef unit) {
    char u[16] = {0};
    if (unit) CFStringGetCString(unit, u, sizeof(u), kCFStringEncodingUTF8);
    if (!strcmp(u, "mJ")) return 1e-3;
    if (!strcmp(u, "uJ")) return 1e-6;
    if (!strcmp(u, "nJ")) return 1e-9;
    if (!strcmp(u, "J")) return 1.0;
    return 0.0;
}

/* P-state index for a GPUPH state name; -1 means the GPU was off/idle. */
static int pstate_index(CFStringRef name, int pos) {
    char buf[32] = {0};
    if (name) CFStringGetCString(name, buf, sizeof(buf), kCFStringEncodingUTF8);
    if (!strcmp(buf, "OFF") || !strcmp(buf, "IDLE") || !strcmp(buf, "DOWN")) return -1;
    if (buf[0] == 'P' && buf[1] >= '0' && buf[1] <= '9') return atoi(buf + 1);
    return pos;
}

void ioreport_sample(const gpu_info_t *info, gpu_sample_t *s) {
    if (!g_sub) return;
    CFDictionaryRef cur = R.CreateSamples(g_sub, g_subbed, NULL);
    if (!cur) return;
    double t = now_s();
    double dt = t - g_prev_t;
    CFDictionaryRef delta = R.CreateSamplesDelta(g_prev, cur, NULL);
    CFRelease(g_prev);
    g_prev = cur;
    g_prev_t = t;
    if (!delta) return;

    CFArrayRef arr = CFDictionaryGetValue(delta, CFSTR("IOReportChannels"));
    double gpu_energy_new = -1, gpu_energy_legacy = -1;
    double active_ticks = 0, total_ticks = 0, weighted = 0;
    bool saw_pstates = false;

    for (CFIndex i = 0; arr && i < CFArrayGetCount(arr); i++) {
        CFDictionaryRef ch = CFArrayGetValueAtIndex(arr, i);
        CFStringRef group = R.ChannelGetGroup(ch);
        CFStringRef name = R.ChannelGetChannelName(ch);

        if (cfeq(group, "Energy Model")) {
            if (cfeq(name, "GPU Energy")) {
                double k = unit_to_joules(R.ChannelGetUnitLabel(ch));
                if (k > 0) gpu_energy_new = (double)R.SimpleGetIntegerValue(ch, 0) * k;
            } else if (cfeq(name, "GPU")) {
                double k = unit_to_joules(R.ChannelGetUnitLabel(ch));
                if (k > 0) gpu_energy_legacy = (double)R.SimpleGetIntegerValue(ch, 0) * k;
            }
        } else if (cfeq(group, "GPU Stats") && cfeq(name, "GPUPH")) {
            saw_pstates = true;
            int n = R.StateGetCount(ch);
            for (int k = 0; k < n; k++) {
                double res = (double)R.StateGetResidency(ch, k);
                if (res <= 0) continue;
                total_ticks += res;
                int idx = pstate_index(R.StateGetNameForIndex(ch, k), k);
                if (idx < 0) continue;
                active_ticks += res;
                if (idx < info->nfreqs) weighted += res * info->freqs_mhz[idx];
            }
        }
    }
    CFRelease(delta);

    double joules = gpu_energy_new > 0 ? gpu_energy_new : gpu_energy_legacy;
    if (joules >= 0 && dt > 0) {
        s->has_power = true;
        s->power_w = joules / dt;
    }
    if (saw_pstates && total_ticks > 0) {
        s->has_freq = info->nfreqs > 0;
        s->active_pct = active_ticks / total_ticks * 100.0;
        s->freq_mhz = active_ticks > 0 ? weighted / active_ticks : 0;
    }
}

void ioreport_shutdown(void) {
    if (g_prev) CFRelease(g_prev);
    if (g_channels) CFRelease(g_channels);
    if (g_subbed) CFRelease(g_subbed);
    g_prev = NULL;
    g_channels = g_subbed = NULL;
    g_sub = NULL; /* owned by IOReport; never documented as releasable */
}
