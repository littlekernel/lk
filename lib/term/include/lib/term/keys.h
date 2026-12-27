/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lib/term/parser.h>
#include <lk/compiler.h>
#include <stdbool.h>
#include <stdint.h>

/*
 * Key decoder: bytes from a terminal to key events. Understands what xterm, VTE, PuTTY,
 * tmux/screen and the pc console send: CSI and SS3 cursor keys with xterm modifier
 * parameters, the VT220 "n ~" editing and function keys, Alt as an ESC prefix, Ctrl-letter
 * as a C0 control. Also delivers a cursor position report while one is awaited, which is how
 * a program asks a serial terminal for its size (see lib/term/out.h).
 *
 * Usage:
 *
 *   term_keys_t keys;
 *   term_keys_init(&keys);
 *
 *   term_key_t k;
 *   if (term_keys_feed(&keys, byte, &k)) {
 *       if (k.code == TERM_KEY_CHAR && k.mods == 0) {
 *           ... insert k.ch (UTF-8 arrives one byte at a time) ...
 *       } else if (k.code == TERM_KEY_CHAR && k.mods == TERM_MOD_CTRL && k.ch == 'a') {
 *           ... Ctrl-A ...
 *       } else if (k.code == TERM_KEY_PGUP) {
 *           ...
 *       }
 *   }
 *
 *   // a lone Escape key is only known once input pauses, ~50ms is plenty
 *   if (term_keys_pending(&keys) && no input for a while && term_keys_timeout(&keys, &k)) {
 *       ... k.code == TERM_KEY_ESCAPE ...
 *   }
 */

__BEGIN_CDECLS

enum term_key_code {
    TERM_KEY_NONE = 0,
    TERM_KEY_CHAR, // a printable byte in ch, or a letter/punctuation with Ctrl or Alt
    TERM_KEY_ENTER,
    TERM_KEY_TAB,
    TERM_KEY_BACKSPACE,
    TERM_KEY_ESCAPE,
    TERM_KEY_UP,
    TERM_KEY_DOWN,
    TERM_KEY_RIGHT,
    TERM_KEY_LEFT,
    TERM_KEY_HOME,
    TERM_KEY_END,
    TERM_KEY_INSERT,
    TERM_KEY_DELETE,
    TERM_KEY_PGUP,
    TERM_KEY_PGDN,
    TERM_KEY_F1, // F1 + n - 1 for Fn, up to F12
    TERM_KEY_F12 = TERM_KEY_F1 + 11,
    TERM_KEY_CPR, // cursor position report: row and col, 1 based
};

#define TERM_MOD_SHIFT (1u << 0)
#define TERM_MOD_ALT   (1u << 1)
#define TERM_MOD_CTRL  (1u << 2)

typedef struct term_key {
    uint8_t code; // enum term_key_code
    uint8_t mods; // TERM_MOD_*
    uint8_t ch;   // TERM_KEY_CHAR: the byte; for Ctrl-letter the lower case letter
    uint16_t row; // TERM_KEY_CPR only
    uint16_t col;
} term_key_t;

typedef struct term_keys {
    term_parser_t parser;
    bool cpr_awaited;
} term_keys_t;

void term_keys_init(term_keys_t *k);

// Feed one byte. Returns true and fills *key when a key completes.
bool term_keys_feed(term_keys_t *k, uint8_t c, term_key_t *key);

// True while a sequence is open, so the caller should come back after a pause.
bool term_keys_pending(const term_keys_t *k);

// Input has paused: resolves a lone ESC to TERM_KEY_ESCAPE, drops any other partial sequence.
bool term_keys_timeout(term_keys_t *k, term_key_t *key);

// The next cursor position report is to be delivered as TERM_KEY_CPR. A report arriving
// without this is dropped (a late reply), except for the forms modified F3 shares with it.
void term_keys_await_cpr(term_keys_t *k);

// Whether a report is still awaited.
static inline bool term_keys_cpr_awaited(const term_keys_t *k) {
    return k->cpr_awaited;
}

// Stop waiting, e.g. after a timeout.
static inline void term_keys_cancel_cpr(term_keys_t *k) {
    k->cpr_awaited = false;
}

// A short name for the key's code ("up", "f5", "char", ...), for diagnostics.
const char *term_key_name(unsigned int code);

__END_CDECLS
