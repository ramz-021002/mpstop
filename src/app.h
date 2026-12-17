/* SPDX-License-Identifier: MIT */
#ifndef MPSTOP_APP_H
#define MPSTOP_APP_H

#include "mpstop.h"

typedef struct {
    double delay;     /* seconds between samples */
    long iterations;  /* 0 = run forever */
    bool json;
    bool show_all;    /* include clients that never used the GPU */
    bool color;
} opts_t;

typedef struct {
    opts_t opt;
    gpu_info_t info;
    gpu_sample_t s;
    proc_list_t procs;
    double last_t;
    unsigned long samples;
    bool has_ioreport, has_smc;

    /* history ring buffers, newest at h_head - 1 */
    float h_util[HISTORY_LEN];
    float h_power[HISTORY_LEN];
    float h_mem[HISTORY_LEN];   /* GPU-allocated memory, % of total */
    int h_head, h_n;
    double power_peak;
} app_t;

void app_collect(app_t *a);
int  ui_run(app_t *a);

#endif
