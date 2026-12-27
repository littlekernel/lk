/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <app/irc/scrollback.h>
#include <lib/unittest.h>
#include <stdio.h>
#include <string.h>

using irc::scrollback;
using irc::style;
using std::string_view;

namespace {

bool append_and_walk() {
    BEGIN_TEST;
    scrollback sb;
    ASSERT_TRUE(sb.init(256));
    EXPECT_EQ(scrollback::none, sb.newest());
    EXPECT_EQ(scrollback::none, sb.oldest());

    sb.append(style::message, 6, "<nick> hello");
    sb.append(style::event, 0, "-!- someone joined");
    sb.append(style::own, 4, "<me> hi");
    EXPECT_EQ(3u, sb.count());

    size_t pos = sb.newest();
    auto l = sb.get(pos);
    EXPECT_TRUE(l.text == "<me> hi");
    EXPECT_TRUE(l.s == style::own);
    EXPECT_EQ(4u, l.prefix_len);
    pos = sb.prev(pos);
    EXPECT_TRUE(sb.get(pos).text == "-!- someone joined");
    pos = sb.prev(pos);
    EXPECT_TRUE(sb.get(pos).text == "<nick> hello");
    EXPECT_EQ(6u, sb.get(pos).prefix_len);
    EXPECT_EQ(sb.oldest(), pos);
    EXPECT_EQ(scrollback::none, sb.prev(pos));

    // and forwards
    pos = sb.next(pos);
    EXPECT_TRUE(sb.get(pos).text == "-!- someone joined");
    pos = sb.next(pos);
    EXPECT_EQ(sb.newest(), pos);
    EXPECT_EQ(scrollback::none, sb.next(pos));

    sb.append(style::normal, 0, "");
    EXPECT_TRUE(sb.get(sb.newest()).text.empty(), "an empty line is a line");

    END_TEST;
}

bool eviction() {
    BEGIN_TEST;
    scrollback sb;
    ASSERT_TRUE(sb.init(128));

    char text[16];
    for (int i = 0; i < 100; i++) {
        snprintf(text, sizeof(text), "line %03d", i);
        sb.append(style::normal, 0, text);
    }
    // the newest lines survive, in order, and the walk ends cleanly at the oldest
    EXPECT_TRUE(sb.get(sb.newest()).text == "line 099");
    size_t n = 0;
    int expect = 99;
    for (size_t pos = sb.newest(); pos != scrollback::none; pos = sb.prev(pos)) {
        snprintf(text, sizeof(text), "line %03d", expect--);
        EXPECT_TRUE(sb.get(pos).text == string_view(text));
        n++;
    }
    EXPECT_EQ(sb.count(), n);
    EXPECT_GT(n, 4u, "a 128 byte buffer holds several 14 byte entries");
    EXPECT_LE(n * 14, 128u);

    // a line longer than half the buffer is cut, on a code point boundary
    char big[200];
    memset(big, 'x', sizeof(big));
    big[58] = '\xe2'; // a three byte character straddling the cut at 58
    big[59] = '\x82';
    big[60] = '\xac';
    sb.append(style::normal, 0, string_view(big, sizeof(big)));
    auto l = sb.get(sb.newest());
    EXPECT_EQ(58u, l.text.size());
    // only as many old lines as needed made room
    EXPECT_GT(sb.count(), 1u);
    EXPECT_TRUE(sb.get(sb.prev(sb.newest())).text == "line 099");

    END_TEST;
}

// the rows of a wrapped line, joined with '|'
const char *rows(size_t width, string_view text, size_t prefix_len) {
    static char out[128];
    irc::wrap_layout w(width, text, prefix_len);
    size_t n = 0;
    size_t pos = 0;
    bool first = true;
    do {
        size_t next;
        size_t end = irc::wrap_row(w, text, pos, first, &next);
        if (!first) {
            out[n++] = '|';
            for (size_t i = 0; i < w.indent; i++) {
                out[n++] = '.';
            }
        }
        memcpy(out + n, text.data() + pos, end - pos);
        n += end - pos;
        pos = next;
        first = false;
    } while (pos < text.size());
    out[n] = 0;
    return out;
}

bool wrapping() {
    BEGIN_TEST;
    struct {
        size_t width;
        const char *text;
        size_t prefix;
        const char *rows;
    } cases[] = {
        { 20, "short", 0, "short" },
        { 10, "0123456789", 0, "0123456789" },
        { 10, "the quick brown fox", 0, "the quick|brown fox" },
        { 10, "abcdefghijklmnop", 0, "abcdefghij|klmnop" },
        { 10, "abc    def", 0, "abc    def" },
        { 10, "abcdefghij   klm", 0, "abcdefghij|klm" },
        { 16, "<nick> one two three four", 7, "<nick> one two|.......three|.......four" },
        { 12, "<longnick> words here", 11, "<longnick>|words here" }, // prefix too wide to indent
        { 6, "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", 0, "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9" },
        { 3, "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", 0, "\xc3\xa9\xc3\xa9\xc3\xa9|\xc3\xa9" },
        { 5, "", 0, "" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *got = rows(cases[i].width, cases[i].text, cases[i].prefix);
        bool ok = strcmp(got, cases[i].rows) == 0;
        if (!ok) {
            unittest_printf("case %zu: got '%s'\n", i, got);
        }
        EXPECT_TRUE(ok);
    }

    irc::wrap_layout w(16, "<nick> one two three four", 7);
    EXPECT_EQ(3u, irc::wrap_rows(w, "<nick> one two three four"));
    irc::wrap_layout w2(10, "", 0);
    EXPECT_EQ(1u, irc::wrap_rows(w2, ""), "an empty line is one row");
    EXPECT_EQ(4u, irc::columns("a\xc3\xa9\xe2\x82\xac"
                               "b"));

    END_TEST;
}

} // namespace

BEGIN_TEST_CASE(irc_scrollback_tests)
RUN_TEST(append_and_walk)
RUN_TEST(eviction)
RUN_TEST(wrapping)
END_TEST_CASE(irc_scrollback_tests)
