/*
 * mpstop - an htop/nvtop-like monitor for Apple Silicon GPUs (Metal / MPS).
 * SPDX-License-Identifier: MIT
 */
#ifndef MPSTOP_H
#define MPSTOP_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#ifndef MPSTOP_VERSION
#define MPSTOP_VERSION "0.1.0"
#endif

#define MAX_FREQS 64
#define HISTORY_LEN 1024

/* Facts about the GPU that do not change while running. */
typedef struct {
    char model[64];      /* "Apple M4" */
    char chip[32];       /* "t8132" */
    char os_version[32]; /* "15.2" */
    int cores;           /* GPU core count */
    uint64_t mem_total;  /* unified memory, bytes */
    double freqs_mhz[MAX_FREQS]; /* index = P-state number (0 = OFF) */
    int nfreqs;
    double fmax_mhz;
} gpu_info_t;

/* One sample of GPU-wide metrics. Fields marked has_* may be unavailable. */
typedef struct {
    double util;          /* Device Utilization %   */
    double renderer;      /* Renderer Utilization % */
    double tiler;         /* Tiler Utilization %    */
    uint64_t mem_used;    /* In use system memory   */
    uint64_t mem_alloc;   /* Alloc system memory    */
    uint32_t recoveries;  /* GPU resets since boot  */

    bool has_freq;
    double freq_mhz;      /* residency-weighted average while active */
    double active_pct;    /* % of interval the GPU was not OFF       */

    bool has_power;
    double power_w;

    bool has_temp;
    double temp_c;        /* average of GPU die sensors */
    double temp_max_c;
} gpu_sample_t;

/* A process that holds at least one GPU client connection. */
typedef struct {
    pid_t pid;
    uid_t uid;
    bool has_uid;
    char user[24];
    char name[64];      /* short name                    */
    char cmd[512];      /* full command line if readable */
    char api[16];       /* Metal / OpenCL / OpenGL       */
    int clients;        /* number of GPU user clients    */
    uint64_t gpu_ns;    /* accumulated GPU time, ns      */
    double gpu_pct;     /* GPU busy % during last interval */
    bool has_cpu;
    double cpu_pct;
    bool has_mem;
    uint64_t mem;       /* physical footprint (includes GPU buffers) */
    uint64_t last_submit_ns; /* CLOCK_UPTIME_RAW ns of last submission */
} gpu_proc_t;

typedef struct {
    gpu_proc_t *v;
    int n, cap;
} proc_list_t;

/* gpu.c: IOKit accelerator */
int  gpu_init(gpu_info_t *info);
int  gpu_sample(gpu_sample_t *s);
int  gpu_procs(proc_list_t *out, double elapsed_s);
void gpu_shutdown(void);

/* ioreport.c: frequency residency + energy (libIOReport, no root needed) */
int  ioreport_init(void);
void ioreport_sample(const gpu_info_t *info, gpu_sample_t *s);
void ioreport_shutdown(void);

/* smc.c: temperature sensors */
int  smc_init(void);
void smc_sample(gpu_sample_t *s);
void smc_shutdown(void);

/* procinfo.c: per-pid enrichment (name, user, cmdline, cpu, memory) */
void procinfo_fill(gpu_proc_t *p, double elapsed_s);
void procinfo_gc(void);

/* util.c */
double now_s(void);
uint64_t uptime_ns(void);
void fmt_bytes(char *buf, size_t n, uint64_t bytes);
void fmt_duration(char *buf, size_t n, uint64_t ns);
void json_escape(char *dst, size_t n, const char *src);

#endif
