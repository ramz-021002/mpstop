/*
 * mpstop - GPU monitor for Apple Silicon (Metal / MPS), in the spirit of
 * nvtop and htop.
 *
 * SPDX-License-Identifier: MIT
 */
#include "app.h"

#include <getopt.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static void usage(FILE *f) {
    fprintf(f,
        "mpstop %s - GPU monitor for Apple Silicon (Metal / MPS)\n"
        "\n"
        "Usage: mpstop [options]\n"
        "\n"
        "Options:\n"
        "  -d, --delay SECONDS     refresh interval (default 1.0, min 0.1)\n"
        "  -a, --all               also list processes that have not used the GPU yet\n"
        "  -j, --json              print one JSON object per sample (NDJSON) instead of the UI\n"
        "  -n, --iterations N      exit after N samples (handy with --json)\n"
        "  -C, --no-color          monochrome UI (also honoured: NO_COLOR env var)\n"
        "  -v, --version           print version and exit\n"
        "  -h, --help              show this help\n"
        "\n"
        "Keys: arrows/PgUp/PgDn select, s/F6 sort, r reverse, a all/active, k/F9 kill,\n"
        "      space pause, +/- interval, h/F1 help, q quit\n"
        "\n"
        "No sudo needed. Command line, CPU%% and memory of other users' processes\n"
        "are only visible when run as root.\n",
        MPSTOP_VERSION);
}

void app_collect(app_t *a) {
    gpu_sample_t s;
    memset(&s, 0, sizeof(s));
    gpu_sample(&s);
    if (a->has_ioreport) ioreport_sample(&a->info, &s);
    if (a->has_smc) smc_sample(&s);

    double t = now_s();
    double elapsed = a->last_t > 0 ? t - a->last_t : 0;
    a->last_t = t;
    gpu_procs(&a->procs, elapsed);
    a->s = s;

    /* the first call only establishes baselines; its rates are not meaningful */
    if (a->samples++ == 0) return;

    a->h_util[a->h_head] = (float)s.util;
    a->h_power[a->h_head] = s.has_power ? (float)s.power_w : 0.0f;
    a->h_mem[a->h_head] = a->info.mem_total ? (float)((double)s.mem_alloc / (double)a->info.mem_total * 100.0) : 0.0f;
    a->h_head = (a->h_head + 1) % HISTORY_LEN;
    if (a->h_n < HISTORY_LEN) a->h_n++;
    if (s.has_power && s.power_w > a->power_peak) a->power_peak = s.power_w;
}

static void json_num(const char *key, bool has, double v, int prec, bool comma) {
    if (has && isfinite(v)) printf("\"%s\":%.*f", key, prec, v);
    else printf("\"%s\":null", key);
    if (comma) putchar(',');
}

static void print_json(app_t *a) {
    const gpu_info_t *g = &a->info;
    const gpu_sample_t *s = &a->s;
    char esc[1100];

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    gmtime_r(&ts.tv_sec, &tm);
    char when[40];
    strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%S", &tm);

    printf("{\"timestamp\":\"%s.%03ldZ\",\"interval_s\":%.3f,", when, ts.tv_nsec / 1000000, a->opt.delay);
    json_escape(esc, sizeof(esc), g->model);
    printf("\"gpu\":{\"model\":\"%s\",", esc);
    json_escape(esc, sizeof(esc), g->chip);
    printf("\"chip\":\"%s\",\"cores\":%d,", esc, g->cores);
    printf("\"utilization_pct\":%.0f,\"renderer_pct\":%.0f,\"tiler_pct\":%.0f,", s->util, s->renderer, s->tiler);
    json_num("frequency_mhz", s->has_freq, s->freq_mhz, 0, true);
    json_num("frequency_max_mhz", g->fmax_mhz > 0, g->fmax_mhz, 0, true);
    json_num("active_residency_pct", s->has_freq, s->active_pct, 1, true);
    json_num("power_w", s->has_power, s->power_w, 3, true);
    json_num("temperature_c", s->has_temp, s->temp_c, 1, true);
    json_num("temperature_max_c", s->has_temp, s->temp_max_c, 1, true);
    printf("\"memory_in_use_bytes\":%llu,\"memory_allocated_bytes\":%llu,\"memory_total_bytes\":%llu,",
           (unsigned long long)s->mem_used, (unsigned long long)s->mem_alloc, (unsigned long long)g->mem_total);
    printf("\"recoveries\":%u},", s->recoveries);

    printf("\"processes\":[");
    bool first = true;
    for (int i = 0; i < a->procs.n; i++) {
        const gpu_proc_t *p = &a->procs.v[i];
        if (!a->opt.show_all && p->gpu_ns == 0) continue;
        if (!first) putchar(',');
        first = false;
        printf("{\"pid\":%d,", p->pid);
        json_escape(esc, sizeof(esc), p->user);
        printf("\"user\":\"%s\",", esc);
        json_escape(esc, sizeof(esc), p->name);
        printf("\"name\":\"%s\",", esc);
        json_escape(esc, sizeof(esc), p->cmd);
        printf("\"command\":\"%s\",", esc);
        json_escape(esc, sizeof(esc), p->api);
        printf("\"api\":\"%s\",\"clients\":%d,", esc, p->clients);
        printf("\"gpu_pct\":%.2f,\"gpu_time_ns\":%llu,", p->gpu_pct, (unsigned long long)p->gpu_ns);
        json_num("cpu_pct", p->has_cpu, p->cpu_pct, 1, true);
        if (p->has_mem) printf("\"memory_bytes\":%llu}", (unsigned long long)p->mem);
        else printf("\"memory_bytes\":null}");
    }
    printf("]}\n");
    fflush(stdout);
}

static int run_json(app_t *a) {
    for (long i = 0; a->opt.iterations == 0 || i < a->opt.iterations; i++) {
        usleep((useconds_t)(a->opt.delay * 1e6));
        app_collect(a);
        print_json(a);
    }
    return 0;
}

int main(int argc, char **argv) {
    setlocale(LC_CTYPE, "");

    app_t *a = calloc(1, sizeof(app_t));
    if (!a) return 1;
    a->opt.delay = 1.0;
    a->opt.color = getenv("NO_COLOR") == NULL || getenv("NO_COLOR")[0] == 0;

    static const struct option longopts[] = {
        {"delay", required_argument, NULL, 'd'},
        {"all", no_argument, NULL, 'a'},
        {"json", no_argument, NULL, 'j'},
        {"iterations", required_argument, NULL, 'n'},
        {"no-color", no_argument, NULL, 'C'},
        {"no-colour", no_argument, NULL, 'C'},
        {"version", no_argument, NULL, 'v'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0},
    };
    int c;
    while ((c = getopt_long(argc, argv, "d:ajn:Cvh", longopts, NULL)) != -1) {
        char *end;
        switch (c) {
        case 'd':
            a->opt.delay = strtod(optarg, &end);
            if (*end || !(a->opt.delay > 0)) { fprintf(stderr, "mpstop: invalid delay '%s'\n", optarg); return 2; }
            if (a->opt.delay < 0.1) a->opt.delay = 0.1;
            if (a->opt.delay > 60) a->opt.delay = 60;
            break;
        case 'a': a->opt.show_all = true; break;
        case 'j': a->opt.json = true; break;
        case 'n':
            a->opt.iterations = strtol(optarg, &end, 10);
            if (*end || a->opt.iterations <= 0) { fprintf(stderr, "mpstop: invalid iteration count '%s'\n", optarg); return 2; }
            break;
        case 'C': a->opt.color = false; break;
        case 'v': printf("mpstop %s\n", MPSTOP_VERSION); return 0;
        case 'h': usage(stdout); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (optind < argc) { usage(stderr); return 2; }

    struct utsname u;
    if (uname(&u) == 0 && strcmp(u.machine, "arm64") != 0) {
        fprintf(stderr, "mpstop: this tool needs an Apple Silicon Mac (found %s).\n", u.machine);
        return 1;
    }
    if (gpu_init(&a->info) != 0) {
        fprintf(stderr, "mpstop: no Apple GPU (IOAccelerator) found.\n");
        return 1;
    }
    a->has_ioreport = ioreport_init() == 0;
    a->has_smc = smc_init() == 0;

    if (!a->opt.json && (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))) {
        fprintf(stderr, "mpstop: not a terminal; use --json for machine-readable output.\n");
        return 1;
    }

    app_collect(a); /* baseline for rate calculations */
    int rc = a->opt.json ? run_json(a) : ui_run(a);

    ioreport_shutdown();
    smc_shutdown();
    gpu_shutdown();
    free(a->procs.v);
    free(a);
    return rc;
}
