/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lib/io.h>
#include <lib/term/attr.h>
#include <lk/compiler.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>

/*
 * Terminal output: escape sequences for a full-screen program, collected in a caller-supplied
 * buffer and written to an io handle in large pieces. Rows and columns are 0 based here.
 *
 * Usage:
 *
 *   static char buf[512];
 *   term_out_t o;
 *   term_out_init(&o, stdout->io, buf, sizeof(buf));
 *
 *   term_out_cursor_visible(&o, false);
 *   term_out_move(&o, rows - 1, 0);
 *   term_out_attr(&o, TERM_ATTR(TERM_COLOR_WHITE, TERM_COLOR_BLUE, TERM_ATTR_BOLD));
 *   term_out_printf(&o, "[%d] %s", n, name);
 *   term_out_clear_eol(&o);
 *   term_out_attr(&o, TERM_ATTR_DEFAULT);
 *   term_out_cursor_visible(&o, true);
 *   term_out_flush(&o);                    // once per frame
 *
 *   // on the way out, whatever happened
 *   term_out_teardown(&o, rows);
 *
 * Size of a serial terminal: there is no way to be told, so ask where the cursor ends up
 * after moving it as far down and right as it goes, and wait for the reply as a key:
 *
 *   term_query_size(&o, &keys);
 *   ... feed input to term_keys_feed() until TERM_KEY_CPR (row, col are the size), or give
 *   ... up after half a second with term_keys_cancel_cpr() and assume 80x24
 *
 * Output never contains a bare LF: consoles turn it into CR LF, so the cursor is placed with
 * term_out_move() instead.
 */

__BEGIN_CDECLS

typedef struct term_out {
    io_handle_t *io;
    char *buf;
    size_t cap;
    size_t len;
    term_attr_t attr; // what the terminal has now, as far as we know
    bool attr_known;
} term_out_t;

void term_out_init(term_out_t *o, io_handle_t *io, char *buf, size_t cap);

// Write out everything collected, in as many pieces as the handle takes it. If the handle fails
// or accepts nothing the rest is dropped.
void term_out_flush(term_out_t *o);

// Raw bytes, unfiltered: the caller sanitizes untrusted text.
void term_out_write(term_out_t *o, const char *s, size_t len);
void term_out_puts(term_out_t *o, const char *s);
void term_out_putc(term_out_t *o, char c);
void term_out_printf(term_out_t *o, const char *fmt, ...) __PRINTFLIKE(2, 3);
void term_out_vprintf(term_out_t *o, const char *fmt, va_list ap);

void term_out_move(term_out_t *o, unsigned int row, unsigned int col);
void term_out_clear_screen(term_out_t *o); // also homes the cursor
void term_out_clear_eol(term_out_t *o);    // to the end of the line, in the current attribute

// Blank n columns from the cursor on, which stays put, in the current attribute.
void term_out_erase_chars(term_out_t *o, unsigned int n);

// Scrolling region, rows top through bottom inclusive. Setting it homes the cursor.
void term_out_scroll_region(term_out_t *o, unsigned int top, unsigned int bottom);
void term_out_reset_scroll_region(term_out_t *o);

// Scroll the region up by one: the cursor must be on its bottom row.
void term_out_index(term_out_t *o);

// Sets the attribute for what follows; emits nothing when it is already in effect.
void term_out_attr(term_out_t *o, term_attr_t attr);

void term_out_cursor_visible(term_out_t *o, bool visible);

// Switch to the alternate screen and back. Leaving it restores what was on the terminal
// before, cursor included; terminals without one ignore the request.
void term_out_alt_screen(term_out_t *o, bool on);

// Forget the terminal's assumed attribute, after something else may have written to it.
void term_out_invalidate(term_out_t *o);

// Restore what a full-screen program changes: full scroll region, default attribute, visible
// cursor, and the cursor at the start of a cleared last row. Flushes.
void term_out_teardown(term_out_t *o, unsigned int rows);

struct term_keys;

// Ask the terminal for its size (see above). Flushes.
void term_query_size(term_out_t *o, struct term_keys *keys);

__END_CDECLS
