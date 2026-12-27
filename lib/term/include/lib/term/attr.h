/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <stdint.h>

/*
 * Character attributes as one 16 bit value: a foreground and background colour, each one of
 * the 16 ANSI colours or the terminal's default, plus bold, underline and reverse.
 *
 *   term_attr_t a = TERM_ATTR(TERM_COLOR_YELLOW, TERM_COLOR_BLUE, TERM_ATTR_BOLD);
 *   term_attr_t plain = TERM_ATTR_DEFAULT;
 */

typedef uint16_t term_attr_t;

enum term_color {
    TERM_COLOR_BLACK,
    TERM_COLOR_RED,
    TERM_COLOR_GREEN,
    TERM_COLOR_YELLOW,
    TERM_COLOR_BLUE,
    TERM_COLOR_MAGENTA,
    TERM_COLOR_CYAN,
    TERM_COLOR_WHITE,
    TERM_COLOR_BRIGHT, // add to the above for the bright variants, 8-15
    TERM_COLOR_DEFAULT = 16,
};

#define TERM_ATTR_BOLD      (1u << 10)
#define TERM_ATTR_UNDERLINE (1u << 11)
#define TERM_ATTR_REVERSE   (1u << 12)

#define TERM_ATTR(fg, bg, flags) ((term_attr_t)((fg) | ((bg) << 5) | (flags)))
#define TERM_ATTR_DEFAULT        TERM_ATTR(TERM_COLOR_DEFAULT, TERM_COLOR_DEFAULT, 0)

static inline unsigned int term_attr_fg(term_attr_t a) {
    return a & 0x1f;
}

static inline unsigned int term_attr_bg(term_attr_t a) {
    return (a >> 5) & 0x1f;
}

static inline unsigned int term_attr_flags(term_attr_t a) {
    return a & (TERM_ATTR_BOLD | TERM_ATTR_UNDERLINE | TERM_ATTR_REVERSE);
}
