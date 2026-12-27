/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/term/out.h>

#include <assert.h>
#include <lib/term/keys.h>
#include <printf.h>
#include <string.h>

void term_out_init(term_out_t *o, io_handle_t *io, char *buf, size_t cap) {
    DEBUG_ASSERT(cap > 0);
    o->io = io;
    o->buf = buf;
    o->cap = cap;
    o->len = 0;
    o->attr = TERM_ATTR_DEFAULT;
    o->attr_known = false;
}

void term_out_flush(term_out_t *o) {
    size_t done = 0;
    while (done < o->len) {
        ssize_t n = io_write(o->io, o->buf + done, o->len - done);
        if (n <= 0) {
            break;
        }
        done += (size_t)n;
    }
    o->len = 0;
}

void term_out_write(term_out_t *o, const char *s, size_t len) {
    while (len > 0) {
        if (o->len == o->cap) {
            term_out_flush(o);
        }
        size_t n = o->cap - o->len;
        if (n > len) {
            n = len;
        }
        memcpy(o->buf + o->len, s, n);
        o->len += n;
        s += n;
        len -= n;
    }
}

void term_out_puts(term_out_t *o, const char *s) {
    term_out_write(o, s, strlen(s));
}

void term_out_putc(term_out_t *o, char c) {
    term_out_write(o, &c, 1);
}

static int printf_out(const char *str, size_t len, void *state) {
    term_out_write((term_out_t *)state, str, len);
    return (int)len;
}

void term_out_vprintf(term_out_t *o, const char *fmt, va_list ap) {
    _printf_engine(printf_out, o, fmt, ap);
}

void term_out_printf(term_out_t *o, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    term_out_vprintf(o, fmt, ap);
    va_end(ap);
}

void term_out_move(term_out_t *o, unsigned int row, unsigned int col) {
    term_out_printf(o, "\x1b[%u;%uH", row + 1, col + 1);
}

void term_out_clear_screen(term_out_t *o) {
    term_out_puts(o, "\x1b[H\x1b[2J");
}

void term_out_clear_eol(term_out_t *o) {
    term_out_puts(o, "\x1b[K");
}

void term_out_erase_chars(term_out_t *o, unsigned int n) {
    if (n > 0) { // a count of 0 means 1 to a terminal
        term_out_printf(o, "\x1b[%uX", n);
    }
}

void term_out_scroll_region(term_out_t *o, unsigned int top, unsigned int bottom) {
    term_out_printf(o, "\x1b[%u;%ur", top + 1, bottom + 1);
}

void term_out_reset_scroll_region(term_out_t *o) {
    term_out_puts(o, "\x1b[r");
}

void term_out_index(term_out_t *o) {
    term_out_puts(o, "\x1b"
                     "D");
}

static void sgr_color(term_out_t *o, unsigned int color, unsigned int base, unsigned int bright) {
    if (color == TERM_COLOR_DEFAULT) {
        term_out_printf(o, ";%u", base + 9);
    } else if (color >= TERM_COLOR_BRIGHT) {
        term_out_printf(o, ";%u", bright + (color - TERM_COLOR_BRIGHT));
    } else {
        term_out_printf(o, ";%u", base + color);
    }
}

void term_out_attr(term_out_t *o, term_attr_t attr) {
    if (o->attr_known && o->attr == attr) {
        return;
    }
    // reset, then set everything: a terminal that missed a step still ends up right
    term_out_puts(o, "\x1b[0");
    unsigned int flags = term_attr_flags(attr);
    if (flags & TERM_ATTR_BOLD) {
        term_out_puts(o, ";1");
    }
    if (flags & TERM_ATTR_UNDERLINE) {
        term_out_puts(o, ";4");
    }
    if (flags & TERM_ATTR_REVERSE) {
        term_out_puts(o, ";7");
    }
    if (term_attr_fg(attr) != TERM_COLOR_DEFAULT) {
        sgr_color(o, term_attr_fg(attr), 30, 90);
    }
    if (term_attr_bg(attr) != TERM_COLOR_DEFAULT) {
        sgr_color(o, term_attr_bg(attr), 40, 100);
    }
    term_out_putc(o, 'm');
    o->attr = attr;
    o->attr_known = true;
}

void term_out_cursor_visible(term_out_t *o, bool visible) {
    term_out_puts(o, visible ? "\x1b[?25h" : "\x1b[?25l");
}

void term_out_alt_screen(term_out_t *o, bool on) {
    term_out_puts(o, on ? "\x1b[?1049h" : "\x1b[?1049l");
}

void term_out_invalidate(term_out_t *o) {
    o->attr_known = false;
}

void term_out_teardown(term_out_t *o, unsigned int rows) {
    term_out_reset_scroll_region(o);
    term_out_invalidate(o);
    term_out_attr(o, TERM_ATTR_DEFAULT);
    term_out_cursor_visible(o, true);
    term_out_move(o, rows > 0 ? rows - 1 : 0, 0);
    term_out_clear_eol(o);
    term_out_flush(o);
}

void term_query_size(term_out_t *o, struct term_keys *keys) {
    // save the cursor, move as far as the terminal allows, ask where that is, restore
    term_out_puts(o, "\x1b"
                     "7\x1b[999;999H\x1b[6n\x1b"
                     "8");
    term_keys_await_cpr(keys);
    term_out_flush(o);
}
