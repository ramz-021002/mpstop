/* SPDX-License-Identifier: MIT */
#include "mpstop.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

double now_s(void) {
    return (double)clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e9;
}

/* Same clock the GPU driver uses for lastSubmittedTime. */
uint64_t uptime_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

void fmt_bytes(char *buf, size_t n, uint64_t b) {
    const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = (double)b;
    int u = 0;
    while (v >= 1024.0 && u < 4) { v /= 1024.0; u++; }
    if (u == 0) snprintf(buf, n, "%llu B", (unsigned long long)b);
    else if (v >= 100) snprintf(buf, n, "%.0f %s", v, units[u]);
    else if (v >= 10) snprintf(buf, n, "%.1f %s", v, units[u]);
    else snprintf(buf, n, "%.2f %s", v, units[u]);
}

void fmt_duration(char *buf, size_t n, uint64_t ns) {
    double s = (double)ns / 1e9;
    if (s < 60) snprintf(buf, n, "%.1fs", s);
    else if (s < 3600) snprintf(buf, n, "%dm%02ds", (int)s / 60, (int)s % 60);
    else if (s < 86400) snprintf(buf, n, "%dh%02dm", (int)s / 3600, ((int)s / 60) % 60);
    else snprintf(buf, n, "%dd%02dh", (int)(s / 86400), ((int)s / 3600) % 24);
}

void json_escape(char *dst, size_t n, const char *src) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p && o + 7 < n; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = (char)c; }
        else if (c == '\n') { dst[o++] = '\\'; dst[o++] = 'n'; }
        else if (c == '\t') { dst[o++] = '\\'; dst[o++] = 't'; }
        else if (c < 0x20) o += (size_t)snprintf(dst + o, n - o, "\\u%04x", c);
        else dst[o++] = (char)c;
    }
    dst[o] = 0;
}
