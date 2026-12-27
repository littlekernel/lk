/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * Byte stream to token parser for VT100/ECMA-48 escape sequences, shared by the input side
 * (keys arriving from a terminal) and the output side (a terminal emulator drawing what is
 * printed to it). No allocation, no locks; the state is a small caller-owned struct.
 *
 * Usage:
 *
 *   term_parser_t p;
 *   term_parser_init(&p, 0);               // input; TERM_PARSER_OUTPUT for an emulator
 *
 *   term_token_t tok;
 *   for (each byte c) {
 *       if (term_parser_feed(&p, c, &tok)) {
 *           switch (tok.type) {
 *               case TERM_TOK_PRINT:   ... tok.ch ...
 *               case TERM_TOK_CONTROL: ... tok.ch ...
 *               case TERM_TOK_CSI:     ... tok.ch is the final byte, tok.params[0..nparams) ...
 *               ...
 *           }
 *       }
 *   }
 *
 *   // input only: a lone ESC is told apart from the start of a sequence by time
 *   if (no byte for a while && term_parser_timeout(&p, &tok)) {
 *       ... tok is TERM_TOK_ESC with ch == 0, the Escape key ...
 *   }
 *
 * Bytes 0x80 and up are always TERM_TOK_PRINT: 0x9b is not taken as a one byte CSI, so UTF-8
 * passes through unharmed.
 */

__BEGIN_CDECLS

enum term_token_type {
    TERM_TOK_PRINT,   // a printable byte (0x20-0x7e or 0x80-0xff) in ch
    TERM_TOK_CONTROL, // a C0 control or DEL in ch, ESC excepted
    TERM_TOK_ESC,     // ESC followed by ch, after intermediate inter if any; ch 0 is a lone ESC
    TERM_TOK_CSI,     // ESC [ priv params inter ch
    TERM_TOK_SS3,     // ESC O params ch
};

#define TERM_MAX_PARAMS 8

typedef struct term_token {
    uint8_t type;  // enum term_token_type
    uint8_t ch;    // the byte, or the final byte of a sequence
    uint8_t priv;  // CSI private marker ('<', '=', '>', '?') or 0
    uint8_t inter; // the last intermediate byte (0x20-0x2f) or 0
    uint8_t nparams;
    uint8_t subparams; // bit i set: params[i] followed a ':', so it belongs to the one before it
    // empty or omitted parameters are 0; values saturate at 65535
    uint16_t params[TERM_MAX_PARAMS];
} term_token_t;

// recognize DCS, OSC, SOS, PM and APC strings and skip them up to BEL, ST or the end of the
// line. Only for the output side: on input ESC P, ESC ] and the rest are Alt-P, Alt-], ...
#define TERM_PARSER_OUTPUT (1u << 0)

typedef struct term_parser {
    uint8_t state;
    uint8_t flags;
    uint8_t param_seen; // a digit or separator arrived, so nparams counts from 1
    uint8_t overflow;   // more parameters than TERM_MAX_PARAMS
    term_token_t tok;   // the sequence being assembled
} term_parser_t;

void term_parser_init(term_parser_t *p, unsigned int flags);

// Drop any partial sequence.
void term_parser_reset(term_parser_t *p);

// Feed one byte. Returns true and fills *tok when it completes a token.
bool term_parser_feed(term_parser_t *p, uint8_t c, term_token_t *tok);

// True when no sequence is open.
bool term_parser_idle(const term_parser_t *p);

// Input has paused. A lone pending ESC becomes a TERM_TOK_ESC with ch 0 (returns true); any
// other partial sequence is dropped.
bool term_parser_timeout(term_parser_t *p, term_token_t *tok);

// The value of parameter i, or def when it is absent or 0, which is how most CSI sequences
// treat their parameters.
static inline unsigned int term_param(const term_token_t *tok, unsigned int i, unsigned int def) {
    if (i >= tok->nparams || tok->params[i] == 0) {
        return def;
    }
    return tok->params[i];
}

__END_CDECLS
