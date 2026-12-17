/*
 * Per-process details for GPU clients: user, full command line, CPU %, and
 * physical memory footprint (which on Apple Silicon includes the process's
 * GPU buffers, since memory is unified).
 *
 * Command line, CPU and memory are only readable for your own processes
 * unless mpstop runs as root; other columns then show "-".
 *
 * SPDX-License-Identifier: MIT
 */
#include "mpstop.h"

#include <libproc.h>
#include <mach/mach_time.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/resource.h>
#include <sys/sysctl.h>

typedef struct {
    pid_t pid;
    uint64_t start_us;
    unsigned gen;
    uid_t uid;
    bool has_uid;
    char user[24];
    char name[64];
    char cmd[512];
    uint64_t cpu_ns;
    bool has_cpu_prev;
} entry_t;

static entry_t *g_tab;
static int g_n, g_cap;
static unsigned g_gen = 1;
static double g_tick_ns; /* mach ticks -> ns */

static entry_t *lookup(pid_t pid) {
    for (int i = 0; i < g_n; i++)
        if (g_tab[i].pid == pid) return &g_tab[i];
    if (g_n == g_cap) {
        int cap = g_cap ? g_cap * 2 : 64;
        entry_t *nt = realloc(g_tab, (size_t)cap * sizeof(entry_t));
        if (!nt) return NULL;
        g_tab = nt;
        g_cap = cap;
    }
    entry_t *e = &g_tab[g_n++];
    memset(e, 0, sizeof(*e));
    e->pid = pid;
    return e;
}

static void username(uid_t uid, char *buf, size_t n) {
    static struct { uid_t uid; char name[24]; } cache[32];
    static int ncache;
    for (int i = 0; i < ncache; i++)
        if (cache[i].uid == uid) { snprintf(buf, n, "%s", cache[i].name); return; }
    struct passwd *pw = getpwuid(uid);
    char tmp[24];
    if (pw && pw->pw_name) snprintf(tmp, sizeof(tmp), "%s", pw->pw_name);
    else snprintf(tmp, sizeof(tmp), "%u", (unsigned)uid);
    if (ncache < 32) { cache[ncache].uid = uid; memcpy(cache[ncache].name, tmp, sizeof(tmp)); ncache++; }
    snprintf(buf, n, "%s", tmp);
}

/* argv joined by spaces, with argv[0] reduced to its basename */
static void read_cmdline(pid_t pid, char *out, size_t outn) {
    out[0] = 0;
    static int argmax;
    if (!argmax) {
        int mib[2] = {CTL_KERN, KERN_ARGMAX};
        size_t sz = sizeof(argmax);
        if (sysctl(mib, 2, &argmax, &sz, NULL, 0) != 0 || argmax <= 0) argmax = 256 * 1024;
    }
    char *buf = malloc((size_t)argmax);
    if (!buf) return;
    int mib[3] = {CTL_KERN, KERN_PROCARGS2, pid};
    size_t sz = (size_t)argmax;
    if (sysctl(mib, 3, buf, &sz, NULL, 0) != 0 || sz < sizeof(int)) { free(buf); return; }

    int argc;
    memcpy(&argc, buf, sizeof(argc));
    char *p = buf + sizeof(int), *end = buf + sz;
    while (p < end && *p) p++; /* exec path */
    while (p < end && !*p) p++; /* padding */

    size_t len = 0;
    for (int a = 0; a < argc && p < end; a++) {
        const char *arg = p;
        while (p < end && *p) p++;
        if (p >= end) break;
        p++;
        if (a == 0) {
            const char *slash = strrchr(arg, '/');
            if (slash && slash[1]) arg = slash + 1;
        }
        int w = snprintf(out + len, outn - len, "%s%s", len ? " " : "", arg);
        if (w < 0 || (size_t)w >= outn - len) { len = outn - 1; break; }
        len += (size_t)w;
    }
    out[len] = 0;
    for (char *c = out; *c; c++)
        if (*c == '\n' || *c == '\t' || *c == '\r') *c = ' ';
    free(buf);
}

void procinfo_fill(gpu_proc_t *p, double elapsed_s) {
    if (g_tick_ns == 0) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        g_tick_ns = (double)tb.numer / tb.denom;
    }
    entry_t *e = lookup(p->pid);
    if (!e) return;

    struct kinfo_proc kp;
    size_t sz = sizeof(kp);
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, p->pid};
    uint64_t start_us = 0;
    bool have_kp = sysctl(mib, 4, &kp, &sz, NULL, 0) == 0 && sz == sizeof(kp);
    if (have_kp)
        start_us = (uint64_t)kp.kp_proc.p_starttime.tv_sec * 1000000u + (uint64_t)kp.kp_proc.p_starttime.tv_usec;

    if (e->gen == 0 || e->start_us != start_us) { /* new process (or pid reuse) */
        pid_t pid = e->pid;
        memset(e, 0, sizeof(*e));
        e->pid = pid;
        e->start_us = start_us;
        if (have_kp) {
            e->uid = kp.kp_eproc.e_ucred.cr_uid;
            e->has_uid = true;
            username(e->uid, e->user, sizeof(e->user));
        }
        char nm[2 * MAXCOMLEN + 1];
        if (proc_name(p->pid, nm, sizeof(nm)) > 0) snprintf(e->name, sizeof(e->name), "%s", nm);
        read_cmdline(p->pid, e->cmd, sizeof(e->cmd));
    }
    e->gen = g_gen;

    p->uid = e->uid;
    p->has_uid = e->has_uid;
    snprintf(p->user, sizeof(p->user), "%s", e->has_uid ? e->user : "?");
    if (e->name[0]) snprintf(p->name, sizeof(p->name), "%s", e->name);
    snprintf(p->cmd, sizeof(p->cmd), "%s", e->cmd[0] ? e->cmd : p->name);

    struct rusage_info_v2 ri;
    if (proc_pid_rusage(p->pid, RUSAGE_INFO_V2, (rusage_info_t *)&ri) == 0) {
        uint64_t cpu_ns = (uint64_t)((double)(ri.ri_user_time + ri.ri_system_time) * g_tick_ns);
        if (e->has_cpu_prev && elapsed_s > 0 && cpu_ns >= e->cpu_ns) {
            p->has_cpu = true;
            p->cpu_pct = (double)(cpu_ns - e->cpu_ns) / (elapsed_s * 1e9) * 100.0;
        }
        e->cpu_ns = cpu_ns;
        e->has_cpu_prev = true;
        p->has_mem = true;
        p->mem = ri.ri_phys_footprint;
    }
}

void procinfo_gc(void) {
    int w = 0;
    for (int r = 0; r < g_n; r++)
        if (g_tab[r].gen == g_gen) g_tab[w++] = g_tab[r];
    g_n = w;
    g_gen++;
}
