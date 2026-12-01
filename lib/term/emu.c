/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/term/emu.h>

/*
 * Everything here may run with the console lock held and interrupts off, or with no lock at
 * all from a panic, and may be re-entered on the same cpu by a fault mid-update. So: no locks,
 * no allocation, no asserts (an assert would print back into here), and every coordinate is
 * clamped where it is used rather than trusted from the state.
 */

#define DEFAULT_FG TERM_COLOR_WHITE
#define DEFAULT_BG TERM_COLOR_BLACK
#define TAB_WIDTH  8

static unsigned int clamp(unsigned int v, unsigned int lo, unsigned int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// the attribute as the driver sees it: concrete colours, bold and reverse applied
static term_attr_t resolve(term_attr_t a) {
    unsigned int fg = term_attr_fg(a);
    unsigned int bg = term_attr_bg(a);
    const unsigned int flags = term_attr_flags(a);
    if (fg >= TERM_COLOR_DEFAULT) {
        fg = DEFAULT_FG;
    }
    if (bg >= TERM_COLOR_DEFAULT) {
        bg = DEFAULT_BG;
    }
    if ((flags & TERM_ATTR_BOLD) && fg < TERM_COLOR_BRIGHT) {
        fg += TERM_COLOR_BRIGHT;
    }
    if (flags & TERM_ATTR_REVERSE) {
        unsigned int t = fg;
        fg = bg;
        bg = t;
    }
    return TERM_ATTR(fg, bg, flags & TERM_ATTR_UNDERLINE);
}

// for erasing: the background only
static term_attr_t blank_attr(const term_emu_t *e) {
    return TERM_ATTR(DEFAULT_FG, term_attr_bg(e->drawn), 0);
}

static void set_attr(term_emu_t *e, term_attr_t a) {
    e->attr = a;
    e->drawn = resolve(a);
}

static void move_to(term_emu_t *e, unsigned int x, unsigned int y) {
    e->x = (uint16_t)clamp(x, 0, e->cols - 1u);
    e->y = (uint16_t)clamp(y, 0, e->rows - 1u);
    e->wrap_pending = false;
}

static void sync_cursor(term_emu_t *e) {
    e->ops->cursor(e->ctx, clamp(e->x, 0, e->cols - 1u), clamp(e->y, 0, e->rows - 1u),
                   e->cursor_visible);
}

static void scroll(term_emu_t *e, unsigned int top, unsigned int bottom, int n) {
    top = clamp(top, 0, e->rows - 1u);
    bottom = clamp(bottom, top, e->rows - 1u);
    const int span = (int)(bottom - top + 1);
    if (n > span) {
        n = span;
    } else if (n < -span) {
        n = -span;
    }
    if (n != 0) {
        e->ops->scroll(e->ctx, top, bottom, n, blank_attr(e));
    }
}

static void fill(term_emu_t *e, unsigned int x, unsigned int y, unsigned int w, unsigned int h) {
    if (x >= e->cols || y >= e->rows || w == 0 || h == 0) {
        return;
    }
    w = w > e->cols - x ? e->cols - x : w;
    h = h > e->rows - y ? e->rows - y : h;
    e->ops->fill(e->ctx, x, y, w, h, blank_attr(e));
}

// LF and IND: down a row, scrolling the region at its bottom. On the last row below the
// region a VT100 does nothing; here the whole screen scrolls, because a console must not
// swallow plain output, such as a panic report printed while a full-screen program's region
// is still set and its cursor sits on a status line underneath.
static void linefeed(term_emu_t *e) {
    if (e->y == e->bottom) {
        scroll(e, e->top, e->bottom, 1);
    } else if (e->y + 1u < e->rows) {
        e->y++;
    } else {
        scroll(e, 0, e->rows - 1u, 1);
    }
    e->wrap_pending = false;
}

static void reverse_index(term_emu_t *e) {
    if (e->y == e->top) {
        scroll(e, e->top, e->bottom, -1);
    } else if (e->y > 0) {
        e->y--;
    }
    e->wrap_pending = false;
}

static void print(term_emu_t *e, uint8_t ch) {
    if (e->wrap_pending) {
        e->x = 0;
        linefeed(e);
    }
    const unsigned int x = clamp(e->x, 0, e->cols - 1u);
    const unsigned int y = clamp(e->y, 0, e->rows - 1u);
    e->ops->put(e->ctx, x, y, ch, e->drawn);
    if (x + 1u >= e->cols) {
        e->wrap_pending = true;
    } else {
        e->x = (uint16_t)(x + 1);
    }
}

static void control(term_emu_t *e, uint8_t c) {
    switch (c) {
        case '\b':
            if (e->x > 0) {
                e->x--;
            }
            e->wrap_pending = false;
            break;
        case '\t': {
            unsigned int x = (e->x + TAB_WIDTH) & ~(TAB_WIDTH - 1u);
            e->x = (uint16_t)clamp(x, 0, e->cols - 1u);
            e->wrap_pending = false;
            break;
        }
        case '\n':
        case 0x0b:
        case 0x0c:
            linefeed(e);
            break;
        case '\r':
            e->x = 0;
            e->wrap_pending = false;
            break;
        default:
            return; // BEL, SO, SI and the rest: nothing, and no cursor update
    }
    sync_cursor(e);
}

static void save_cursor(term_emu_t *e) {
    e->saved_x = e->x;
    e->saved_y = e->y;
    e->saved_attr = e->attr;
}

static void restore_cursor(term_emu_t *e) {
    move_to(e, e->saved_x, e->saved_y);
    set_attr(e, e->saved_attr);
}

static void full_reset(term_emu_t *e) {
    term_emu_reset(e);
    e->saved_x = e->saved_y = 0;
    e->saved_attr = TERM_ATTR_DEFAULT;
    fill(e, 0, 0, e->cols, e->rows);
    move_to(e, 0, 0);
}

static void esc(term_emu_t *e, const term_token_t *t) {
    if (t->inter) {
        return; // charset designations and the like
    }
    if (t->ch < 0x20) {
        control(e, t->ch); // a control inside an escape still happens
        return;
    }
    switch (t->ch) {
        case '7':
            save_cursor(e);
            return;
        case '8':
            restore_cursor(e);
            break;
        case 'D':
            linefeed(e);
            break;
        case 'M':
            reverse_index(e);
            break;
        case 'E':
            e->x = 0;
            linefeed(e);
            break;
        case 'c':
            full_reset(e);
            break;
        default:
            return;
    }
    sync_cursor(e);
}

static unsigned int sgr_color(unsigned int base, unsigned int p) {
    return p - base;
}

static void sgr(term_emu_t *e, const term_token_t *t) {
    term_attr_t a = e->attr;
    unsigned int fg = term_attr_fg(a);
    unsigned int bg = term_attr_bg(a);
    unsigned int flags = term_attr_flags(a);

    if (t->nparams == 0) {
        set_attr(e, TERM_ATTR_DEFAULT);
        return;
    }
    for (unsigned int i = 0; i < t->nparams; i++) {
        const unsigned int p = t->params[i];
        unsigned int subs = 0; // 4:3, 38:5:n, 38:2::r:g:b
        while (i + subs + 1 < t->nparams && (t->subparams & (1u << (i + subs + 1)))) {
            subs++;
        }
        if (subs > 0) {
            const unsigned int kind = t->params[i + 1];
            if (p == 4) {
                // the underline's style, 0 for none
                flags = kind ? flags | TERM_ATTR_UNDERLINE : flags & ~TERM_ATTR_UNDERLINE;
            } else if ((p == 38 || p == 48) && kind == 5 && subs == 2 && t->params[i + 2] < 16) {
                if (p == 38) {
                    fg = t->params[i + 2];
                } else {
                    bg = t->params[i + 2];
                }
            }
            i += subs;
            continue;
        }
        if (p == 0) {
            fg = bg = TERM_COLOR_DEFAULT;
            flags = 0;
        } else if (p == 1) {
            flags |= TERM_ATTR_BOLD;
        } else if (p == 4) {
            flags |= TERM_ATTR_UNDERLINE;
        } else if (p == 7) {
            flags |= TERM_ATTR_REVERSE;
        } else if (p == 22) {
            flags &= ~TERM_ATTR_BOLD;
        } else if (p == 24) {
            flags &= ~TERM_ATTR_UNDERLINE;
        } else if (p == 27) {
            flags &= ~TERM_ATTR_REVERSE;
        } else if (p >= 30 && p <= 37) {
            fg = sgr_color(30, p);
        } else if (p == 39) {
            fg = TERM_COLOR_DEFAULT;
        } else if (p >= 40 && p <= 47) {
            bg = sgr_color(40, p);
        } else if (p == 49) {
            bg = TERM_COLOR_DEFAULT;
        } else if (p >= 90 && p <= 97) {
            fg = TERM_COLOR_BRIGHT + sgr_color(90, p);
        } else if (p >= 100 && p <= 107) {
            bg = TERM_COLOR_BRIGHT + sgr_color(100, p);
        } else if (p == 38 || p == 48) {
            // 38;5;n and 48;5;n: the first 16 of the 256 colours are ours; 38;2;r;g;b is not
            if (i + 2 < t->nparams && t->params[i + 1] == 5) {
                const unsigned int n = t->params[i + 2];
                if (n < 16) {
                    if (p == 38) {
                        fg = n;
                    } else {
                        bg = n;
                    }
                }
                i += 2;
            } else if (i + 1 < t->nparams && t->params[i + 1] == 2) {
                i += 4;
            } else {
                break;
            }
        }
    }
    set_attr(e, TERM_ATTR(fg, bg, flags));
}

static void csi(term_emu_t *e, const term_token_t *t) {
    if (t->inter) {
        return;
    }
    if (t->priv) {
        if (t->priv == '?' && (t->ch == 'h' || t->ch == 'l')) {
            for (unsigned int i = 0; i < t->nparams; i++) {
                if (t->params[i] == 25) {
                    e->cursor_visible = t->ch == 'h';
                    sync_cursor(e);
                }
            }
        }
        return;
    }

    const unsigned int n = term_param(t, 0, 1);
    const unsigned int x = e->x;
    const unsigned int y = e->y;

    switch (t->ch) {
        case 'A': { // up, stopping at the top margin from inside the region
            const unsigned int lim = y >= e->top ? e->top : 0;
            move_to(e, x, y >= lim + n ? y - n : lim);
            break;
        }
        case 'B': { // down, stopping at the bottom margin from inside the region
            const unsigned int lim = y <= e->bottom ? e->bottom : e->rows - 1u;
            move_to(e, x, y + n <= lim ? y + n : lim);
            break;
        }
        case 'C':
            move_to(e, x + n, y);
            break;
        case 'D':
            move_to(e, x >= n ? x - n : 0, y);
            break;
        case 'E':
            move_to(e, 0, y + n);
            break;
        case 'F':
            move_to(e, 0, y >= n ? y - n : 0);
            break;
        case 'G':
        case '`':
            move_to(e, n - 1, y);
            break;
        case 'd':
            move_to(e, x, n - 1);
            break;
        case 'H':
        case 'f':
            move_to(e, term_param(t, 1, 1) - 1, n - 1);
            break;
        case 'J':
            switch (term_param(t, 0, 0)) {
                case 0:
                    fill(e, x, y, e->cols - x, 1);
                    fill(e, 0, y + 1, e->cols, e->rows - y - 1);
                    break;
                case 1:
                    fill(e, 0, 0, e->cols, y);
                    fill(e, 0, y, x + 1, 1);
                    break;
                case 2:
                case 3:
                    fill(e, 0, 0, e->cols, e->rows);
                    break;
            }
            return;
        case 'K':
            switch (term_param(t, 0, 0)) {
                case 0:
                    fill(e, x, y, e->cols - x, 1);
                    break;
                case 1:
                    fill(e, 0, y, x + 1, 1);
                    break;
                case 2:
                    fill(e, 0, y, e->cols, 1);
                    break;
            }
            return;
        case 'X':
            fill(e, x, y, n, 1);
            return;
        case 'L': // insert lines: the rest of the region moves down
            if (y >= e->top && y <= e->bottom) {
                scroll(e, y, e->bottom, -(int)clamp(n, 1, e->rows));
                move_to(e, 0, y);
            }
            break;
        case 'M': // delete lines: the rest of the region moves up
            if (y >= e->top && y <= e->bottom) {
                scroll(e, y, e->bottom, (int)clamp(n, 1, e->rows));
                move_to(e, 0, y);
            }
            break;
        case 'S':
            scroll(e, e->top, e->bottom, (int)clamp(n, 1, e->rows));
            return;
        case 'T':
            scroll(e, e->top, e->bottom, -(int)clamp(n, 1, e->rows));
            return;
        case 'r': {
            const unsigned int top = term_param(t, 0, 1) - 1;
            const unsigned int bottom = term_param(t, 1, e->rows) - 1;
            if (top < bottom && bottom < e->rows) {
                e->top = (uint16_t)top;
                e->bottom = (uint16_t)bottom;
            } else if (t->nparams == 0) {
                e->top = 0;
                e->bottom = (uint16_t)(e->rows - 1);
            }
            move_to(e, 0, 0);
            break;
        }
        case 's':
            save_cursor(e);
            return;
        case 'u':
            restore_cursor(e);
            break;
        case 'm':
            sgr(e, t);
            return;
        default:
            return;
    }
    sync_cursor(e);
}

void term_emu_init(term_emu_t *e, const term_emu_ops_t *ops, void *ctx, unsigned int cols,
                   unsigned int rows) {
    e->ops = ops;
    e->ctx = ctx;
    e->cols = (uint16_t)clamp(cols, 1, 0xffff);
    e->rows = (uint16_t)clamp(rows, 1, 0xffff);
    e->x = e->y = 0;
    e->saved_x = e->saved_y = 0;
    e->saved_attr = TERM_ATTR_DEFAULT;
    term_parser_init(&e->parser, TERM_PARSER_OUTPUT);
    term_emu_reset(e);
}

void term_emu_reset(term_emu_t *e) {
    term_parser_reset(&e->parser);
    e->top = 0;
    e->bottom = (uint16_t)(e->rows - 1);
    set_attr(e, TERM_ATTR_DEFAULT);
    e->wrap_pending = false;
    e->utf8_left = 0;
    e->cursor_visible = true;
    e->x = (uint16_t)clamp(e->x, 0, e->cols - 1u);
    e->y = (uint16_t)clamp(e->y, 0, e->rows - 1u);
    sync_cursor(e);
}

void term_emu_putc(term_emu_t *e, uint8_t c) {
    // the common case first: plain text outside any sequence
    if (c >= 0x20 && c < 0x7f && e->utf8_left == 0 && term_parser_idle(&e->parser)) {
        print(e, c);
        return;
    }

    term_token_t t;
    if (!term_parser_feed(&e->parser, c, &t)) {
        return;
    }
    switch (t.type) {
        case TERM_TOK_PRINT:
            if (t.ch < 0x80) {
                e->utf8_left = 0;
                print(e, t.ch);
            } else if (t.ch < 0xc0) {
                // a continuation byte: part of the character already drawn, or a stray
                if (e->utf8_left > 0) {
                    e->utf8_left--;
                } else {
                    print(e, '?');
                }
            } else {
                e->utf8_left = t.ch >= 0xf0 ? 3 : (t.ch >= 0xe0 ? 2 : 1);
                print(e, '?');
            }
            break;
        case TERM_TOK_CONTROL:
            e->utf8_left = 0;
            control(e, t.ch);
            break;
        case TERM_TOK_ESC:
            e->utf8_left = 0;
            esc(e, &t);
            break;
        case TERM_TOK_CSI:
            e->utf8_left = 0;
            csi(e, &t);
            break;
        case TERM_TOK_SS3:
            e->utf8_left = 0;
            break;
    }
}
