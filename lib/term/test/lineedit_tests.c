/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/io.h>
#include <lib/term/keys.h>
#include <lib/term/lineedit.h>
#include <lib/unittest.h>
#include <lk/compiler.h>
#include <string.h>

// feed terminal bytes through the key decoder into the editor; returns the last result
static int type(term_lineedit_t *le, const char *s) {
    term_keys_t k;
    term_keys_init(&k);
    int r = TERM_LINEEDIT_IGNORED;
    for (; *s; s++) {
        term_key_t key;
        if (term_keys_feed(&k, (uint8_t)*s, &key)) {
            r = term_lineedit_key(le, &key);
        }
    }
    return r;
}

static bool line_is(const term_lineedit_t *le, const char *text, size_t cursor) {
    return strcmp(le->buf, text) == 0 && le->len == strlen(text) && le->cursor == cursor;
}

#define LEFT  "\x1b[D"
#define RIGHT "\x1b[C"
#define HOME  "\x1b[H"
#define END   "\x1b[F"
#define DEL   "\x1b[3~"
#define UP    "\x1b[A"
#define DOWN  "\x1b[B"

static bool editing(void) {
    BEGIN_TEST;
    char buf[32];
    term_lineedit_t le;
    term_lineedit_init(&le, buf, sizeof(buf), NULL, 0);

    EXPECT_EQ(TERM_LINEEDIT_CHANGED, type(&le, "helo"), "");
    EXPECT_TRUE(line_is(&le, "helo", 4), "");
    type(&le, LEFT "l");
    EXPECT_TRUE(line_is(&le, "hello", 4), "insert in the middle");
    type(&le, HOME DEL);
    EXPECT_TRUE(line_is(&le, "ello", 0), "delete at the start");
    type(&le, "\x7f");
    EXPECT_TRUE(line_is(&le, "ello", 0), "backspace at the start does nothing");
    type(&le, END "\x7f\x7f");
    EXPECT_TRUE(line_is(&le, "el", 2), "");
    type(&le, RIGHT RIGHT);
    EXPECT_TRUE(line_is(&le, "el", 2), "right stops at the end");

    // Ctrl-A, Ctrl-E, Ctrl-K, Ctrl-U
    term_lineedit_set(&le, "one two three");
    type(&le, "\x01" RIGHT RIGHT RIGHT "\x0b");
    EXPECT_TRUE(line_is(&le, "one", 3), "Ctrl-K");
    term_lineedit_set(&le, "one two three");
    type(&le, "\x01\x05" LEFT LEFT "\x15");
    EXPECT_TRUE(line_is(&le, "ee", 0), "Ctrl-U");

    // words
    term_lineedit_set(&le, "one two  three");
    type(&le, "\x17");
    EXPECT_TRUE(line_is(&le, "one two  ", 9), "Ctrl-W");
    type(&le, "\x1b\x7f");
    EXPECT_TRUE(line_is(&le, "one ", 4), "Alt-Backspace eats the spaces too");
    term_lineedit_set(&le, "one two three");
    type(&le, "\x1b[1;5D\x1b[1;5D");
    EXPECT_EQ(4u, le.cursor, "Ctrl-Left twice");
    type(&le, "\x1b"
              "f");
    EXPECT_EQ(7u, le.cursor, "Alt-F");
    type(&le, "\x1b"
              "d");
    EXPECT_TRUE(line_is(&le, "one two", 7), "Alt-D");

    // the line is capped, not overrun
    term_lineedit_set(&le, "");
    for (int i = 0; i < 40; i++) {
        type(&le, "x");
    }
    EXPECT_EQ(sizeof(buf) - 1, le.len, "");
    EXPECT_EQ(0, buf[sizeof(buf) - 1], "");

    // keys the editor leaves to the caller
    EXPECT_EQ(TERM_LINEEDIT_IGNORED, type(&le, "\x1b[5~"), "PgUp");
    EXPECT_EQ(TERM_LINEEDIT_IGNORED, type(&le, "\x0c"), "Ctrl-L");
    EXPECT_EQ(TERM_LINEEDIT_IGNORED,
              type(&le, "\x1b"
                        "1"),
              "Alt-1");
    EXPECT_EQ(TERM_LINEEDIT_ENTER, type(&le, "\r"), "");

    END_TEST;
}

static bool utf8(void) {
    BEGIN_TEST;
    char buf[32];
    term_lineedit_t le;
    term_lineedit_init(&le, buf, sizeof(buf), NULL, 0);

    // "aéb", é is two bytes
    type(&le, "a\xc3\xa9"
              "b");
    EXPECT_EQ(4u, le.len, "");
    type(&le, LEFT LEFT);
    EXPECT_EQ(1u, le.cursor, "moves by code point");
    type(&le, DEL);
    EXPECT_TRUE(line_is(&le, "ab", 1), "deletes a whole code point");
    type(&le, "\xe2\x82\xac"); // €
    type(&le, "\x7f");
    EXPECT_TRUE(line_is(&le, "ab", 1), "backspace takes all three bytes");

    // a too long replacement does not keep half a code point
    char small[4];
    term_lineedit_init(&le, small, sizeof(small), NULL, 0);
    term_lineedit_set(&le, "a\xe2\x82\xac");
    EXPECT_TRUE(line_is(&le, "a", 1), "");

    // nor does typing into the last bytes of the buffer
    term_lineedit_init(&le, small, sizeof(small), NULL, 0);
    type(&le, "ab\xc3\xa9"
              "c\xc3\xa9");
    EXPECT_TRUE(line_is(&le, "abc", 3), "no room for a whole code point");

    // continuation bytes with nothing to continue are dropped
    term_lineedit_init(&le, buf, sizeof(buf), NULL, 0);
    type(&le, "\xa9x\xa9\xc3\xa9\xa9\xe2\x82\xac\x80");
    EXPECT_TRUE(line_is(&le, "x\xc3\xa9\xe2\x82\xac", 6), "stray continuation bytes");

    END_TEST;
}

static bool history(void) {
    BEGIN_TEST;
    char buf[32];
    char hist[16];
    term_lineedit_t le;
    term_lineedit_init(&le, buf, sizeof(buf), hist, sizeof(hist));

    EXPECT_EQ(TERM_LINEEDIT_CHANGED, type(&le, UP), "empty history");
    EXPECT_TRUE(line_is(&le, "", 0), "");

    type(&le, "first");
    term_lineedit_commit(&le);
    EXPECT_TRUE(line_is(&le, "", 0), "commit clears");
    type(&le, "second");
    term_lineedit_commit(&le);
    type(&le, "second");
    term_lineedit_commit(&le); // a repeat is not stored twice
    term_lineedit_commit(&le); // nor is an empty line

    type(&le, UP);
    EXPECT_TRUE(line_is(&le, "second", 6), "");
    type(&le, UP);
    EXPECT_TRUE(line_is(&le, "first", 5), "");
    type(&le, UP);
    EXPECT_TRUE(line_is(&le, "first", 5), "stops at the oldest");
    type(&le, DOWN DOWN);
    EXPECT_TRUE(line_is(&le, "", 0), "back to a new line");
    type(&le, DOWN);
    EXPECT_TRUE(line_is(&le, "", 0), "");

    // "first\0second\0" is 13 bytes; another 6 evicts the oldest
    type(&le, "third");
    term_lineedit_commit(&le);
    type(&le, "\x10\x10\x10");
    EXPECT_TRUE(line_is(&le, "second", 6), "Ctrl-P; first was evicted");
    type(&le, "\x0e");
    EXPECT_TRUE(line_is(&le, "third", 5), "Ctrl-N");

    // a line longer than the whole history is not stored
    term_lineedit_set(&le, "a line longer than sixteen");
    term_lineedit_commit(&le);
    type(&le, UP);
    EXPECT_TRUE(line_is(&le, "third", 5), "");

    END_TEST;
}

struct sink {
    io_handle_t io;
    char data[128];
    size_t len;
};

static ssize_t sink_write(io_handle_t *io, const char *buf, size_t len) {
    struct sink *s = containerof(io, struct sink, io);
    for (size_t i = 0; i < len && s->len < sizeof(s->data) - 1; i++) {
        s->data[s->len++] = buf[i];
    }
    s->data[s->len] = 0;
    return (ssize_t)len;
}

static const io_handle_hooks_t sink_hooks = { .write = sink_write };

static const char *render(term_lineedit_t *le, unsigned int width) {
    static struct sink s;
    memset(&s, 0, sizeof(s));
    s.io = (io_handle_t)IO_HANDLE_INITIAL_VALUE(&sink_hooks);
    char obuf[64];
    term_out_t o;
    term_out_init(&o, &s.io, obuf, sizeof(obuf));
    term_lineedit_render(le, &o, 23, 2, width);
    term_out_flush(&o);
    return s.data;
}

static bool rendering(void) {
    BEGIN_TEST;
    char buf[64];
    term_lineedit_t le;
    term_lineedit_init(&le, buf, sizeof(buf), NULL, 0);

    type(&le, "abc");
    EXPECT_TRUE(strcmp("\x1b[24;3Habc\x1b[5X\x1b[24;6H", render(&le, 8)) == 0, "fits");

    // past the right edge the line scrolls so the cursor stays in the last column
    type(&le, "defghij");
    EXPECT_TRUE(strcmp("\x1b[24;3Hdefghij\x1b[1X\x1b[24;10H", render(&le, 8)) == 0,
                "scrolled right");

    // moving left of the view scrolls back, keeping a quarter of the width as context
    type(&le, HOME RIGHT);
    EXPECT_TRUE(strcmp("\x1b[24;3Habcdefgh\x1b[24;4H", render(&le, 8)) == 0, "scrolled left");

    // columns count code points, not bytes
    term_lineedit_set(&le, "\xc3\xa9\xc3\xa9");
    EXPECT_TRUE(strcmp("\x1b[24;3H\xc3\xa9\xc3\xa9\x1b[6X\x1b[24;5H", render(&le, 8)) == 0, "");

    END_TEST;
}

BEGIN_TEST_CASE(term_lineedit_tests)
RUN_TEST(editing)
RUN_TEST(utf8)
RUN_TEST(history)
RUN_TEST(rendering)
END_TEST_CASE(term_lineedit_tests)
