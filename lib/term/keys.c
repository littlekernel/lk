/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/term/keys.h>

#include <lk/compiler.h>
#include <string.h>

static bool set(term_key_t *key, unsigned int code, unsigned int mods, uint8_t ch) {
    memset(key, 0, sizeof(*key));
    key->code = (uint8_t)code;
    key->mods = (uint8_t)mods;
    key->ch = ch;
    return true;
}

// xterm encodes modifiers as a parameter of 1 + (shift | alt << 1 | ctrl << 2 | meta << 3)
static unsigned int xterm_mods(unsigned int param) {
    if (param < 2) {
        return 0;
    }
    unsigned int m = param - 1;
    unsigned int mods = m & (TERM_MOD_SHIFT | TERM_MOD_ALT | TERM_MOD_CTRL);
    if (m & 8) {
        mods |= TERM_MOD_ALT; // meta
    }
    return mods;
}

// a C0 control or DEL as a key, with extra modifiers (Alt when it followed an ESC)
static bool control_key(uint8_t c, unsigned int mods, term_key_t *key) {
    switch (c) {
        case '\r':
        case '\n':
            return set(key, TERM_KEY_ENTER, mods, 0);
        case '\t':
            return set(key, TERM_KEY_TAB, mods, 0);
        case '\b':
        case 0x7f:
            return set(key, TERM_KEY_BACKSPACE, mods, 0);
        case 0:
            return set(key, TERM_KEY_CHAR, mods | TERM_MOD_CTRL, ' ');
    }
    if (c <= 0x1a) {
        return set(key, TERM_KEY_CHAR, mods | TERM_MOD_CTRL, (uint8_t)('a' + c - 1));
    }
    // 0x1c-0x1f: Ctrl-\ Ctrl-] Ctrl-^ Ctrl-_
    return set(key, TERM_KEY_CHAR, mods | TERM_MOD_CTRL, (uint8_t)(c + 0x40));
}

// the final letter of a CSI or SS3 cursor or function key
static unsigned int letter_key(uint8_t ch) {
    switch (ch) {
        case 'A':
            return TERM_KEY_UP;
        case 'B':
            return TERM_KEY_DOWN;
        case 'C':
            return TERM_KEY_RIGHT;
        case 'D':
            return TERM_KEY_LEFT;
        case 'H':
            return TERM_KEY_HOME;
        case 'F':
            return TERM_KEY_END;
        case 'P':
        case 'Q':
        case 'R':
        case 'S':
            return TERM_KEY_F1 + (ch - 'P');
    }
    return TERM_KEY_NONE;
}

// the number of a VT220 style "CSI n ~" key
static unsigned int tilde_key(unsigned int n) {
    switch (n) {
        case 1:
        case 7:
            return TERM_KEY_HOME;
        case 2:
            return TERM_KEY_INSERT;
        case 3:
            return TERM_KEY_DELETE;
        case 4:
        case 8:
            return TERM_KEY_END;
        case 5:
            return TERM_KEY_PGUP;
        case 6:
            return TERM_KEY_PGDN;
    }
    // F1-F5 are 11-15, F6-F10 are 17-21, F11 and F12 are 23 and 24
    if (n >= 11 && n <= 15) {
        return TERM_KEY_F1 + (n - 11);
    }
    if (n >= 17 && n <= 21) {
        return TERM_KEY_F1 + 5 + (n - 17);
    }
    if (n == 23 || n == 24) {
        return TERM_KEY_F1 + 10 + (n - 23);
    }
    return TERM_KEY_NONE;
}

static bool csi_key(term_keys_t *k, const term_token_t *t, term_key_t *key) {
    if (t->priv || t->inter) {
        return false;
    }

    if (t->ch == 'R') {
        // CSI row ; col R is a cursor position report, and also modified F3 (CSI 1 ; m R)
        if (k->cpr_awaited && t->nparams == 2) {
            k->cpr_awaited = false;
            set(key, TERM_KEY_CPR, 0, 0);
            key->row = t->params[0];
            key->col = t->params[1];
            return true;
        }
        if (!(t->nparams == 2 && t->params[0] == 1 && t->params[1] >= 2 && t->params[1] <= 16)) {
            return false; // a report nobody is waiting for
        }
    }

    if (t->ch == 'Z') {
        return set(key, TERM_KEY_TAB, TERM_MOD_SHIFT, 0);
    }

    unsigned int code;
    if (t->ch == '~') {
        code = tilde_key(term_param(t, 0, 0));
    } else {
        code = letter_key(t->ch);
    }
    if (code == TERM_KEY_NONE) {
        return false;
    }
    return set(key, code, xterm_mods(term_param(t, 1, 1)), 0);
}

static bool ss3_key(const term_token_t *t, term_key_t *key) {
    unsigned int mods = xterm_mods(term_param(t, 0, 1));
    unsigned int code = letter_key(t->ch);
    if (code != TERM_KEY_NONE) {
        return set(key, code, mods, 0);
    }
    // keypad in application mode
    if (t->ch == 'M') {
        return set(key, TERM_KEY_ENTER, mods, 0);
    }
    static const char keypad[] = "*+,-./0123456789"; // SS3 j through SS3 y
    if (t->ch >= 'j' && t->ch <= 'y') {
        return set(key, TERM_KEY_CHAR, mods, (uint8_t)keypad[t->ch - 'j']);
    }
    if (t->ch == 'X') {
        return set(key, TERM_KEY_CHAR, mods, '=');
    }
    return false;
}

void term_keys_init(term_keys_t *k) {
    term_parser_init(&k->parser, 0);
    k->cpr_awaited = false;
}

bool term_keys_feed(term_keys_t *k, uint8_t c, term_key_t *key) {
    term_token_t t;
    if (!term_parser_feed(&k->parser, c, &t)) {
        return false;
    }

    switch (t.type) {
        case TERM_TOK_PRINT:
            return set(key, TERM_KEY_CHAR, 0, t.ch);
        case TERM_TOK_CONTROL:
            return control_key(t.ch, 0, key);
        case TERM_TOK_ESC:
            if (t.ch == 0) {
                return set(key, TERM_KEY_ESCAPE, 0, 0);
            }
            if (t.inter) {
                return false;
            }
            if (t.ch < 0x20 || t.ch == 0x7f) {
                return control_key(t.ch, TERM_MOD_ALT, key);
            }
            return set(key, TERM_KEY_CHAR, TERM_MOD_ALT, t.ch);
        case TERM_TOK_CSI:
            return csi_key(k, &t, key);
        case TERM_TOK_SS3:
            return ss3_key(&t, key);
    }
    return false;
}

bool term_keys_pending(const term_keys_t *k) {
    return !term_parser_idle(&k->parser);
}

bool term_keys_timeout(term_keys_t *k, term_key_t *key) {
    term_token_t t;
    if (!term_parser_timeout(&k->parser, &t)) {
        return false;
    }
    return set(key, TERM_KEY_ESCAPE, 0, 0);
}

void term_keys_await_cpr(term_keys_t *k) {
    k->cpr_awaited = true;
}

const char *term_key_name(unsigned int code) {
    static const char *const names[] = {
        [TERM_KEY_NONE] = "none",
        [TERM_KEY_CHAR] = "char",
        [TERM_KEY_ENTER] = "enter",
        [TERM_KEY_TAB] = "tab",
        [TERM_KEY_BACKSPACE] = "backspace",
        [TERM_KEY_ESCAPE] = "escape",
        [TERM_KEY_UP] = "up",
        [TERM_KEY_DOWN] = "down",
        [TERM_KEY_RIGHT] = "right",
        [TERM_KEY_LEFT] = "left",
        [TERM_KEY_HOME] = "home",
        [TERM_KEY_END] = "end",
        [TERM_KEY_INSERT] = "insert",
        [TERM_KEY_DELETE] = "delete",
        [TERM_KEY_PGUP] = "pgup",
        [TERM_KEY_PGDN] = "pgdn",
        [TERM_KEY_F1] = "f1",
        [TERM_KEY_F1 + 1] = "f2",
        [TERM_KEY_F1 + 2] = "f3",
        [TERM_KEY_F1 + 3] = "f4",
        [TERM_KEY_F1 + 4] = "f5",
        [TERM_KEY_F1 + 5] = "f6",
        [TERM_KEY_F1 + 6] = "f7",
        [TERM_KEY_F1 + 7] = "f8",
        [TERM_KEY_F1 + 8] = "f9",
        [TERM_KEY_F1 + 9] = "f10",
        [TERM_KEY_F1 + 10] = "f11",
        [TERM_KEY_F12] = "f12",
        [TERM_KEY_CPR] = "cpr",
    };
    if (code >= countof(names) || !names[code]) {
        return "?";
    }
    return names[code];
}
