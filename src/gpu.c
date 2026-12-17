/*
 * GPU-wide statistics and per-process GPU time from the IOKit registry.
 *
 * Every Apple GPU driver (AGXAccelerator*) publishes a PerformanceStatistics
 * dictionary, and each process that opens the GPU gets an AGXDeviceUserClient
 * child whose "AppUsage" array carries the accumulated GPU time in ns.
 * None of this needs root.
 *
 * SPDX-License-Identifier: MIT
 */
#include "mpstop.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

static io_service_t g_accel = IO_OBJECT_NULL;

/* previous accumulated GPU time per pid, sorted by pid */
typedef struct { pid_t pid; uint64_t ns; } prev_t;
static prev_t *g_prev = NULL;
static int g_nprev = 0;

static bool cf_get_i64(CFDictionaryRef d, CFStringRef key, int64_t *out) {
    CFTypeRef v = CFDictionaryGetValue(d, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return false;
    return CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, out);
}

static void cf_to_cstr(CFTypeRef v, char *buf, size_t n) {
    buf[0] = 0;
    if (!v) return;
    if (CFGetTypeID(v) == CFStringGetTypeID()) {
        CFStringGetCString((CFStringRef)v, buf, (CFIndex)n, kCFStringEncodingUTF8);
    } else if (CFGetTypeID(v) == CFDataGetTypeID()) {
        CFIndex len = CFDataGetLength((CFDataRef)v);
        if ((size_t)len >= n) len = (CFIndex)n - 1;
        memcpy(buf, CFDataGetBytePtr((CFDataRef)v), (size_t)len);
        buf[len] = 0;
    }
}

static void load_freq_table(gpu_info_t *info) {
    io_service_t pmgr = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("pmgr"));
    if (!pmgr) return;
    CFTypeRef v = IORegistryEntryCreateCFProperty(pmgr, CFSTR("voltage-states9"), kCFAllocatorDefault, 0);
    if (v && CFGetTypeID(v) == CFDataGetTypeID()) {
        const uint8_t *p = CFDataGetBytePtr((CFDataRef)v);
        CFIndex len = CFDataGetLength((CFDataRef)v);
        /* pairs of little-endian uint32: frequency, voltage */
        int n = 0;
        uint32_t raw[MAX_FREQS];
        uint32_t maxraw = 0;
        for (CFIndex off = 0; off + 8 <= len && n < MAX_FREQS; off += 8) {
            uint32_t f;
            memcpy(&f, p + off, 4);
            raw[n++] = f;
            if (f > maxraw) maxraw = f;
        }
        /* Older SoCs publish Hz, some newer ones kHz. Normalise to MHz. */
        double div = maxraw > 100000000u ? 1e6 : (maxraw > 100000u ? 1e3 : 1.0);
        for (int i = 0; i < n; i++) {
            info->freqs_mhz[i] = raw[i] / div;
            if (info->freqs_mhz[i] > info->fmax_mhz) info->fmax_mhz = info->freqs_mhz[i];
        }
        info->nfreqs = n;
    }
    if (v) CFRelease(v);
    IOObjectRelease(pmgr);
}

int gpu_init(gpu_info_t *info) {
    memset(info, 0, sizeof(*info));

    g_accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    if (!g_accel) return -1;

    CFTypeRef v = IORegistryEntryCreateCFProperty(g_accel, CFSTR("model"), kCFAllocatorDefault, 0);
    cf_to_cstr(v, info->model, sizeof(info->model));
    if (v) CFRelease(v);
    if (!info->model[0]) snprintf(info->model, sizeof(info->model), "Apple GPU");

    v = IORegistryEntryCreateCFProperty(g_accel, CFSTR("gpu-core-count"), kCFAllocatorDefault, 0);
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &info->cores);
    if (v) CFRelease(v);

    char matched[64] = {0};
    v = IORegistryEntryCreateCFProperty(g_accel, CFSTR("IONameMatched"), kCFAllocatorDefault, 0);
    cf_to_cstr(v, matched, sizeof(matched));
    if (v) CFRelease(v);
    const char *comma = strchr(matched, ',');
    snprintf(info->chip, sizeof(info->chip), "%s", comma ? comma + 1 : matched);

    size_t sz = sizeof(info->mem_total);
    sysctlbyname("hw.memsize", &info->mem_total, &sz, NULL, 0);
    sz = sizeof(info->os_version);
    if (sysctlbyname("kern.osproductversion", info->os_version, &sz, NULL, 0) != 0) info->os_version[0] = 0;

    load_freq_table(info);
    return 0;
}

int gpu_sample(gpu_sample_t *s) {
    if (!g_accel) return -1;
    CFTypeRef v = IORegistryEntryCreateCFProperty(g_accel, CFSTR("PerformanceStatistics"), kCFAllocatorDefault, 0);
    if (!v) return -1;
    if (CFGetTypeID(v) == CFDictionaryGetTypeID()) {
        CFDictionaryRef d = (CFDictionaryRef)v;
        int64_t x;
        if (cf_get_i64(d, CFSTR("Device Utilization %"), &x)) s->util = (double)x;
        if (cf_get_i64(d, CFSTR("Renderer Utilization %"), &x)) s->renderer = (double)x;
        if (cf_get_i64(d, CFSTR("Tiler Utilization %"), &x)) s->tiler = (double)x;
        if (cf_get_i64(d, CFSTR("In use system memory"), &x)) s->mem_used = (uint64_t)x;
        if (cf_get_i64(d, CFSTR("Alloc system memory"), &x)) s->mem_alloc = (uint64_t)x;
        if (cf_get_i64(d, CFSTR("recoveryCount"), &x)) s->recoveries = (uint32_t)x;
    }
    CFRelease(v);
    return 0;
}

/* "pid 606, WindowServer" */
static bool parse_creator(CFTypeRef v, pid_t *pid, char *name, size_t n) {
    char buf[128];
    cf_to_cstr(v, buf, sizeof(buf));
    if (strncmp(buf, "pid ", 4) != 0) return false;
    char *end = NULL;
    long p = strtol(buf + 4, &end, 10);
    if (end == buf + 4 || p <= 0) return false;
    *pid = (pid_t)p;
    if (*end == ',') end++;
    while (*end == ' ') end++;
    snprintf(name, n, "%s", end);
    return true;
}

static int cmp_pid(const void *a, const void *b) {
    pid_t x = ((const gpu_proc_t *)a)->pid, y = ((const gpu_proc_t *)b)->pid;
    return (x > y) - (x < y);
}

static uint64_t prev_lookup(pid_t pid, bool *found) {
    int lo = 0, hi = g_nprev - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (g_prev[mid].pid == pid) { *found = true; return g_prev[mid].ns; }
        if (g_prev[mid].pid < pid) lo = mid + 1; else hi = mid - 1;
    }
    *found = false;
    return 0;
}

static gpu_proc_t *list_push(proc_list_t *l) {
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 64;
        gpu_proc_t *nv = realloc(l->v, (size_t)cap * sizeof(gpu_proc_t));
        if (!nv) return NULL;
        l->v = nv;
        l->cap = cap;
    }
    gpu_proc_t *p = &l->v[l->n++];
    memset(p, 0, sizeof(*p));
    return p;
}

int gpu_procs(proc_list_t *out, double elapsed_s) {
    out->n = 0;
    if (!g_accel) return -1;

    io_iterator_t it;
    if (IORegistryEntryGetChildIterator(g_accel, kIOServicePlane, &it) != KERN_SUCCESS) return -1;

    io_registry_entry_t child;
    while ((child = IOIteratorNext(it))) {
        CFTypeRef creator = IORegistryEntryCreateCFProperty(child, CFSTR("IOUserClientCreator"), kCFAllocatorDefault, 0);
        pid_t pid;
        char name[64];
        if (creator && parse_creator(creator, &pid, name, sizeof(name))) {
            gpu_proc_t *p = list_push(out);
            if (p) {
                p->pid = pid;
                snprintf(p->name, sizeof(p->name), "%s", name);
                p->clients = 1;
                CFTypeRef usage = IORegistryEntryCreateCFProperty(child, CFSTR("AppUsage"), kCFAllocatorDefault, 0);
                if (usage && CFGetTypeID(usage) == CFArrayGetTypeID()) {
                    CFIndex cnt = CFArrayGetCount((CFArrayRef)usage);
                    for (CFIndex i = 0; i < cnt; i++) {
                        CFTypeRef e = CFArrayGetValueAtIndex((CFArrayRef)usage, i);
                        if (!e || CFGetTypeID(e) != CFDictionaryGetTypeID()) continue;
                        int64_t t;
                        if (cf_get_i64((CFDictionaryRef)e, CFSTR("accumulatedGPUTime"), &t) && t > 0)
                            p->gpu_ns += (uint64_t)t;
                        if (cf_get_i64((CFDictionaryRef)e, CFSTR("lastSubmittedTime"), &t) && (uint64_t)t > p->last_submit_ns)
                            p->last_submit_ns = (uint64_t)t;
                        if (!p->api[0])
                            cf_to_cstr(CFDictionaryGetValue((CFDictionaryRef)e, CFSTR("API")), p->api, sizeof(p->api));
                    }
                }
                if (usage) CFRelease(usage);
            }
        }
        if (creator) CFRelease(creator);
        IOObjectRelease(child);
    }
    IOObjectRelease(it);

    /* merge clients of the same process */
    qsort(out->v, (size_t)out->n, sizeof(gpu_proc_t), cmp_pid);
    int w = 0;
    for (int r = 0; r < out->n; r++) {
        if (w > 0 && out->v[w - 1].pid == out->v[r].pid) {
            gpu_proc_t *d = &out->v[w - 1], *s = &out->v[r];
            d->gpu_ns += s->gpu_ns;
            d->clients += s->clients;
            if (s->last_submit_ns > d->last_submit_ns) d->last_submit_ns = s->last_submit_ns;
            if (!d->api[0]) memcpy(d->api, s->api, sizeof(d->api));
        } else {
            if (w != r) out->v[w] = out->v[r];
            w++;
        }
    }
    out->n = w;

    /* GPU % from the change in accumulated time */
    prev_t *np = malloc((size_t)(out->n ? out->n : 1) * sizeof(prev_t));
    for (int i = 0; i < out->n; i++) {
        gpu_proc_t *p = &out->v[i];
        bool found;
        uint64_t before = prev_lookup(p->pid, &found);
        if (found && elapsed_s > 0 && p->gpu_ns >= before)
            p->gpu_pct = (double)(p->gpu_ns - before) / (elapsed_s * 1e9) * 100.0;
        if (np) { np[i].pid = p->pid; np[i].ns = p->gpu_ns; }
        procinfo_fill(p, elapsed_s);
    }
    free(g_prev);
    g_prev = np;
    g_nprev = np ? out->n : 0;
    procinfo_gc();
    return 0;
}

void gpu_shutdown(void) {
    if (g_accel) IOObjectRelease(g_accel);
    g_accel = IO_OBJECT_NULL;
    free(g_prev);
    g_prev = NULL;
    g_nprev = 0;
}
