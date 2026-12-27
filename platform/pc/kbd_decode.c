/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <platform/pc/kbd_decode.h>

#include <stdio.h>

// modifier bits in pc_kbd.mods
#define LSHIFT (1u << 0)
#define RSHIFT (1u << 1)
#define LCTRL  (1u << 2)
#define RCTRL  (1u << 3)
#define LALT   (1u << 4)
#define RALT   (1u << 5)

#define SHIFT (LSHIFT | RSHIFT)
#define CTRL  (LCTRL | RCTRL)
#define ALT   (LALT | RALT)

// keys that make escape sequences, after the table lookup
enum {
    K_NONE = 0,
    K_UP = 0x80,
    K_DOWN,
    K_RIGHT,
    K_LEFT,
    K_HOME,
    K_END,
    K_INSERT,
    K_DELETE,
    K_PGUP,
    K_PGDN,
    K_F1, // through K_F12
    K_F12 = K_F1 + 11,
};

// clang-format off
static const uint8_t plain[0x59] = {
// 0      1      2      3      4      5      6      7      8      9      A      B      C      D      E      F
   0,     0x1b,  '1',   '2',   '3',   '4',   '5',   '6',   '7',   '8',   '9',   '0',   '-',   '=',   '\b',  '\t',  // 0
   'q',   'w',   'e',   'r',   't',   'y',   'u',   'i',   'o',   'p',   '[',   ']',   '\n',  0,     'a',   's',   // 1
   'd',   'f',   'g',   'h',   'j',   'k',   'l',   ';',   '\'',  '`',   0,     '\\',  'z',   'x',   'c',   'v',   // 2
   'b',   'n',   'm',   ',',   '.',   '/',   0,     '*',   0,     ' ',   0,     K_F1,  K_F1+1,K_F1+2,K_F1+3,K_F1+4,// 3
   K_F1+5,K_F1+6,K_F1+7,K_F1+8,K_F1+9,0,     0,     K_HOME,K_UP,  K_PGUP,'-',   K_LEFT,0,     K_RIGHT,'+',  K_END, // 4
   K_DOWN,K_PGDN,K_INSERT,K_DELETE,0,  0,     0,     K_F1+10,K_F12,                                              // 5
};

static const uint8_t shifted[0x3a] = {
// 0      1      2      3      4      5      6      7      8      9      A      B      C      D      E      F
   0,     0x1b,  '!',   '@',   '#',   '$',   '%',   '^',   '&',   '*',   '(',   ')',   '_',   '+',   '\b',  '\t',  // 0
   'Q',   'W',   'E',   'R',   'T',   'Y',   'U',   'I',   'O',   'P',   '{',   '}',   '\n',  0,     'A',   'S',   // 1
   'D',   'F',   'G',   'H',   'J',   'K',   'L',   ':',   '"',   '~',   0,     '|',   'Z',   'X',   'C',   'V',   // 2
   'B',   'N',   'M',   '<',   '>',   '?',   0,     '*',   0,     ' ',                                              // 3
};
// clang-format on

// the key an E0 prefixed scancode is, or K_NONE
static uint8_t extended(uint8_t code) {
    switch (code) {
        case 0x1c: // keypad Enter
            return '\n';
        case 0x35: // keypad /
            return '/';
        case 0x47:
            return K_HOME;
        case 0x48:
            return K_UP;
        case 0x49:
            return K_PGUP;
        case 0x4b:
            return K_LEFT;
        case 0x4d:
            return K_RIGHT;
        case 0x4f:
            return K_END;
        case 0x50:
            return K_DOWN;
        case 0x51:
            return K_PGDN;
        case 0x52:
            return K_INSERT;
        case 0x53:
            return K_DELETE;
    }
    // 0x2a and 0x36 (the shifts some keyboards fake around the gray keys), 0x37 (Print
    // Screen), 0x5b-0x5d (Windows and menu keys)
    return K_NONE;
}

static bool is_letter(uint8_t c) {
    return c >= 'a' && c <= 'z';
}

// xterm's modifier parameter: 1 + shift + 2 alt + 4 ctrl
static unsigned int xterm_mod(uint8_t mods) {
    return 1 + ((mods & SHIFT) ? 1 : 0) + ((mods & ALT) ? 2 : 0) + ((mods & CTRL) ? 4 : 0);
}

static size_t sequence(uint8_t key, uint8_t mods, char *out) {
    const unsigned int m = xterm_mod(mods);
    char final = 0;
    unsigned int number = 0;

    switch (key) {
        case K_UP:
            final = 'A';
            break;
        case K_DOWN:
            final = 'B';
            break;
        case K_RIGHT:
            final = 'C';
            break;
        case K_LEFT:
            final = 'D';
            break;
        case K_HOME:
            final = 'H';
            break;
        case K_END:
            final = 'F';
            break;
        case K_INSERT:
            number = 2;
            break;
        case K_DELETE:
            number = 3;
            break;
        case K_PGUP:
            number = 5;
            break;
        case K_PGDN:
            number = 6;
            break;
        default: {
            // F1-F4 are SS3 P-S, F5-F12 are CSI 15 ~ ... CSI 24 ~
            static const uint8_t fn[12] = { 0, 0, 0, 0, 15, 17, 18, 19, 20, 21, 23, 24 };
            const unsigned int f = key - K_F1;
            if (f < 4) {
                if (m == 1) {
                    return (size_t)snprintf(out, PC_KBD_MAX_SEQ, "\x1bO%c", 'P' + f);
                }
                return (size_t)snprintf(out, PC_KBD_MAX_SEQ, "\x1b[1;%u%c", m, 'P' + f);
            }
            number = fn[f];
            break;
        }
    }

    if (final) {
        if (m == 1) {
            return (size_t)snprintf(out, PC_KBD_MAX_SEQ, "\x1b[%c", final);
        }
        return (size_t)snprintf(out, PC_KBD_MAX_SEQ, "\x1b[1;%u%c", m, final);
    }
    if (m == 1) {
        return (size_t)snprintf(out, PC_KBD_MAX_SEQ, "\x1b[%u~", number);
    }
    return (size_t)snprintf(out, PC_KBD_MAX_SEQ, "\x1b[%u;%u~", number, m);
}

size_t pc_kbd_decode(struct pc_kbd *k, uint8_t scancode, char out[PC_KBD_MAX_SEQ]) {
    if (k->skip > 0) {
        k->skip--;
        return 0;
    }
    if (scancode == 0xe0) {
        k->prefix = 0xe0;
        return 0;
    }
    if (scancode == 0xe1) {
        // Pause: E1 1D 45 E1 9D C5, two bytes after each E1
        k->skip = 2;
        return 0;
    }

    const bool ext = k->prefix == 0xe0;
    k->prefix = 0;
    const bool release = scancode & 0x80;
    const uint8_t code = scancode & 0x7f;

    // modifiers
    uint8_t bit = 0;
    switch (code) {
        case 0x2a:
            bit = ext ? 0 : LSHIFT;
            break;
        case 0x36:
            bit = ext ? 0 : RSHIFT;
            break;
        case 0x1d:
            bit = ext ? RCTRL : LCTRL;
            break;
        case 0x38:
            bit = ext ? RALT : LALT;
            break;
        case 0x3a:
            if (!release) {
                k->caps = !k->caps;
            }
            return 0;
    }
    if (bit) {
        if (release) {
            k->mods &= (uint8_t)~bit;
        } else {
            k->mods |= bit;
        }
        return 0;
    }
    if (release || (ext && (code == 0x2a || code == 0x36))) {
        return 0;
    }

    uint8_t key;
    if (ext) {
        key = extended(code);
    } else if (code < sizeof(plain)) {
        key = plain[code];
        if (key && key < 0x80 && (k->mods & SHIFT) && code < sizeof(shifted)) {
            key = shifted[code];
        }
        if (k->caps && is_letter(key | 0x20) && (key | 0x20) == plain[code]) {
            key ^= 0x20; // Caps Lock flips the case of letters only
        }
    } else {
        key = K_NONE;
    }
    if (key == K_NONE) {
        return 0;
    }
    if (key >= 0x80) {
        return sequence(key, k->mods, out);
    }

    size_t n = 0;
    if (k->mods & ALT) {
        out[n++] = 0x1b;
    }
    if (key == '\t' && (k->mods & SHIFT) && !(k->mods & (CTRL | ALT))) {
        return (size_t)snprintf(out, PC_KBD_MAX_SEQ, "\x1b[Z");
    }
    if (k->mods & CTRL) {
        // Ctrl-letter and the punctuation that has a control code; Ctrl-Space and Ctrl-2 are NUL
        const uint8_t lower = (uint8_t)(key | 0x20);
        if (is_letter(lower)) {
            key = lower & 0x1f;
        } else if (key == '[' || key == '\\' || key == ']' || key == '^' || key == '_' ||
                   key == '@') {
            key &= 0x1f;
        } else if (key == ' ' || key == '2') {
            key = 0;
        } else if (key == '6') {
            key = 0x1e;
        } else if (key == '-' || key == '/') {
            key = 0x1f;
        }
    }
    out[n++] = (char)key;
    return n;
}
