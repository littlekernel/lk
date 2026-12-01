/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/term/parser.h>

#include <string.h>

/*
 * A subset of the DEC/ECMA-48 parser state machine (vt100.net/emu/dec_ansi_parser): no C1
 * controls, since 0x80-0x9f are UTF-8 continuation bytes, and strings are only recognized for
 * output. C0 controls inside a sequence are passed through without ending it, as a terminal
 * executes them; CAN and SUB cancel it, and ESC starts a new one.
 */

enum {
    ST_GROUND,
    ST_ESC,
    ST_ESC_INTER,
    ST_CSI,
    ST_CSI_IGNORE,
    ST_SS3,
    ST_STRING,
    ST_STRING_ESC,
};

STATIC_ASSERT(TERM_MAX_PARAMS <= 8); // bits in term_token_t.subparams

#define CAN 0x18
#define SUB 0x1a
#define ESC 0x1b
#define DEL 0x7f
#define BEL 0x07

static void begin(term_parser_t *p, uint8_t state) {
    p->state = state;
    p->param_seen = 0;
    p->overflow = 0;
    memset(&p->tok, 0, sizeof(p->tok));
}

static bool emit(term_parser_t *p, uint8_t type, uint8_t ch, term_token_t *tok) {
    p->tok.type = type;
    p->tok.ch = ch;
    p->tok.nparams = p->param_seen ? p->tok.nparams + 1 : 0;
    *tok = p->tok;
    begin(p, ST_GROUND);
    return true;
}

// a byte outside any sequence, or a control passed through from inside one
static bool simple(uint8_t type, uint8_t ch, term_token_t *tok) {
    memset(tok, 0, sizeof(*tok));
    tok->type = type;
    tok->ch = ch;
    return true;
}

static bool is_c0(uint8_t c) {
    return c < 0x20;
}

static void param_byte(term_parser_t *p, uint8_t c) {
    p->param_seen = 1;
    if (p->overflow) {
        return;
    }
    // tok.nparams holds the index of the parameter being assembled until emit()
    uint8_t i = p->tok.nparams;
    if (c == ';' || c == ':') {
        if (i + 1 < TERM_MAX_PARAMS) {
            p->tok.nparams = i + 1;
            if (c == ':') {
                p->tok.subparams |= (uint8_t)(1u << (i + 1));
            }
        } else {
            p->overflow = 1;
        }
        return;
    }
    uint32_t v = p->tok.params[i] * 10u + (c - '0');
    p->tok.params[i] = v > 0xffff ? 0xffff : (uint16_t)v;
}

void term_parser_init(term_parser_t *p, unsigned int flags) {
    begin(p, ST_GROUND);
    p->flags = (uint8_t)flags;
}

void term_parser_reset(term_parser_t *p) {
    begin(p, ST_GROUND);
}

bool term_parser_idle(const term_parser_t *p) {
    return p->state == ST_GROUND;
}

bool term_parser_timeout(term_parser_t *p, term_token_t *tok) {
    if (p->state == ST_ESC) {
        return emit(p, TERM_TOK_ESC, 0, tok);
    }
    if (p->state != ST_STRING && p->state != ST_STRING_ESC) {
        begin(p, ST_GROUND);
    }
    return false;
}

static bool esc_byte(term_parser_t *p, uint8_t c, term_token_t *tok) {
    if (is_c0(c) || c == DEL) {
        // ESC followed by a control: Alt-Backspace, Alt-Ctrl-x
        return emit(p, TERM_TOK_ESC, c, tok);
    }
    if (c >= 0x80) {
        begin(p, ST_GROUND);
        return simple(TERM_TOK_PRINT, c, tok);
    }
    if (c == '[') {
        begin(p, ST_CSI);
        return false;
    }
    if (c == 'O') {
        begin(p, ST_SS3);
        return false;
    }
    if ((p->flags & TERM_PARSER_OUTPUT) &&
        (c == 'P' || c == ']' || c == 'X' || c == '^' || c == '_')) {
        begin(p, ST_STRING);
        return false;
    }
    if (c < 0x30) {
        p->tok.inter = c;
        p->state = ST_ESC_INTER;
        return false;
    }
    return emit(p, TERM_TOK_ESC, c, tok);
}

bool term_parser_feed(term_parser_t *p, uint8_t c, term_token_t *tok) {
    if (c == ESC) {
        if (p->state == ST_STRING) {
            p->state = ST_STRING_ESC;
            return false;
        }
        if (p->state == ST_ESC) {
            // ESC ESC: the first was a lone Escape, the second starts over
            emit(p, TERM_TOK_ESC, 0, tok);
            begin(p, ST_ESC);
            return true;
        }
        begin(p, ST_ESC);
        return false;
    }

    if (c == CAN || c == SUB) {
        if (p->state != ST_GROUND) {
            begin(p, ST_GROUND);
            return false;
        }
        return simple(TERM_TOK_CONTROL, c, tok);
    }

    switch (p->state) {
        case ST_GROUND:
            if (is_c0(c) || c == DEL) {
                return simple(TERM_TOK_CONTROL, c, tok);
            }
            return simple(TERM_TOK_PRINT, c, tok);

        case ST_ESC:
            return esc_byte(p, c, tok);

        case ST_ESC_INTER:
            if (is_c0(c)) {
                return simple(TERM_TOK_CONTROL, c, tok);
            }
            if (c < 0x30) {
                p->tok.inter = c;
                return false;
            }
            if (c < DEL) {
                return emit(p, TERM_TOK_ESC, c, tok);
            }
            begin(p, ST_GROUND);
            return false;

        case ST_CSI:
            if (is_c0(c)) {
                return simple(TERM_TOK_CONTROL, c, tok);
            }
            if ((c >= '0' && c <= '9') || c == ';' || c == ':') {
                if (p->tok.inter) {
                    // parameters after an intermediate byte are malformed
                    p->state = ST_CSI_IGNORE;
                    return false;
                }
                param_byte(p, c);
                return false;
            }
            if (c >= '<' && c <= '?') {
                if (p->param_seen || p->tok.priv || p->tok.inter) {
                    p->state = ST_CSI_IGNORE;
                } else {
                    p->tok.priv = c;
                }
                return false;
            }
            if (c < 0x30) {
                p->tok.inter = c;
                return false;
            }
            if (c < DEL) {
                return emit(p, TERM_TOK_CSI, c, tok);
            }
            if (c > DEL) {
                begin(p, ST_GROUND);
            }
            return false;

        case ST_CSI_IGNORE:
            if (is_c0(c)) {
                return simple(TERM_TOK_CONTROL, c, tok);
            }
            if (c >= 0x40 && c < DEL) {
                begin(p, ST_GROUND);
            }
            return false;

        case ST_SS3:
            if (is_c0(c)) {
                return simple(TERM_TOK_CONTROL, c, tok);
            }
            if ((c >= '0' && c <= '9') || c == ';') {
                // some terminals put modifiers here: ESC O 5 P
                param_byte(p, c);
                return false;
            }
            if (c >= 0x40 && c < DEL) {
                return emit(p, TERM_TOK_SS3, c, tok);
            }
            begin(p, ST_GROUND);
            return false;

        case ST_STRING:
            if (c == BEL) {
                begin(p, ST_GROUND);
            } else if (c == '\r' || c == '\n') {
                // no string worth skipping spans lines, but one left open by a stray ESC in
                // front of ordinary text would swallow everything printed after it
                begin(p, ST_GROUND);
                return simple(TERM_TOK_CONTROL, c, tok);
            }
            return false;

        case ST_STRING_ESC:
            if (c == '\\') {
                begin(p, ST_GROUND);
                return false;
            }
            // ESC inside a string ends it and begins a sequence of its own
            begin(p, ST_ESC);
            return esc_byte(p, c, tok);
    }

    begin(p, ST_GROUND);
    return false;
}
