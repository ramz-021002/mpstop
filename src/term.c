/*
 * Minimal terminal handling: raw mode, alternate screen, key decoding,
 * resize and suspend/resume. No curses dependency.
 *
 * SPDX-License-Identifier: MIT
 */
#include "term.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static struct termios g_orig;
static volatile sig_atomic_t g_active, g_resized, g_quit;

#define ENTER_SEQ "\x1b[?1049h\x1b[?25l\x1b[?7l\x1b[H\x1b[2J"
#define LEAVE_SEQ "\x1b[0m\x1b[?7h\x1b[?25h\x1b[?1049l"

static void raw_on(void) {
    struct termios t = g_orig;
    t.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    t.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN); /* keep ISIG for ^C / ^Z */
    t.c_cflag |= CS8;
    t.c_cc[VMIN] = 0;
    t.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &t);
    (void)!write(STDOUT_FILENO, ENTER_SEQ, sizeof(ENTER_SEQ) - 1);
}

static void raw_off(void) {
    (void)!write(STDOUT_FILENO, LEAVE_SEQ, sizeof(LEAVE_SEQ) - 1);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig);
}

static void on_signal(int sig) {
    switch (sig) {
    case SIGWINCH: g_resized = 1; break;
    case SIGTSTP:
        if (g_active) raw_off();
        signal(SIGTSTP, SIG_DFL);
        raise(SIGTSTP);
        break;
    case SIGCONT:
        signal(SIGTSTP, on_signal);
        if (g_active) raw_on();
        g_resized = 1;
        break;
    default: g_quit = 1; break;
    }
}

void term_restore(void) {
    if (!g_active) return;
    g_active = 0;
    raw_off();
}

int term_init(void) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return -1;
    if (tcgetattr(STDIN_FILENO, &g_orig) != 0) return -1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGWINCH, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    sigaction(SIGCONT, &sa, NULL);
    signal(SIGTSTP, on_signal);
    signal(SIGPIPE, SIG_IGN);

    raw_on();
    g_active = 1;
    atexit(term_restore);
    return 0;
}

void term_size(int *w, int *h) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        *w = ws.ws_col;
        *h = ws.ws_row;
    } else {
        *w = 80;
        *h = 24;
    }
}

bool term_should_quit(void) { return g_quit != 0; }

void term_write(const char *buf, unsigned long len) {
    while (len > 0) {
        ssize_t n = write(STDOUT_FILENO, buf, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return;
        }
        buf += n;
        len -= (unsigned long)n;
    }
}

/* Decodes the escape sequence at the front of s; *used gets its length. */
static int decode_escape(const unsigned char *s, int n, int *used) {
    *used = 1;
    if (n < 2) return KEY_ESC;
    if (s[1] == 'O' && n >= 3) {
        *used = 3;
        switch (s[2]) {
        case 'A': return KEY_UP;
        case 'B': return KEY_DOWN;
        case 'C': return KEY_RIGHT;
        case 'D': return KEY_LEFT;
        case 'H': return KEY_HOME;
        case 'F': return KEY_END;
        case 'P': return KEY_F1;
        }
        return KEY_NONE;
    }
    if (s[1] != '[') return KEY_ESC; /* ESC followed by an ordinary key */

    /* CSI: parameters 0x30-0x3F, intermediates 0x20-0x2F, final 0x40-0x7E */
    int i = 2;
    while (i < n && s[i] >= 0x30 && s[i] <= 0x3F) i++;
    while (i < n && s[i] >= 0x20 && s[i] <= 0x2F) i++;
    if (i >= n) { *used = n; return KEY_NONE; }
    *used = i + 1;
    unsigned char final = s[i];
    int num = 0;
    for (int j = 2; j < i && s[j] >= '0' && s[j] <= '9'; j++) num = num * 10 + (s[j] - '0');
    switch (final) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return KEY_RIGHT;
    case 'D': return KEY_LEFT;
    case 'H': return KEY_HOME;
    case 'F': return KEY_END;
    case '~':
        switch (num) {
        case 1: case 7: return KEY_HOME;
        case 4: case 8: return KEY_END;
        case 5: return KEY_PGUP;
        case 6: return KEY_PGDN;
        case 11: return KEY_F1;
        case 17: return KEY_F6;
        case 20: return KEY_F9;
        case 21: return KEY_F10;
        }
    }
    return KEY_NONE;
}

/* bytes read from the terminal but not yet turned into keys */
static unsigned char g_in[256];
static int g_inlen;

int term_read_key(int timeout_ms) {
    if (g_resized) { g_resized = 0; return KEY_RESIZE; }
    if (g_inlen == 0) {
        struct pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
        int r = poll(&pfd, 1, timeout_ms < 0 ? 0 : timeout_ms);
        if (r < 0) {
            if (errno == EINTR && g_resized) { g_resized = 0; return KEY_RESIZE; }
            return KEY_NONE;
        }
        if (r == 0) return KEY_NONE;
        ssize_t n = read(STDIN_FILENO, g_in, sizeof(g_in));
        if (n <= 0) return KEY_NONE;
        g_inlen = (int)n;
        /* a lone ESC may be followed by the rest of a sequence a moment later */
        if (g_inlen == 1 && g_in[0] == 27) {
            struct pollfd p2 = {.fd = STDIN_FILENO, .events = POLLIN};
            if (poll(&p2, 1, 25) > 0) {
                ssize_t m = read(STDIN_FILENO, g_in + 1, sizeof(g_in) - 1);
                if (m > 0) g_inlen += (int)m;
            }
        }
    }
    int used = 1, key = g_in[0];
    if (key == 27) key = decode_escape(g_in, g_inlen, &used);
    memmove(g_in, g_in + used, (size_t)(g_inlen - used));
    g_inlen -= used;
    return key;
}
