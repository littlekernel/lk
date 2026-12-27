/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/term/emu.h>
#include <lib/unittest.h>
#include <string.h>

#define COLS 20
#define ROWS 6

// a screen the emulator draws on, and a count of anything it was asked to do out of bounds
struct screen {
    char ch[ROWS][COLS];
    term_attr_t attr[ROWS][COLS];
    unsigned int cx, cy;
    bool visible;
    int bad;
    int cursor_calls;
};

static void s_put(void *ctx, unsigned int x, unsigned int y, uint8_t ch, term_attr_t a) {
    struct screen *s = ctx;
    if (x >= COLS || y >= ROWS) {
        s->bad++;
        return;
    }
    s->ch[y][x] = (char)ch;
    s->attr[y][x] = a;
}

static void s_fill(void *ctx, unsigned int x, unsigned int y, unsigned int w, unsigned int h,
                   term_attr_t a) {
    struct screen *s = ctx;
    if (x >= COLS || y >= ROWS || w == 0 || h == 0 || x + w > COLS || y + h > ROWS) {
        s->bad++;
        return;
    }
    for (unsigned int r = y; r < y + h; r++) {
        for (unsigned int c = x; c < x + w; c++) {
            s->ch[r][c] = ' ';
            s->attr[r][c] = a;
        }
    }
}

static void s_scroll(void *ctx, unsigned int top, unsigned int bottom, int n, term_attr_t a) {
    struct screen *s = ctx;
    if (top > bottom || bottom >= ROWS || n == 0 || n > (int)(bottom - top + 1) ||
        -n > (int)(bottom - top + 1)) {
        s->bad++;
        return;
    }
    const int span = (int)(bottom - top + 1);
    if (n > 0) {
        for (int r = (int)top; r <= (int)bottom; r++) {
            int src = r + n;
            for (int c = 0; c < COLS; c++) {
                s->ch[r][c] = src <= (int)bottom ? s->ch[src][c] : ' ';
                s->attr[r][c] = src <= (int)bottom ? s->attr[src][c] : a;
            }
        }
    } else {
        for (int r = (int)bottom; r >= (int)top; r--) {
            int src = r + n;
            for (int c = 0; c < COLS; c++) {
                s->ch[r][c] = src >= (int)top ? s->ch[src][c] : ' ';
                s->attr[r][c] = src >= (int)top ? s->attr[src][c] : a;
            }
        }
    }
    (void)span;
}

static void s_cursor(void *ctx, unsigned int x, unsigned int y, bool visible) {
    struct screen *s = ctx;
    if (x >= COLS || y >= ROWS) {
        s->bad++;
    }
    s->cx = x;
    s->cy = y;
    s->visible = visible;
    s->cursor_calls++;
}

static const term_emu_ops_t ops = {
    .put = s_put,
    .fill = s_fill,
    .scroll = s_scroll,
    .cursor = s_cursor,
};

static struct screen scr;
static term_emu_t emu;

static void setup(void) {
    memset(&scr, ' ', sizeof(scr.ch));
    for (int r = 0; r < ROWS; r++) {
        for (int c = 0; c < COLS; c++) {
            scr.attr[r][c] = 0;
        }
    }
    scr.bad = 0;
    term_emu_init(&emu, &ops, &scr, COLS, ROWS);
}

static void out(const char *str) {
    for (; *str; str++) {
        term_emu_putc(&emu, (uint8_t)*str);
    }
}

// row y with trailing spaces removed
static const char *row(int y) {
    static char buf[COLS + 1];
    memcpy(buf, scr.ch[y], COLS);
    int n = COLS;
    while (n > 0 && buf[n - 1] == ' ') {
        n--;
    }
    buf[n] = 0;
    return buf;
}

#define EXPECT_ROW(y, text) EXPECT_TRUE(strcmp(row(y), (text)) == 0, "row " #y " is '" text "'")

static bool text_and_wrap(void) {
    BEGIN_TEST;
    setup();

    out("hello\r\nworld");
    EXPECT_ROW(0, "hello");
    EXPECT_ROW(1, "world");
    EXPECT_EQ(5, emu.x, "");
    EXPECT_EQ(1, emu.y, "");

    // exactly a full row, then CR LF: the wrap is deferred, so no blank line
    out("\r\n01234567890123456789\r\nnext");
    EXPECT_ROW(2, "01234567890123456789");
    EXPECT_ROW(3, "next");

    // one more character than fits wraps onto the next row
    out("\r\n0123456789012345678901");
    EXPECT_ROW(4, "01234567890123456789");
    EXPECT_ROW(5, "01");

    // a line feed at the bottom scrolls everything up
    out("\r\nlast");
    EXPECT_ROW(0, "world");
    EXPECT_ROW(5, "last");

    // backspace only moves; tab goes to the next multiple of 8
    out("\b\bX\tY");
    EXPECT_ROW(5, "laXt    Y");
    EXPECT_EQ(0, scr.bad, "");
    END_TEST;
}

static bool cursor_and_erase(void) {
    BEGIN_TEST;
    setup();

    out("\x1b[3;5HA\x1b[1;1HB\x1b[999;999HC");
    EXPECT_EQ('A', scr.ch[2][4], "CUP is 1 based");
    EXPECT_EQ('B', scr.ch[0][0], "");
    EXPECT_EQ('C', scr.ch[ROWS - 1][COLS - 1], "clamped to the last cell");

    setup();
    out("abcdefghij\x1b[1;4H\x1b[K");
    EXPECT_ROW(0, "abc");
    out("\x1b[1;2H\x1b[1K");
    EXPECT_ROW(0, "  c");
    out("\x1b[2;1Hline two\x1b[3;1Hline three\x1b[2;3H\x1b[J");
    EXPECT_ROW(1, "li");
    EXPECT_ROW(2, "");
    out("\x1b[2J");
    EXPECT_ROW(0, "");

    // relative moves stop at the edges
    out("\x1b[3;3H\x1b[10A\x1b[10Dx\x1b[99B\x1b[99Cy");
    EXPECT_EQ('x', scr.ch[0][0], "");
    EXPECT_EQ('y', scr.ch[ROWS - 1][COLS - 1], "");

    // save and restore, by ESC 7/8 and CSI s/u
    out("\x1b[2;2H\x1b"
        "7\x1b[5;5H\x1b"
        "8z\x1b[4;4H\x1b[s\x1b[1;1H\x1b[uw");
    EXPECT_EQ('z', scr.ch[1][1], "");
    EXPECT_EQ('w', scr.ch[3][3], "");

    // the driver hears about the cursor after moves, not after every character
    int calls = scr.cursor_calls;
    out("plain text");
    EXPECT_EQ(calls, scr.cursor_calls, "");
    out("\x1b[2;7H");
    EXPECT_EQ(calls + 1, scr.cursor_calls, "");
    EXPECT_EQ(6u, scr.cx, "");
    EXPECT_EQ(1u, scr.cy, "");
    out("\x1b[?25l");
    EXPECT_FALSE(scr.visible, "");
    out("\x1b[?25h");
    EXPECT_TRUE(scr.visible, "");

    EXPECT_EQ(0, scr.bad, "");
    END_TEST;
}

static bool scroll_region(void) {
    BEGIN_TEST;
    setup();

    // rows 2-4 (1 based) scroll; 1, 5 and 6 stay put
    out("\x1b[1;1Htop\x1b[5;1Hfive\x1b[6;1Hbottom");
    out("\x1b[2;4r");
    EXPECT_EQ(0, emu.x, "setting the region homes the cursor");
    EXPECT_EQ(0, emu.y, "");
    out("\x1b[2;1Ha\r\nb\r\nc\r\nd\r\ne");
    EXPECT_ROW(0, "top");
    EXPECT_ROW(1, "c");
    EXPECT_ROW(2, "d");
    EXPECT_ROW(3, "e");
    EXPECT_ROW(4, "five");
    EXPECT_ROW(5, "bottom");

    // index at the bottom of the region, as a client appending lines does
    out("\x1b[4;1H\x1b"
        "Df");
    EXPECT_ROW(1, "d");
    EXPECT_ROW(3, "f");
    EXPECT_ROW(4, "five");

    // reverse index at the top scrolls the region down
    out("\x1b[2;1H\x1bMg");
    EXPECT_ROW(1, "g");
    EXPECT_ROW(2, "d");
    EXPECT_ROW(4, "five");

    // insert and delete lines inside the region
    out("\x1b[3;1H\x1b[L");
    EXPECT_ROW(2, "");
    EXPECT_ROW(3, "d");
    out("\x1b[M");
    EXPECT_ROW(2, "d");

    // cursor up stops at the top margin from inside the region
    out("\x1b[3;1H\x1b[9Ah");
    EXPECT_EQ('h', scr.ch[1][0], "");

    // a line feed on the last row, below the region, scrolls the whole screen rather than
    // losing the line
    out("\x1b[6;1H\r\nbelow");
    EXPECT_ROW(5, "below");
    EXPECT_ROW(4, "bottom");
    EXPECT_ROW(0, "h");

    // a reset region is the whole screen again
    out("\x1b[r\x1b[6;1H\r\n");
    EXPECT_ROW(5, "");
    EXPECT_ROW(4, "below");

    EXPECT_EQ(0, scr.bad, "");
    END_TEST;
}

static bool attributes(void) {
    BEGIN_TEST;
    setup();

    const term_attr_t plain = TERM_ATTR(TERM_COLOR_WHITE, TERM_COLOR_BLACK, 0);
    out("a\x1b[1;31mb\x1b[0;7mc\x1b[44;93md\x1b[0;4me\x1b[mf\x1b[38;5;12mg\x1b[38;2;1;2;3mh");
    EXPECT_EQ(plain, scr.attr[0][0], "defaults are white on black");
    EXPECT_EQ(TERM_ATTR(TERM_COLOR_BRIGHT + TERM_COLOR_RED, TERM_COLOR_BLACK, 0), scr.attr[0][1],
              "bold is the bright colour");
    EXPECT_EQ(TERM_ATTR(TERM_COLOR_BLACK, TERM_COLOR_WHITE, 0), scr.attr[0][2], "reverse");
    EXPECT_EQ(TERM_ATTR(TERM_COLOR_BLUE, TERM_COLOR_BRIGHT + TERM_COLOR_YELLOW, 0), scr.attr[0][3],
              "colours set under reverse are swapped too");
    EXPECT_EQ(TERM_ATTR(TERM_COLOR_WHITE, TERM_COLOR_BLACK, TERM_ATTR_UNDERLINE), scr.attr[0][4],
              "underline");
    EXPECT_EQ(plain, scr.attr[0][5], "");
    EXPECT_EQ(TERM_ATTR(12, TERM_COLOR_BLACK, 0), scr.attr[0][6], "256 colour, low 16");
    EXPECT_EQ(TERM_ATTR(12, TERM_COLOR_BLACK, 0), scr.attr[0][7], "true colour ignored");

    // subparameters belong to the parameter before them and are not attributes themselves
    out("\x1b[2;1H\x1b[0;31;4:3ma\x1b[4:0mb\x1b[38:5:12mc\x1b[38:2::9:4:0md\x1b[58:5:7me");
    EXPECT_EQ(TERM_ATTR(TERM_COLOR_RED, TERM_COLOR_BLACK, TERM_ATTR_UNDERLINE), scr.attr[1][0],
              "underline style");
    EXPECT_EQ(TERM_ATTR(TERM_COLOR_RED, TERM_COLOR_BLACK, 0), scr.attr[1][1],
              "only the underline ends");
    EXPECT_EQ(TERM_ATTR(12, TERM_COLOR_BLACK, 0), scr.attr[1][2], "256 colour, low 16");
    EXPECT_EQ(TERM_ATTR(12, TERM_COLOR_BLACK, 0), scr.attr[1][3], "true colour ignored");
    EXPECT_EQ(TERM_ATTR(12, TERM_COLOR_BLACK, 0), scr.attr[1][4], "unknown one ignored");

    // erase uses the current background
    out("\x1b[0;42m\x1b[2;1H\x1b[K");
    EXPECT_EQ(TERM_COLOR_GREEN, term_attr_bg(scr.attr[1][10]), "");

    EXPECT_EQ(0, scr.bad, "");
    END_TEST;
}

static bool utf8_and_strings(void) {
    BEGIN_TEST;
    setup();

    out("caf\xc3\xa9!");
    EXPECT_ROW(0, "caf?!");
    out("\r\n\xe2\x82\xac\xf0\x9f\x98\x80.\x80x");
    EXPECT_ROW(1, "??.?x");

    // strings are skipped, queries draw nothing and answer nothing
    out("\r\n\x1b]0;window title\x07ok\x1b[6n\x1b[c\x1bP+q544e\x1b\\!");
    EXPECT_ROW(2, "ok!");

    // a stray ESC in front of ordinary text costs that line, not the ones after it
    out("\r\x1b[K\x1bPC: gone\r\nseen");
    EXPECT_ROW(3, "seen");

    EXPECT_EQ(0, scr.bad, "");
    END_TEST;
}

static bool reset_and_garbage(void) {
    BEGIN_TEST;
    setup();

    // a program leaves a region, colours and a hidden cursor behind, mid-sequence
    out("keep\x1b[2;3r\x1b[41;37m\x1b[?25l\x1b[12");
    term_emu_reset(&emu);
    EXPECT_TRUE(scr.visible, "cursor shown");
    EXPECT_ROW(0, "keep");
    out("x");
    EXPECT_EQ(TERM_ATTR(TERM_COLOR_WHITE, TERM_COLOR_BLACK, 0), scr.attr[0][0], "");
    EXPECT_EQ(0, emu.top, "");
    EXPECT_EQ(ROWS - 1, emu.bottom, "");

    // ESC c clears everything
    out("\x1b"
        "c");
    EXPECT_ROW(0, "");
    EXPECT_EQ(0, emu.x, "");

    // nothing out of bounds whatever arrives
    uint32_t r = 12345;
    for (int i = 0; i < 20000; i++) {
        r = r * 1103515245u + 12345u;
        uint8_t c = (uint8_t)(r >> 16);
        // lean on the interesting bytes
        if ((r >> 8) % 4 == 0) {
            c = "\x1b[;0123456789HJKLMSTXdmr?\r\n\b\t"[(r >> 24) % 30];
        }
        term_emu_putc(&emu, c);
    }
    out("\x1b[65535;65535H\x1b[65535L\x1b[65535M\x1b[65535S\x1b[65535T\x1b[65535X");
    out("\x1b[1;65535r\x1b[65535;1r\x1b[0;0r\x1b[65535@");
    EXPECT_EQ(0, scr.bad, "");
    END_TEST;
}

BEGIN_TEST_CASE(term_emu_tests)
RUN_TEST(text_and_wrap)
RUN_TEST(cursor_and_erase)
RUN_TEST(scroll_region)
RUN_TEST(attributes)
RUN_TEST(utf8_and_strings)
RUN_TEST(reset_and_garbage)
END_TEST_CASE(term_emu_tests)
