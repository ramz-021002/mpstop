/* SPDX-License-Identifier: MIT */
#ifndef MPSTOP_TERM_H
#define MPSTOP_TERM_H

#include <stdbool.h>

enum {
    KEY_NONE = 0,
    KEY_ESC = 27,
    KEY_UP = 1000,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_PGUP,
    KEY_PGDN,
    KEY_HOME,
    KEY_END,
    KEY_F1,
    KEY_F6,
    KEY_F9,
    KEY_F10,
    KEY_RESIZE,
};

int  term_init(void);
void term_restore(void);
void term_size(int *w, int *h);
/* Waits up to timeout_ms for a key. Returns KEY_NONE on timeout,
 * KEY_RESIZE when the window changed size. */
int  term_read_key(int timeout_ms);
void term_write(const char *buf, unsigned long len);
bool term_should_quit(void);

#endif
