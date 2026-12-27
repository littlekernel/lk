/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lib/term/attr.h>
#include <lib/term/parser.h>
#include <lk/compiler.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * A VT100 subset terminal emulator for consoles that draw on a local screen (pc VGA text,
 * framebuffers). The emulator keeps the cursor, the scrolling region, the attribute and the
 * parser state; the screen itself belongs to the driver, which supplies four operations.
 *
 *   static void put(void *ctx, unsigned x, unsigned y, uint8_t ch, term_attr_t a) { ... }
 *   ...
 *   static const term_emu_ops_t ops = {.put = put, .fill = fill, .scroll = scroll,
 *                                      .cursor = cursor};
 *   static term_emu_t emu;
 *
 *   term_emu_init(&emu, &ops, NULL, 80, 25);
 *   term_emu_putc(&emu, c);                // every byte printed to the console
 *
 * It runs inside the console's output path, panics included, so it takes no locks, never
 * allocates or asserts, and clamps every coordinate before handing it to the driver. A
 * sequence torn apart by other output is recovered from at the next ESC.
 *
 * Attributes reach the driver resolved: foreground and background are concrete colours 0-15
 * (bold has become the bright foreground, reverse has swapped them, the defaults are white on
 * black), and TERM_ATTR_UNDERLINE is the only flag left.
 *
 * One deliberate difference from a VT100: a line feed on the last row, below the scrolling
 * region, scrolls the whole screen instead of doing nothing, so plain output printed while a
 * full-screen program's region is set (a panic report) is never lost.
 *
 * Understood: printable text with deferred wrap; BS, HT, LF/VT/FF, CR; ESC 7/8 (save/restore),
 * D (index), M (reverse index), E (next line), c (reset); CSI A-G, H/f, d, ` (cursor),
 * J, K, X (erase), L, M (insert/delete lines), S, T (scroll), r (scrolling region),
 * s/u (save/restore), m (SGR: bold, underline, reverse, 8/16 colours and the 16 colour
 * subset of 38;5/48;5), ?25 h/l (cursor visibility). Everything else is consumed and ignored,
 * including queries: the emulator never answers, so nothing printed can inject input. Bytes
 * from 0x80 up are UTF-8, drawn as one '?' per code point.
 */

__BEGIN_CDECLS

typedef struct term_emu_ops {
    // draw ch at (x, y)
    void (*put)(void *ctx, unsigned int x, unsigned int y, uint8_t ch, term_attr_t attr);
    // blank the w x h block at (x, y) in attr's background
    void (*fill)(void *ctx, unsigned int x, unsigned int y, unsigned int w, unsigned int h,
                 term_attr_t attr);
    // scroll rows top through bottom (inclusive) up by n (down for n < 0); the rows exposed
    // are blanked in attr's background
    void (*scroll)(void *ctx, unsigned int top, unsigned int bottom, int n, term_attr_t attr);
    // the cursor moved other than by printing, or was shown or hidden
    void (*cursor)(void *ctx, unsigned int x, unsigned int y, bool visible);
} term_emu_ops_t;

typedef struct term_emu {
    const term_emu_ops_t *ops;
    void *ctx;
    term_parser_t parser;
    uint16_t cols, rows;
    uint16_t x, y;
    uint16_t top, bottom; // scrolling region, inclusive
    term_attr_t attr;     // as set by SGR
    term_attr_t drawn;    // attr resolved for the driver
    bool wrap_pending;    // the last column was written; the next character wraps first
    bool cursor_visible;
    uint8_t utf8_left; // continuation bytes still to skip
    uint16_t saved_x, saved_y;
    term_attr_t saved_attr;
} term_emu_t;

void term_emu_init(term_emu_t *e, const term_emu_ops_t *ops, void *ctx, unsigned int cols,
                   unsigned int rows);

void term_emu_putc(term_emu_t *e, uint8_t c);

// Back to a sane state without touching the screen's contents or the cursor's position: no
// partial sequence, the full screen as the scrolling region, the default attribute, cursor
// shown. For the panic shell, whatever a program left behind.
void term_emu_reset(term_emu_t *e);

__END_CDECLS
