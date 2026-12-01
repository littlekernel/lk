/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/io.h>
#include <lib/term/keys.h>
#include <lib/term/out.h>
#include <lib/unittest.h>
#include <lk/compiler.h>
#include <lk/err.h>
#include <string.h>

// an io handle that appends to a string and counts writes
struct sink {
    io_handle_t io;
    char data[256];
    size_t len;
    int writes;
    size_t limit; // most bytes taken per write, 0 for all of them
    int fail_after; // writes that succeed before the handle starts failing, 0 for never
};

static ssize_t sink_write(io_handle_t *io, const char *buf, size_t len) {
    struct sink *s = containerof(io, struct sink, io);
    if (s->fail_after > 0 && s->writes == s->fail_after) {
        return ERR_IO;
    }
    if (s->limit > 0 && len > s->limit) {
        len = s->limit;
    }
    for (size_t i = 0; i < len && s->len < sizeof(s->data) - 1; i++) {
        s->data[s->len++] = buf[i];
    }
    s->data[s->len] = 0;
    s->writes++;
    return (ssize_t)len;
}

static const io_handle_hooks_t sink_hooks = {
    .write = sink_write,
};

static void sink_init(struct sink *s) {
    memset(s, 0, sizeof(*s));
    s->io = (io_handle_t)IO_HANDLE_INITIAL_VALUE(&sink_hooks);
}

#define EXPECT_STR(expected, actual)                                                               \
    EXPECT_TRUE(strcmp((expected), (actual)) == 0, "output differs");                              \
    if (strcmp((expected), (actual)) != 0) {                                                       \
        unittest_printf("expected '%s'\n  actual '%s'\n", (expected) + 0, (actual) + 0);           \
    }

static bool sequences(void) {
    BEGIN_TEST;
    struct sink s;
    sink_init(&s);
    char buf[64];
    term_out_t o;
    term_out_init(&o, &s.io, buf, sizeof(buf));

    term_out_move(&o, 0, 0);
    term_out_move(&o, 23, 79);
    term_out_clear_eol(&o);
    term_out_erase_chars(&o, 5);
    term_out_erase_chars(&o, 0);
    term_out_scroll_region(&o, 1, 21);
    term_out_reset_scroll_region(&o);
    term_out_cursor_visible(&o, false);
    term_out_index(&o);
    term_out_alt_screen(&o, true);
    term_out_alt_screen(&o, false);
    EXPECT_EQ(0, s.writes, "nothing written before the flush");
    term_out_flush(&o);
    EXPECT_EQ(1, s.writes, "one write per flush");
    EXPECT_STR("\x1b[1;1H\x1b[24;80H\x1b[K\x1b[5X\x1b[2;22r\x1b[r\x1b[?25l\x1b"
               "D\x1b[?1049h\x1b[?1049l",
               s.data);

    term_out_flush(&o);
    EXPECT_EQ(1, s.writes, "an empty flush writes nothing");

    END_TEST;
}

static bool attributes(void) {
    BEGIN_TEST;
    struct sink s;
    sink_init(&s);
    char buf[64];
    term_out_t o;
    term_out_init(&o, &s.io, buf, sizeof(buf));

    term_out_attr(&o, TERM_ATTR_DEFAULT);
    term_out_attr(&o, TERM_ATTR_DEFAULT);
    term_out_flush(&o);
    EXPECT_STR("\x1b[0m", s.data);

    sink_init(&s);
    term_out_attr(&o, TERM_ATTR(TERM_COLOR_YELLOW, TERM_COLOR_BLUE, TERM_ATTR_BOLD));
    term_out_attr(&o, TERM_ATTR(TERM_COLOR_BRIGHT + TERM_COLOR_CYAN, TERM_COLOR_DEFAULT,
                                TERM_ATTR_REVERSE | TERM_ATTR_UNDERLINE));
    term_out_attr(&o, TERM_ATTR(TERM_COLOR_DEFAULT, TERM_COLOR_BRIGHT, 0));
    term_out_flush(&o);
    EXPECT_STR("\x1b[0;1;33;44m\x1b[0;4;7;96m\x1b[0;100m", s.data);

    // after an invalidate the same attribute is sent again
    sink_init(&s);
    term_out_invalidate(&o);
    term_out_attr(&o, TERM_ATTR(TERM_COLOR_DEFAULT, TERM_COLOR_BRIGHT, 0));
    term_out_flush(&o);
    EXPECT_STR("\x1b[0;100m", s.data);

    END_TEST;
}

static bool small_buffer(void) {
    BEGIN_TEST;
    struct sink s;
    sink_init(&s);
    char buf[8];
    term_out_t o;
    term_out_init(&o, &s.io, buf, sizeof(buf));

    term_out_puts(&o, "0123456789abcdefghij");
    term_out_printf(&o, "<%d:%s>", 42, "a longer string than the buffer");
    term_out_flush(&o);
    EXPECT_STR("0123456789abcdefghij<42:a longer string than the buffer>", s.data);
    EXPECT_GT(s.writes, 2, "flushed as it filled");

    END_TEST;
}

static bool short_writes(void) {
    BEGIN_TEST;
    struct sink s;
    sink_init(&s);
    char buf[16];
    term_out_t o;
    term_out_init(&o, &s.io, buf, sizeof(buf));

    s.limit = 3;
    term_out_puts(&o, "0123456789");
    term_out_flush(&o);
    EXPECT_STR("0123456789", s.data);
    EXPECT_EQ(4, s.writes, "");

    // a handle that fails partway loses the rest, not what is written later
    sink_init(&s);
    s.limit = 3;
    s.fail_after = 1;
    term_out_puts(&o, "abcdef");
    term_out_flush(&o);
    s.fail_after = 0;
    term_out_puts(&o, "xyz");
    term_out_flush(&o);
    EXPECT_STR("abcxyz", s.data);

    END_TEST;
}

static bool teardown_and_query(void) {
    BEGIN_TEST;
    struct sink s;
    sink_init(&s);
    char buf[64];
    term_out_t o;
    term_out_init(&o, &s.io, buf, sizeof(buf));

    term_out_attr(&o, TERM_ATTR_DEFAULT);
    term_out_teardown(&o, 24);
    EXPECT_STR("\x1b[0m\x1b[r\x1b[0m\x1b[?25h\x1b[24;1H\x1b[K", s.data);

    sink_init(&s);
    term_keys_t keys;
    term_keys_init(&keys);
    term_query_size(&o, &keys);
    EXPECT_STR("\x1b"
               "7\x1b[999;999H\x1b[6n\x1b"
               "8",
               s.data);
    EXPECT_TRUE(term_keys_cpr_awaited(&keys), "");

    END_TEST;
}

BEGIN_TEST_CASE(term_out_tests)
RUN_TEST(sequences)
RUN_TEST(attributes)
RUN_TEST(small_buffer)
RUN_TEST(short_writes)
RUN_TEST(teardown_and_query)
END_TEST_CASE(term_out_tests)
