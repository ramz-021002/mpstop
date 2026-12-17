/*
 * The interactive full-screen view: meters, history graphs and a process
 * table, drawn with plain ANSI escape sequences.
 *
 * SPDX-License-Identifier: MIT
 */
#include "app.h"
#include "term.h"

#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wchar.h>

/* ------------------------------------------------------------------ */
/* frame buffer and clipped text output                                */

static char *fb;
static size_t fb_len, fb_cap;
static bool g_color = true;
static int W, H;
static int col, lim;

static void fb_add(const char *s, size_t n) {
    if (fb_len + n + 1 > fb_cap) {
        size_t cap = fb_cap ? fb_cap * 2 : 65536;
        while (cap < fb_len + n + 1) cap *= 2;
        char *nb = realloc(fb, cap);
        if (!nb) return;
        fb = nb;
        fb_cap = cap;
    }
    memcpy(fb + fb_len, s, n);
    fb_len += n;
}
static void fb_str(const char *s) { fb_add(s, strlen(s)); }
static void fb_fmt(const char *fmt, ...) {
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) fb_add(tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
}

static void at(int row, int c) {
    fb_fmt("\x1b[%d;%dH", row + 1, c + 1);
    col = c;
    lim = W;
}
static void sgr(const char *code) { fb_fmt("\x1b[%sm", code); }
static void fg(const char *code) { if (g_color) sgr(code); }
static void reset(void) { fb_str("\x1b[0m"); }
/* clear to end of line, unless the line is already full (EL would erase the last cell) */
static void eol(void) { reset(); if (col < W) fb_str("\x1b[K"); }
/* colour when enabled, otherwise the given monochrome attribute (or nothing) */
static void style(const char *colored, const char *mono) {
    if (g_color) sgr(colored);
    else if (mono) sgr(mono);
}

static int utf8_decode(const char *s, uint32_t *cp) {
    const unsigned char *u = (const unsigned char *)s;
    if (u[0] < 0x80) { *cp = u[0]; return 1; }
    int n = (u[0] & 0xE0) == 0xC0 ? 2 : (u[0] & 0xF0) == 0xE0 ? 3 : (u[0] & 0xF8) == 0xF0 ? 4 : 0;
    if (!n) { *cp = '?'; return 1; }
    uint32_t c = u[0] & (0x7F >> n);
    for (int i = 1; i < n; i++) {
        if ((u[i] & 0xC0) != 0x80) { *cp = '?'; return 1; }
        c = (c << 6) | (u[i] & 0x3F);
    }
    *cp = c;
    return n;
}
static int cp_width(uint32_t cp) {
    if (cp < 0x80) return 1;
    int w = wcwidth((wchar_t)cp);
    return w < 0 ? 1 : w;
}
static int str_width(const char *s) {
    int w = 0;
    while (*s) {
        uint32_t cp;
        s += utf8_decode(s, &cp);
        w += cp_width(cp);
    }
    return w;
}

/* Writes s using at most n columns (and never past lim). Returns columns used. */
static int text(const char *s, int n) {
    int used = 0;
    if (n > lim - col) n = lim - col;
    while (*s && used < n) {
        uint32_t cp;
        int len = utf8_decode(s, &cp);
        int w = cp_width(cp);
        if (used + w > n) break;
        if (cp < 0x20 || cp == 0x7f) fb_add("?", 1);
        else fb_add(s, (size_t)len);
        s += len;
        used += w;
    }
    col += used;
    return used;
}
static void spaces(int n) {
    if (n > lim - col) n = lim - col;
    for (int i = 0; i < n; i++) fb_add(" ", 1);
    if (n > 0) col += n;
}
static void text_l(const char *s, int n) { spaces(n - text(s, n)); }
static void text_r(const char *s, int n) {
    int w = str_width(s);
    if (w < n) spaces(n - w);
    text(s, n);
}
static void repeat(const char *glyph, int n) { /* glyph must be 1 column wide */
    if (n > lim - col) n = lim - col;
    for (int i = 0; i < n; i++) fb_str(glyph);
    if (n > 0) col += n;
}

/* ------------------------------------------------------------------ */
/* widgets                                                             */

static const char *level_color(double f) { return f >= 0.85 ? "31" : f >= 0.60 ? "33" : "32"; }
static double clamp01(double x) { return isfinite(x) ? (x < 0 ? 0 : x > 1 ? 1 : x) : 0; }

/* compact sizes in the style of htop: 512M, 3.66G, 24.0G */
static void fmt_short(char *buf, size_t n, uint64_t b) {
    const char *u = "KMGT";
    double v = (double)b / 1024.0;
    int i = 0;
    while (v >= 1000 && i < 3) { v /= 1024.0; i++; }
    if (v >= 100) snprintf(buf, n, "%.0f%c", v, u[i]);
    else if (v >= 10) snprintf(buf, n, "%.1f%c", v, u[i]);
    else snprintf(buf, n, "%.2f%c", v, u[i]);
}

/*
 * htop-style meter, exactly `width` columns:
 *
 *    GPU[||||||||||||||||||||||               63%]
 *
 * Each segment is a run of '|' in its own colour. The value text is
 * right-aligned inside the brackets and takes the colour of the segment it
 * sits on, or the dim "shadow" colour over the empty part.
 */
typedef struct { double frac; const char *color; } seg_t;

#define METER_MAX 1024
static void meter(const char *label, int lw, int width, const seg_t *segs, int nseg, const char *value) {
    style("36", NULL);
    text_r(label, lw);
    reset();
    sgr("1");
    text("[", 1);
    reset();

    int cells = width - lw - 2;
    if (cells < 1) cells = 1;
    if (cells > METER_MAX) cells = METER_MAX;
    const char *color[METER_MAX];
    int filled = 0;
    double acc = 0;
    for (int s = 0; s < nseg; s++) {
        acc += clamp01(segs[s].frac);
        int end = (int)lround(clamp01(acc) * cells);
        for (; filled < end; filled++) color[filled] = segs[s].color;
    }

    int tw = str_width(value);
    if (tw > cells) tw = cells;
    int text_at = cells - tw;
    const char *cur = "";
    for (int i = 0; i < text_at; i++) {
        const char *want = i < filled ? color[i] : "90";
        if (strcmp(want, cur)) { reset(); fg(want); cur = want; }
        fb_str(i < filled ? "|" : " ");
        col++;
    }
    /* value text, coloured cell by cell like htop */
    const char *p = value;
    int pos = text_at;
    while (*p && pos < cells) {
        uint32_t cp;
        int len = utf8_decode(p, &cp);
        int cw = cp_width(cp);
        if (pos + cw > cells) break;
        const char *want = pos < filled ? color[pos] : "90";
        if (strcmp(want, cur)) { reset(); fg(want); cur = want; }
        fb_add(p, (size_t)len);
        col += cw;
        pos += cw;
        p += len;
    }
    reset();
    spaces(cells - pos);
    sgr("1");
    text("]", 1);
    reset();
}

static int ring_get(const app_t *a, const float *ring, int age, float *out) {
    if (age >= a->h_n) return 0;
    *out = ring[(a->h_head - 1 - age + HISTORY_LEN * 2) % HISTORY_LEN];
    return 1;
}

static void box_top(int row, int left, int w, const char *title, const char *right) {
    at(row, left);
    lim = left + w;
    style("90", NULL);
    text("╭─", 2);
    reset();
    style("1;36", "1");
    text(" ", 1);
    text(title, w - 4);
    text(" ", 1);
    reset();
    int rw = right ? str_width(right) + 2 : 0;
    int fill = left + w - 1 - col - rw - 1;
    style("90", NULL);
    repeat("─", fill);
    reset();
    if (right && fill >= 0) {
        text(" ", 1);
        text(right, rw - 2);
        text(" ", 1);
    }
    style("90", NULL);
    repeat("─", left + w - 1 - col);
    text("╮", 1);
    reset();
}

/* ------------------------------------------------------------------ */
/* braille line charts: each character cell holds 2x4 dots             */

typedef struct {
    const float *ring;
    double max;
    const char *color;
    const char *name;
} series_t;

#define CV_ROWS 64
#define CV_COLS 1024
static uint8_t cv_bits[CV_ROWS][CV_COLS];
static int8_t cv_series[CV_ROWS][CV_COLS];
static const uint8_t BRAILLE_BIT[4][2] = {{0x01, 0x08}, {0x02, 0x10}, {0x04, 0x20}, {0x40, 0x80}};

static void cv_dot(int ih, int x, int y, int s) {
    int cx = x / 2, cy = ih - 1 - y / 4;
    cv_bits[cy][cx] |= BRAILLE_BIT[3 - y % 4][x % 2];
    cv_series[cy][cx] = (int8_t)s;
}

/* one dot column per sample, newest on the right, joined into a line */
static void cv_plot(const app_t *a, int ih, int pw, const series_t *se, int s) {
    int dw = pw * 2, dh = ih * 4;
    int prev = -1;
    for (int x = 0; x < dw; x++) {
        float v;
        if (!ring_get(a, se->ring, dw - 1 - x, &v) || se->max <= 0) { prev = -1; continue; }
        int y = (int)lround(clamp01(v / se->max) * (dh - 1));
        int lo = y, hi = y;
        if (prev >= 0 && prev < y) lo = prev + 1;
        else if (prev > y) hi = prev - 1;
        for (int yy = lo; yy <= hi; yy++) cv_dot(ih, x, yy, s);
        prev = y;
    }
}

static void graph(const app_t *a, int top, int left, int w, int h, const series_t *series, int nseries,
                  const char *top_label, const char *mid_label) {
    if (w < 20 || h < 4) return;
    int ih = h - 2, axis = 5, pw = w - 2 - axis;
    if (ih > CV_ROWS) ih = CV_ROWS;
    if (pw > CV_COLS) pw = CV_COLS;

    /* top border with a colour legend and the time span */
    char span[32];
    double secs = pw * 2 * a->opt.delay;
    if (secs >= 120) snprintf(span, sizeof(span), "%.0f min", secs / 60);
    else snprintf(span, sizeof(span), "%.0f s", secs);
    at(top, left);
    lim = left + w;
    style("90", NULL);
    text("╭─", 2);
    reset();
    for (int s = 0; s < nseries; s++) {
        text(" ", 1);
        style(series[s].color, NULL);
        text("━ ", 2);
        style("1", "1");
        if (g_color) fg(series[s].color);
        text(series[s].name, w);
        reset();
    }
    text(" ", 1);
    style("90", NULL);
    int rw = str_width(span) + 2;
    repeat("─", left + w - 1 - col - rw);
    text(" ", 1);
    text(span, rw - 2);
    text(" ", 1);
    text("╮", 1);
    reset();

    for (int r = 0; r < ih; r++) {
        memset(cv_bits[r], 0, (size_t)pw);
        memset(cv_series[r], -1, (size_t)pw);
    }
    for (int s = nseries - 1; s >= 0; s--) cv_plot(a, ih, pw, &series[s], s); /* first series on top */

    for (int r = 0; r < ih; r++) {
        at(top + 1 + r, left);
        lim = left + w;
        style("90", NULL);
        text("│", 1);
        const char *lab = r == 0 ? top_label : r == ih / 2 ? mid_label : r == ih - 1 ? "0" : "";
        text_r(lab, axis - 1);
        text(" ", 1);
        reset();
        int cur = -2;
        for (int x = 0; x < pw; x++) {
            uint8_t b = cv_bits[r][x];
            if (!b) { fb_str(" "); col++; continue; }
            int s = cv_series[r][x];
            if (s != cur) { reset(); fg(series[s].color); cur = s; }
            char u[4] = {(char)0xE2, (char)(0xA0 | (b >> 6)), (char)(0x80 | (b & 0x3F)), 0};
            fb_add(u, 3);
            col++;
        }
        reset();
        style("90", NULL);
        text("│", 1);
        reset();
    }
    at(top + h - 1, left);
    lim = left + w;
    style("90", NULL);
    text("╰", 1);
    repeat("─", w - 2);
    text("╯", 1);
    reset();
}

/* ------------------------------------------------------------------ */
/* process table                                                       */

enum { SORT_GPU, SORT_GPUTIME, SORT_MEM, SORT_CPU, SORT_PID, SORT_USER, SORT_CMD, SORT_N };
static const char *SORT_NAME[SORT_N] = {"GPU%", "GPU TIME", "MEM", "CPU%", "PID", "USER", "COMMAND"};

typedef struct {
    int sort;
    bool reverse;
    bool paused;
    bool help;
    int sel, scroll;
    pid_t sel_pid;
    pid_t kill_pid;
    int kill_sig;
    char msg[200];
    double msg_until;
    gpu_proc_t **view;
    int nview, capview;
} ui_t;

static ui_t U;

#define CMPN(x, y) (((x) > (y)) - ((x) < (y)))
static int cmp_proc(const void *pa, const void *pb) {
    const gpu_proc_t *a = *(gpu_proc_t *const *)pa, *b = *(gpu_proc_t *const *)pb;
    int c = 0;
    switch (U.sort) {
    case SORT_GPU: c = -CMPN(a->gpu_pct, b->gpu_pct); if (!c) c = -CMPN(a->gpu_ns, b->gpu_ns); break;
    case SORT_GPUTIME: c = -CMPN(a->gpu_ns, b->gpu_ns); break;
    case SORT_MEM: c = -CMPN(a->has_mem ? a->mem : 0, b->has_mem ? b->mem : 0); break;
    case SORT_CPU: c = -CMPN(a->has_cpu ? a->cpu_pct : -1, b->has_cpu ? b->cpu_pct : -1); break;
    case SORT_PID: c = CMPN(a->pid, b->pid); break;
    case SORT_USER: c = strcmp(a->user, b->user); break;
    case SORT_CMD: c = strcasecmp(a->cmd, b->cmd); break;
    }
    if (!c) c = CMPN(a->pid, b->pid);
    return U.reverse ? -c : c;
}

static void build_view(app_t *a) {
    if (U.capview < a->procs.n) {
        int cap = a->procs.n + 64;
        gpu_proc_t **nv = realloc(U.view, (size_t)cap * sizeof(*nv));
        if (!nv) return;
        U.view = nv;
        U.capview = cap;
    }
    U.nview = 0;
    for (int i = 0; i < a->procs.n; i++)
        if (a->opt.show_all || a->procs.v[i].gpu_ns > 0) U.view[U.nview++] = &a->procs.v[i];
    qsort(U.view, (size_t)U.nview, sizeof(*U.view), cmp_proc);

    /* keep the selection on the same process across refreshes */
    if (U.sel_pid > 0) {
        for (int i = 0; i < U.nview; i++)
            if (U.view[i]->pid == U.sel_pid) { U.sel = i; break; }
    }
    if (U.sel >= U.nview) U.sel = U.nview - 1;
    if (U.sel < 0) U.sel = 0;
    U.sel_pid = U.nview ? U.view[U.sel]->pid : 0;
}

typedef struct { const char *name; int w; bool right; int sort; } column_t;

static void proc_table(app_t *a, int top, int rows) {
    bool api = W >= 92;
    column_t cols[] = {
        {"PID", 7, true, SORT_PID},     {"USER", 9, false, SORT_USER}, {"GPU%", 6, true, SORT_GPU},
        {"GPU TIME", 9, true, SORT_GPUTIME}, {"CPU%", 6, true, SORT_CPU}, {"MEM", 9, true, SORT_MEM},
        {"API", 6, false, -1},          {"COMMAND", 0, false, SORT_CMD},
    };
    int ncols = sizeof(cols) / sizeof(cols[0]);

    /* header */
    at(top, 0);
    style("30;42", "7");
    for (int i = 0; i < ncols; i++) {
        if (!api && i == 6) continue;
        bool sorted = cols[i].sort == U.sort;
        if (sorted) style("30;46", "7;4");
        spaces(1);
        if (cols[i].w == 0) {
            char hdr[64];
            snprintf(hdr, sizeof(hdr), "%s", cols[i].name);
            text(hdr, W - col);
            if (sorted) { text(U.reverse ? "▲" : "▼", 1); style("30;42", "7"); }
            spaces(W - col);
        } else {
            if (cols[i].right) text_r(cols[i].name, cols[i].w);
            else text_l(cols[i].name, cols[i].w);
            if (sorted) style("30;42", "7");
        }
    }
    reset();

    if (U.nview == 0) {
        at(top + 1, 0);
        style("90", NULL);
        text(a->opt.show_all ? "  no process has the GPU open"
                             : "  no process has used the GPU yet (press 'a' to list all GPU clients)", W);
        eol();
        for (int r = 1; r < rows; r++) { at(top + 1 + r, 0); eol(); }
        return;
    }

    int body = rows;
    if (U.sel < U.scroll) U.scroll = U.sel;
    if (U.sel >= U.scroll + body) U.scroll = U.sel - body + 1;
    if (U.scroll > U.nview - body) U.scroll = U.nview - body;
    if (U.scroll < 0) U.scroll = 0;

    for (int r = 0; r < body; r++) {
        int idx = U.scroll + r;
        at(top + 1 + r, 0);
        if (idx >= U.nview) { eol(); continue; }
        const gpu_proc_t *p = U.view[idx];
        bool sel = idx == U.sel;
        const char *base = sel ? (g_color ? "30;46" : "7") : "0";
        char buf[64];

        sgr(base);
        spaces(1);
        snprintf(buf, sizeof(buf), "%d", p->pid);
        text_r(buf, 7);
        spaces(1);
        if (!sel) fg("90");
        text_l(p->user, 9);
        sgr("0"); sgr(base);
        spaces(1);

        snprintf(buf, sizeof(buf), "%.1f", p->gpu_pct);
        if (!sel) {
            if (p->gpu_pct >= 0.05) { sgr("1"); fg(level_color(p->gpu_pct / 100.0)); }
            else fg("90");
        }
        text_r(buf, 6);
        sgr("0"); sgr(base);
        spaces(1);

        fmt_duration(buf, sizeof(buf), p->gpu_ns);
        text_r(buf, 9);
        spaces(1);

        if (p->has_cpu) snprintf(buf, sizeof(buf), "%.1f", p->cpu_pct);
        else snprintf(buf, sizeof(buf), "-");
        text_r(buf, 6);
        spaces(1);

        if (p->has_mem) fmt_short(buf, sizeof(buf), p->mem);
        else snprintf(buf, sizeof(buf), "-");
        text_r(buf, 9);
        spaces(1);

        if (api) {
            if (!sel) fg("90");
            text_l(p->api[0] ? p->api : "-", 6);
            sgr("0"); sgr(base);
            spaces(1);
        }

        /* program name in bold, arguments in normal weight */
        const char *cmd = p->cmd[0] ? p->cmd : p->name;
        const char *sp = strchr(cmd, ' ');
        char prog[256];
        size_t pl = sp ? (size_t)(sp - cmd) : strlen(cmd);
        if (pl >= sizeof(prog)) pl = sizeof(prog) - 1;
        memcpy(prog, cmd, pl);
        prog[pl] = 0;
        sgr("1");
        text(prog, W - col);
        sgr("0"); sgr(base);
        if (sp) text(sp, W - col);
        spaces(W - col);
        eol();
    }
}

/* ------------------------------------------------------------------ */
/* header, footer, help                                                */

static void title_bar(app_t *a) {
    char mem[32], left[256], right[64];
    fmt_bytes(mem, sizeof(mem), a->info.mem_total);
    snprintf(left, sizeof(left), " mpstop %s │ %s │ %d-core GPU │ %s unified │ macOS %s",
             MPSTOP_VERSION, a->info.model, a->info.cores, mem, a->info.os_version);
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    char clock[16];
    strftime(clock, sizeof(clock), "%H:%M:%S", &tm);
    snprintf(right, sizeof(right), "%s%s ", U.paused ? "PAUSED  " : "", clock);

    at(0, 0);
    style("1;97;44", "7");
    int rw = str_width(right);
    text(left, W - rw - 1);
    spaces(W - rw - col);
    if (U.paused) style("1;30;43", "1;7");
    text(right, rw);
    eol();
}

/* htop's function-key bar: key in normal text, label on a cyan background */
static void key_hint(const char *key, const char *label) {
    if (col >= W) return;
    sgr("1");
    text(key, W - col);
    reset();
    style("30;46", "7");
    text(label, W - col);
    reset();
}

static void footer(app_t *a) {
    at(H - 1, 0);
    if (U.kill_pid) {
        const gpu_proc_t *p = NULL;
        for (int i = 0; i < U.nview; i++)
            if (U.view[i]->pid == U.kill_pid) p = U.view[i];
        char q[600];
        snprintf(q, sizeof(q), " Send %s to PID %d (%s)? [y/N] ", U.kill_sig == SIGKILL ? "SIGKILL" : "SIGTERM",
                 U.kill_pid, p ? (p->cmd[0] ? p->cmd : p->name) : "?");
        style("1;97;41", "1;7");
        text(q, W);
        eol();
        return;
    }
    if (U.msg[0] && now_s() < U.msg_until) {
        style("1;33", "1");
        text(" ", W);
        text(U.msg, W);
        eol();
        return;
    }
    char sortl[32], intl[32];
    snprintf(sortl, sizeof(sortl), "Sort %-8s", SORT_NAME[U.sort]);
    char d[16];
    snprintf(d, sizeof(d), "%gs", a->opt.delay);
    snprintf(intl, sizeof(intl), "%-6s", d);
    key_hint("h", "Help  ");
    key_hint(" s", sortl);
    key_hint(" a", a->opt.show_all ? "All   " : "Active");
    key_hint(" k", "Kill  ");
    key_hint(" ␣", U.paused ? "Resume" : "Pause ");
    key_hint(" +-", intl);
    key_hint(" q", "Quit  ");
    eol();
}

static void help_box(void) {
    static const char *lines[] = {
        "Keys",
        "  ↑ ↓  PgUp PgDn  Home End   select a process",
        "  s  F6   cycle sort column      r   reverse order",
        "  a       show every GPU client / only those that used it",
        "  k  F9   send SIGTERM to process   K   send SIGKILL",
        "  space   pause / resume         + -  refresh interval",
        "  c       toggle colours         q  F10  quit",
        "",
        "Meters",
        "  GPU   device busy %      REND  renderer busy %",
        "  TILE  tiler (geometry) busy %",
        "  FREQ  average clock while active / maximum clock",
        "  POW   GPU power from the SoC energy counters",
        "  TEMP  average of the GPU die sensors, and the hottest",
        "  MEM   GPU memory in use (green) and allocated (blue)",
        "",
        "Columns",
        "  GPU%      share of GPU time in the last interval",
        "  GPU TIME  total GPU time since the process opened it",
        "  MEM       process footprint, GPU buffers included",
        "",
        "No root needed. Run with sudo to see the command line,",
        "CPU% and memory of other users' processes.",
        "",
        "Press any key to close",
    };
    int n = sizeof(lines) / sizeof(lines[0]);
    int bw = 62, bh = n + 2;
    if (bw > W) bw = W;
    if (bh > H) bh = H;
    int left = (W - bw) / 2, top = (H - bh) / 2;
    box_top(top, left, bw, "mpstop " MPSTOP_VERSION " help", NULL);
    for (int i = 0; i < bh - 2; i++) {
        at(top + 1 + i, left);
        lim = left + bw;
        style("90", NULL);
        text("│", 1);
        reset();
        bool heading = lines[i][0] && lines[i][0] != ' ';
        if (heading) style("1;36", "1");
        text_l(lines[i], bw - 2);
        reset();
        style("90", NULL);
        text("│", 1);
        reset();
    }
    at(top + bh - 1, left);
    lim = left + bw;
    style("90", NULL);
    text("╰", 1);
    repeat("─", bw - 2);
    text("╯", 1);
    reset();
}

/* ------------------------------------------------------------------ */

static void draw(app_t *a) {
    fb_len = 0;
    term_size(&W, &H);
    fb_str("\x1b[?2026h"); /* synchronized update, ignored where unsupported */

    if (W < 50 || H < 12) {
        fb_str("\x1b[H\x1b[2J");
        at(0, 0);
        text("mpstop: terminal too small", W);
        fb_str("\x1b[?2026l");
        term_write(fb, fb_len);
        return;
    }

    build_view(a);
    title_bar(a);

    const gpu_sample_t *s = &a->s;
    const gpu_info_t *g = &a->info;
    char v[96], b1[16], b2[16], b3[16];

    /* power scale: a generous guess per GPU core, grown to the observed peak */
    double pmax = g->cores > 0 ? g->cores * 2.0 : 10.0;
    if (a->power_peak * 1.1 > pmax) pmax = a->power_peak * 1.1;

    int row = 1;
    bool two = W >= 72;
    int lw = 5;
    int cw = two ? (W - 1) / 2 : W;   /* left column width   */
    int rx = cw + 1, rw = W - rx;      /* right column x/width */

    #define NEXT_CELL(width_var)                                    \
        do {                                                        \
            if (two) { at(row, rx); width_var = rw; }               \
            else { eol(); row++; at(row, 0); width_var = W; }       \
        } while (0)
    int mw;

    /* row 1: GPU | FREQ */
    at(row, 0);
    snprintf(v, sizeof(v), "%.0f%%", s->util);
    meter("GPU", lw, cw, (seg_t[]){{s->util / 100.0, "32"}}, 1, v);
    NEXT_CELL(mw);
    if (s->has_freq) snprintf(v, sizeof(v), "%.0f/%.0f MHz", s->freq_mhz, g->fmax_mhz);
    else snprintf(v, sizeof(v), "n/a");
    meter("FREQ", lw, mw, (seg_t[]){{g->fmax_mhz > 0 ? s->freq_mhz / g->fmax_mhz : 0, "36"}}, 1, v);
    eol();
    row++;

    /* row 2: REND | POW */
    at(row, 0);
    snprintf(v, sizeof(v), "%.0f%%", s->renderer);
    meter("REND", lw, cw, (seg_t[]){{s->renderer / 100.0, "32"}}, 1, v);
    NEXT_CELL(mw);
    if (s->has_power) snprintf(v, sizeof(v), "%.2f W", s->power_w);
    else snprintf(v, sizeof(v), "n/a");
    meter("POW", lw, mw, (seg_t[]){{s->has_power ? s->power_w / pmax : 0, "35"}}, 1, v);
    eol();
    row++;

    /* row 3: TILE | TEMP (average of the GPU sensors, and the hottest one) */
    at(row, 0);
    snprintf(v, sizeof(v), "%.0f%%", s->tiler);
    meter("TILE", lw, cw, (seg_t[]){{s->tiler / 100.0, "32"}}, 1, v);
    NEXT_CELL(mw);
    if (s->has_temp) snprintf(v, sizeof(v), "%.0f°C  max %.0f°C", s->temp_c, s->temp_max_c);
    else snprintf(v, sizeof(v), "n/a");
    const char *tcol = !s->has_temp ? "32" : s->temp_max_c >= 95 ? "31" : s->temp_max_c >= 80 ? "33" : "32";
    meter("TEMP", lw, mw, (seg_t[]){{s->has_temp ? s->temp_c / 110.0 : 0, tcol}}, 1, v);
    eol();
    row++;

    /* row 4: memory the GPU has in use (green) and allocated (blue) */
    at(row, 0);
    double total = g->mem_total ? (double)g->mem_total : 1;
    double fu = s->mem_used / total, fa = s->mem_alloc > s->mem_used ? (s->mem_alloc - s->mem_used) / total : 0;
    fmt_short(b1, sizeof(b1), s->mem_used);
    fmt_short(b2, sizeof(b2), s->mem_alloc);
    fmt_short(b3, sizeof(b3), g->mem_total);
    snprintf(v, sizeof(v), "%s used · %s alloc / %s", b1, b2, b3);
    if (str_width(v) > W / 2) snprintf(v, sizeof(v), "%s/%s", b2, b3);
    meter("MEM", lw, W, (seg_t[]){{fu, "32"}, {fa, "34"}}, 2, v);
    eol();
    row++;

    /* charts and the process table share the rest */
    int rest = H - 1 - row;
    int gh = 0;
    if (rest >= 14) {
        gh = rest * 2 / 5;
        if (gh > 14) gh = 14;
        if (gh < 5) gh = 5;
    }
    if (gh) {
        char pl[16], pm[16];
        snprintf(pl, sizeof(pl), "%.0fW", pmax);
        snprintf(pm, sizeof(pm), "%.0fW", pmax / 2);
        series_t usage[] = {
            {a->h_util, 100, "32", "GPU %"},
            {a->h_mem, 100, "34", "MEM %"},
        };
        if (W >= 110) {
            int gw = (W - 1) / 2;
            series_t power[] = {{a->h_power, pmax, "35", "POWER W"}};
            graph(a, row, 0, gw, gh, usage, 2, "100%", "50%");
            graph(a, row, gw + 1, W - gw - 1, gh, power, 1, pl, pm);
        } else {
            graph(a, row, 0, W, gh, usage, 2, "100%", "50%");
        }
        row += gh;
    }

    proc_table(a, row, H - 1 - row - 1);
    footer(a);
    if (U.help) help_box();

    fb_str("\x1b[?2026l");
    term_write(fb, fb_len);
}

static void set_msg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(U.msg, sizeof(U.msg), fmt, ap);
    va_end(ap);
    U.msg_until = now_s() + 3.0;
}

static const double DELAYS[] = {0.1, 0.25, 0.5, 1, 2, 3, 5, 10};

static void change_delay(app_t *a, int dir) {
    int n = sizeof(DELAYS) / sizeof(DELAYS[0]);
    int i = 0;
    while (i < n - 1 && DELAYS[i] < a->opt.delay - 1e-9) i++;
    if (dir > 0 && DELAYS[i] <= a->opt.delay + 1e-9 && i < n - 1) i++;
    else if (dir < 0 && i > 0) i--;
    a->opt.delay = DELAYS[i];
    set_msg("Refresh interval %.2gs", a->opt.delay);
}

/* returns false to quit */
static bool handle_key(app_t *a, int k) {
    if (U.kill_pid) {
        if (k == 'y' || k == 'Y') {
            if (kill(U.kill_pid, U.kill_sig) == 0)
                set_msg("Sent %s to %d", U.kill_sig == SIGKILL ? "SIGKILL" : "SIGTERM", U.kill_pid);
            else
                set_msg("Could not signal %d: %s", U.kill_pid, strerror(errno));
        }
        U.kill_pid = 0;
        return true;
    }
    if (U.help && k != KEY_RESIZE && k != KEY_NONE) {
        U.help = false;
        return !(k == 'q' || k == 'Q' || k == KEY_F10);
    }
    int page = H / 2 > 1 ? H / 2 : 1;
    switch (k) {
    case 'q': case 'Q': case KEY_F10: case KEY_ESC: return false;
    case 'h': case '?': case KEY_F1: U.help = true; break;
    case KEY_UP: U.sel--; break;
    case KEY_DOWN: U.sel++; break;
    case KEY_PGUP: U.sel -= page; break;
    case KEY_PGDN: U.sel += page; break;
    case KEY_HOME: U.sel = 0; break;
    case KEY_END: U.sel = U.nview - 1; break;
    case 's': case '>': case KEY_F6: case KEY_RIGHT: U.sort = (U.sort + 1) % SORT_N; break;
    case '<': case KEY_LEFT: U.sort = (U.sort + SORT_N - 1) % SORT_N; break;
    case 'r': case 'I': U.reverse = !U.reverse; break;
    case 'a':
        a->opt.show_all = !a->opt.show_all;
        set_msg(a->opt.show_all ? "Showing every GPU client" : "Showing processes that used the GPU");
        break;
    case 'c': g_color = !g_color; break;
    case ' ': case 'p': U.paused = !U.paused; break;
    case '+': case '=': change_delay(a, +1); break;
    case '-': case '_': change_delay(a, -1); break;
    case 'k': case 'K': case KEY_F9:
        if (U.nview > 0) {
            U.kill_pid = U.view[U.sel]->pid;
            U.kill_sig = k == 'K' ? SIGKILL : SIGTERM;
        }
        break;
    default: return true;
    }
    if (U.sel >= U.nview) U.sel = U.nview - 1;
    if (U.sel < 0) U.sel = 0;
    U.sel_pid = U.nview ? U.view[U.sel]->pid : 0;
    return true;
}

int ui_run(app_t *a) {
    g_color = a->opt.color;
    if (term_init() != 0) {
        fprintf(stderr, "mpstop: could not set up the terminal\n");
        return 1;
    }
    /* first frame after a short warm-up so rates are meaningful */
    struct timespec warm = {0, 250 * 1000000};
    nanosleep(&warm, NULL);
    app_collect(a);
    draw(a);

    double next = now_s() + a->opt.delay;
    long n = 1;
    while (!term_should_quit()) {
        int timeout = (int)((next - now_s()) * 1000);
        int k = term_read_key(timeout);
        if (term_should_quit()) break;
        if (k == KEY_NONE) {
            if (now_s() < next) continue;
            if (!U.paused) {
                app_collect(a);
                if (a->opt.iterations && ++n > a->opt.iterations) break;
            }
            next += a->opt.delay;
            if (next < now_s()) next = now_s() + a->opt.delay;
            draw(a);
            continue;
        }
        if (k != KEY_RESIZE && !handle_key(a, k)) break;
        if (k == '+' || k == '=' || k == '-' || k == '_') next = now_s() + a->opt.delay;
        draw(a);
    }
    term_restore();
    free(fb);
    free(U.view);
    return 0;
}
