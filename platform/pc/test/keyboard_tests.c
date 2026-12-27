/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// PS/2 scancode (set 1) decoding to what a VT terminal sends for the same keys.

#include <lib/unittest.h>
#include <lk/compiler.h>
#include <platform/pc/kbd_decode.h>
#include <stdio.h>
#include <string.h>

struct kbd_case {
    const char *name;
    uint8_t scancodes[12];
    size_t nscancodes;
    const char *out; // may contain a NUL, hence out_len
    size_t out_len;
};

#define CASE(name, out, ...)                                                                       \
    { name, { __VA_ARGS__ }, sizeof((uint8_t[]){ __VA_ARGS__ }), out, sizeof(out) - 1 }

static const struct kbd_case cases[] = {
    CASE("a", "a", 0x1e, 0x9e),
    CASE("shift a", "A", 0x2a, 0x1e, 0x9e, 0xaa),
    CASE("right shift 1", "!", 0x36, 0x02, 0x82, 0xb6),
    CASE("enter, backspace, tab", "\n\b\t", 0x1c, 0x9c, 0x0e, 0x8e, 0x0f, 0x8f),
    CASE("escape", "\x1b", 0x01, 0x81),
    CASE("ctrl c", "\x03", 0x1d, 0x2e, 0xae, 0x9d),
    CASE("right ctrl c", "\x03", 0xe0, 0x1d, 0x2e, 0xae, 0xe0, 0x9d),
    CASE("ctrl [", "\x1b", 0x1d, 0x1a, 0x9a, 0x9d),
    CASE("ctrl space", "\0", 0x1d, 0x39, 0xb9, 0x9d),
    CASE("alt x", "\x1bx", 0x38, 0x2d, 0xad, 0xb8),
    CASE("altgr x", "\x1bx", 0xe0, 0x38, 0x2d, 0xad, 0xe0, 0xb8),
    CASE("alt backspace", "\x1b\b", 0x38, 0x0e, 0x8e, 0xb8),
    CASE("shift tab", "\x1b[Z", 0x2a, 0x0f, 0x8f, 0xaa),
    CASE("up", "\x1b[A", 0xe0, 0x48, 0xe0, 0xc8),
    CASE("down left right", "\x1b[B\x1b[D\x1b[C", 0xe0, 0x50, 0xe0, 0x4b, 0xe0, 0x4d),
    CASE("ctrl right", "\x1b[1;5C", 0x1d, 0xe0, 0x4d, 0xe0, 0xcd, 0x9d),
    CASE("shift alt up", "\x1b[1;4A", 0x2a, 0x38, 0xe0, 0x48, 0xb8, 0xaa),
    CASE("keypad up, no prefix", "\x1b[A", 0x48, 0xc8),
    CASE("home end", "\x1b[H\x1b[F", 0xe0, 0x47, 0xe0, 0x4f),
    CASE("insert delete", "\x1b[2~\x1b[3~", 0xe0, 0x52, 0xe0, 0x53),
    CASE("shift delete", "\x1b[3;2~", 0x2a, 0xe0, 0x53, 0xaa),
    CASE("pgup pgdn", "\x1b[5~\x1b[6~", 0xe0, 0x49, 0xe0, 0x51),
    CASE("f1 f4", "\x1bOP\x1bOS", 0x3b, 0x3e),
    CASE("ctrl f1", "\x1b[1;5P", 0x1d, 0x3b, 0x9d),
    CASE("f5 f10 f11 f12", "\x1b[15~\x1b[21~\x1b[23~\x1b[24~", 0x3f, 0x44, 0x57, 0x58),
    CASE("shift f10", "\x1b[21;2~", 0x2a, 0x44, 0xaa),
    CASE("keypad enter and /", "\n/", 0xe0, 0x1c, 0xe0, 0x35),
    CASE("keypad - + *", "-+*", 0x4a, 0x4e, 0x37),
    // the shift some keyboards fake around the gray keys does not shift them
    CASE("fake shift", "\x1b[Aa", 0xe0, 0x2a, 0xe0, 0x48, 0xe0, 0xc8, 0xe0, 0xaa, 0x1e),
    CASE("print screen", "", 0xe0, 0x2a, 0xe0, 0x37, 0xe0, 0xb7, 0xe0, 0xaa),
    CASE("pause then a", "a", 0xe1, 0x1d, 0x45, 0xe1, 0x9d, 0xc5, 0x1e),
    CASE("windows key", "", 0xe0, 0x5b, 0xe0, 0xdb),
    CASE("releases make nothing", "", 0x9e, 0xc8, 0x81),
};

// feed scancodes into a fresh decoder, collect everything it emits
static size_t run(const struct kbd_case *c, char *out, size_t cap) {
    struct pc_kbd k = {};
    size_t n = 0;
    for (size_t i = 0; i < c->nscancodes; i++) {
        char seq[PC_KBD_MAX_SEQ];
        size_t len = pc_kbd_decode(&k, c->scancodes[i], seq);
        for (size_t j = 0; j < len && n < cap; j++) {
            out[n++] = seq[j];
        }
    }
    return n;
}

static bool decode_table(void) {
    BEGIN_TEST;

    for (size_t i = 0; i < countof(cases); i++) {
        char out[32];
        size_t n = run(&cases[i], out, sizeof(out));
        bool ok = n == cases[i].out_len && memcmp(out, cases[i].out, n) == 0;
        if (!ok) {
            unittest_printf("%s: got", cases[i].name);
            for (size_t j = 0; j < n; j++) {
                unittest_printf(" %02x", (uint8_t)out[j]);
            }
            unittest_printf("\n");
        }
        EXPECT_TRUE(ok, cases[i].name);
    }

    END_TEST;
}

static bool caps_lock(void) {
    BEGIN_TEST;
    struct pc_kbd k = {};
    char seq[PC_KBD_MAX_SEQ];

    EXPECT_EQ(0u, pc_kbd_decode(&k, 0x3a, seq), "press");
    EXPECT_EQ(0u, pc_kbd_decode(&k, 0xba, seq), "release");
    ASSERT_EQ(1u, pc_kbd_decode(&k, 0x1e, seq), "");
    EXPECT_EQ('A', seq[0], "caps a");
    ASSERT_EQ(1u, pc_kbd_decode(&k, 0x02, seq), "");
    EXPECT_EQ('1', seq[0], "caps leaves digits alone");
    pc_kbd_decode(&k, 0x2a, seq);
    ASSERT_EQ(1u, pc_kbd_decode(&k, 0x1e, seq), "");
    EXPECT_EQ('a', seq[0], "caps and shift");
    ASSERT_EQ(1u, pc_kbd_decode(&k, 0x02, seq), "");
    EXPECT_EQ('!', seq[0], "shift still shifts digits");
    pc_kbd_decode(&k, 0xaa, seq);
    pc_kbd_decode(&k, 0x3a, seq);
    pc_kbd_decode(&k, 0xba, seq);
    ASSERT_EQ(1u, pc_kbd_decode(&k, 0x1e, seq), "");
    EXPECT_EQ('a', seq[0], "caps off");

    END_TEST;
}

BEGIN_TEST_CASE(pc_keyboard_tests)
RUN_TEST(decode_table)
RUN_TEST(caps_lock)
END_TEST_CASE(pc_keyboard_tests)
