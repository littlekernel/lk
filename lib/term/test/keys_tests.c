/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/term/keys.h>
#include <lib/unittest.h>
#include <lk/compiler.h>
#include <stdio.h>
#include <string.h>

#define S TERM_MOD_SHIFT
#define A TERM_MOD_ALT
#define C TERM_MOD_CTRL

struct key_case {
    const char *in;
    uint8_t code;
    uint8_t mods;
    uint8_t ch;
};

// one key per input, as the common terminals send them
static const struct key_case cases[] = {
    { "a", TERM_KEY_CHAR, 0, 'a' },
    { "\xc3", TERM_KEY_CHAR, 0, 0xc3 },
    { "\r", TERM_KEY_ENTER, 0, 0 },
    { "\n", TERM_KEY_ENTER, 0, 0 },
    { "\t", TERM_KEY_TAB, 0, 0 },
    { "\x7f", TERM_KEY_BACKSPACE, 0, 0 },
    { "\b", TERM_KEY_BACKSPACE, 0, 0 },
    { "\x01", TERM_KEY_CHAR, C, 'a' },
    { "\x1a", TERM_KEY_CHAR, C, 'z' },
    { "\x1f", TERM_KEY_CHAR, C, '_' },
    { "\x1bx", TERM_KEY_CHAR, A, 'x' },
    { "\x1b"
      "1",
      TERM_KEY_CHAR, A, '1' },
    { "\x1b\x7f", TERM_KEY_BACKSPACE, A, 0 },
    { "\x1b\x01", TERM_KEY_CHAR, A | C, 'a' },
    { "\x1b\r", TERM_KEY_ENTER, A, 0 },
    // cursor keys, normal and application mode, with xterm modifiers
    { "\x1b[A", TERM_KEY_UP, 0, 0 },
    { "\x1b[B", TERM_KEY_DOWN, 0, 0 },
    { "\x1b[C", TERM_KEY_RIGHT, 0, 0 },
    { "\x1b[D", TERM_KEY_LEFT, 0, 0 },
    { "\x1bOA", TERM_KEY_UP, 0, 0 },
    { "\x1bOD", TERM_KEY_LEFT, 0, 0 },
    { "\x1b[1;2A", TERM_KEY_UP, S, 0 },
    { "\x1b[1;3D", TERM_KEY_LEFT, A, 0 },
    { "\x1b[1;5C", TERM_KEY_RIGHT, C, 0 },
    { "\x1b[1;8B", TERM_KEY_DOWN, S | A | C, 0 },
    { "\x1b[1;9A", TERM_KEY_UP, A, 0 }, // meta
    // home and end in their several spellings
    { "\x1b[H", TERM_KEY_HOME, 0, 0 },
    { "\x1b[F", TERM_KEY_END, 0, 0 },
    { "\x1bOH", TERM_KEY_HOME, 0, 0 },
    { "\x1bOF", TERM_KEY_END, 0, 0 },
    { "\x1b[1~", TERM_KEY_HOME, 0, 0 },
    { "\x1b[4~", TERM_KEY_END, 0, 0 },
    { "\x1b[7~", TERM_KEY_HOME, 0, 0 },
    { "\x1b[8~", TERM_KEY_END, 0, 0 },
    { "\x1b[1;5H", TERM_KEY_HOME, C, 0 },
    // editing keys
    { "\x1b[2~", TERM_KEY_INSERT, 0, 0 },
    { "\x1b[3~", TERM_KEY_DELETE, 0, 0 },
    { "\x1b[3;5~", TERM_KEY_DELETE, C, 0 },
    { "\x1b[5~", TERM_KEY_PGUP, 0, 0 },
    { "\x1b[6~", TERM_KEY_PGDN, 0, 0 },
    { "\x1b[6;2~", TERM_KEY_PGDN, S, 0 },
    { "\x1b[Z", TERM_KEY_TAB, S, 0 },
    // function keys
    { "\x1bOP", TERM_KEY_F1, 0, 0 },
    { "\x1bOS", TERM_KEY_F1 + 3, 0, 0 },
    { "\x1bO5Q", TERM_KEY_F1 + 1, C, 0 },
    { "\x1b[1;2P", TERM_KEY_F1, S, 0 },
    { "\x1b[1;5R", TERM_KEY_F1 + 2, C, 0 }, // modified F3 looks like a position report
    { "\x1b[11~", TERM_KEY_F1, 0, 0 },
    { "\x1b[15~", TERM_KEY_F1 + 4, 0, 0 },
    { "\x1b[17~", TERM_KEY_F1 + 5, 0, 0 },
    { "\x1b[21~", TERM_KEY_F1 + 9, 0, 0 },
    { "\x1b[23~", TERM_KEY_F1 + 10, 0, 0 },
    { "\x1b[24;5~", TERM_KEY_F12, C, 0 },
    // keypad in application mode
    { "\x1bOM", TERM_KEY_ENTER, 0, 0 },
    { "\x1bOp", TERM_KEY_CHAR, 0, '0' },
    { "\x1bOk", TERM_KEY_CHAR, 0, '+' },
};

// sequences that make no key at all
static const char *const ignored[] = {
    "\x1b[200~",   // bracketed paste start
    "\x1b[I",      // focus in
    "\x1b[?1;2c",  // device attributes reply
    "\x1b[24;80R", // a position report nobody asked for
    "\x1b(B",      // charset designation
    "\x1b[99~",
};

// feed a string, return how many keys came out; the last one in *key
static int feed(term_keys_t *k, const char *s, term_key_t *key) {
    int n = 0;
    for (; *s; s++) {
        term_key_t tmp;
        if (term_keys_feed(k, (uint8_t)*s, &tmp)) {
            *key = tmp;
            n++;
        }
    }
    return n;
}

static bool decode_table(void) {
    BEGIN_TEST;
    term_keys_t k;
    term_keys_init(&k);

    for (size_t i = 0; i < countof(cases); i++) {
        const struct key_case *c = &cases[i];
        char msg[64];
        snprintf(msg, sizeof(msg), "case %zu (%s)", i, term_key_name(c->code));
        term_key_t key;
        ASSERT_EQ(1, feed(&k, c->in, &key), msg);
        EXPECT_EQ(c->code, key.code, msg);
        EXPECT_EQ(c->mods, key.mods, msg);
        EXPECT_EQ(c->ch, key.ch, msg);
        EXPECT_FALSE(term_keys_pending(&k), msg);
    }

    for (size_t i = 0; i < countof(ignored); i++) {
        char msg[32];
        snprintf(msg, sizeof(msg), "ignored %zu", i);
        term_key_t key;
        EXPECT_EQ(0, feed(&k, ignored[i], &key), msg);
        EXPECT_FALSE(term_keys_pending(&k), msg);
    }

    END_TEST;
}

static bool split_and_timeout(void) {
    BEGIN_TEST;
    term_keys_t k;
    term_keys_init(&k);
    term_key_t key;

    // a sequence arriving a byte at a time is held until complete
    EXPECT_EQ(0, feed(&k, "\x1b[1;", &key), "");
    EXPECT_TRUE(term_keys_pending(&k), "");
    EXPECT_EQ(1, feed(&k, "5D", &key), "");
    EXPECT_EQ(TERM_KEY_LEFT, key.code, "");
    EXPECT_EQ(TERM_MOD_CTRL, key.mods, "");

    // a lone ESC is the Escape key once input pauses
    EXPECT_EQ(0, feed(&k, "\x1b", &key), "");
    EXPECT_TRUE(term_keys_pending(&k), "");
    ASSERT_TRUE(term_keys_timeout(&k, &key), "");
    EXPECT_EQ(TERM_KEY_ESCAPE, key.code, "");
    EXPECT_FALSE(term_keys_pending(&k), "");
    EXPECT_FALSE(term_keys_timeout(&k, &key), "nothing more");

    // a partial CSI at the pause is dropped and does not eat the next key
    EXPECT_EQ(0, feed(&k, "\x1b[2", &key), "");
    EXPECT_FALSE(term_keys_timeout(&k, &key), "");
    EXPECT_EQ(1, feed(&k, "q", &key), "");
    EXPECT_EQ(TERM_KEY_CHAR, key.code, "");
    EXPECT_EQ('q', key.ch, "");

    // Escape pressed twice, then a cursor key
    EXPECT_EQ(2, feed(&k, "\x1b\x1b[A", &key), "");
    EXPECT_EQ(TERM_KEY_UP, key.code, "");

    END_TEST;
}

static bool position_report(void) {
    BEGIN_TEST;
    term_keys_t k;
    term_keys_init(&k);
    term_key_t key;

    term_keys_await_cpr(&k);
    EXPECT_TRUE(term_keys_cpr_awaited(&k), "");
    // keys typed while waiting still arrive
    ASSERT_EQ(1, feed(&k, "x", &key), "");
    EXPECT_EQ(TERM_KEY_CHAR, key.code, "");
    ASSERT_EQ(1, feed(&k, "\x1b[50;132R", &key), "");
    EXPECT_EQ(TERM_KEY_CPR, key.code, "");
    EXPECT_EQ(50, key.row, "");
    EXPECT_EQ(132, key.col, "");
    EXPECT_FALSE(term_keys_cpr_awaited(&k), "one report per request");

    // a second, late reply is dropped
    EXPECT_EQ(0, feed(&k, "\x1b[25;80R", &key), "");

    // while awaited, the ambiguous form is taken as the report
    term_keys_await_cpr(&k);
    ASSERT_EQ(1, feed(&k, "\x1b[1;5R", &key), "");
    EXPECT_EQ(TERM_KEY_CPR, key.code, "");
    EXPECT_EQ(1, key.row, "");
    EXPECT_EQ(5, key.col, "");

    term_keys_await_cpr(&k);
    term_keys_cancel_cpr(&k);
    EXPECT_EQ(0, feed(&k, "\x1b[24;80R", &key), "cancelled");

    END_TEST;
}

BEGIN_TEST_CASE(term_keys_tests)
RUN_TEST(decode_table)
RUN_TEST(split_and_timeout)
RUN_TEST(position_report)
END_TEST_CASE(term_keys_tests)
