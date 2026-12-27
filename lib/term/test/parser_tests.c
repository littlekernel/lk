/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/term/parser.h>
#include <lib/unittest.h>
#include <string.h>

#define MAX_TOKS 8

// Feed a string, collect up to MAX_TOKS tokens. Returns how many completed.
static size_t parse(term_parser_t *p, const char *s, term_token_t *toks) {
    size_t n = 0;
    for (; *s; s++) {
        term_token_t tok;
        if (term_parser_feed(p, (uint8_t)*s, &tok) && n < MAX_TOKS) {
            toks[n++] = tok;
        }
    }
    return n;
}

static bool plain_bytes(void) {
    BEGIN_TEST;
    term_parser_t p;
    term_parser_init(&p, 0);
    term_token_t t[MAX_TOKS];

    ASSERT_EQ(4u, parse(&p, "a\r\x7f~", t), "");
    EXPECT_EQ(TERM_TOK_PRINT, t[0].type, "");
    EXPECT_EQ('a', t[0].ch, "");
    EXPECT_EQ(TERM_TOK_CONTROL, t[1].type, "");
    EXPECT_EQ('\r', t[1].ch, "");
    EXPECT_EQ(TERM_TOK_CONTROL, t[2].type, "DEL is a control");
    EXPECT_EQ(TERM_TOK_PRINT, t[3].type, "");
    EXPECT_TRUE(term_parser_idle(&p), "");

    // UTF-8 and the would-be one byte CSI are printable bytes
    ASSERT_EQ(3u, parse(&p, "\xc3\xa9\x9b", t), "");
    for (int i = 0; i < 3; i++) {
        EXPECT_EQ(TERM_TOK_PRINT, t[i].type, "");
    }
    EXPECT_EQ(0x9b, t[2].ch, "");

    END_TEST;
}

static bool csi_params(void) {
    BEGIN_TEST;
    term_parser_t p;
    term_parser_init(&p, 0);
    term_token_t t[MAX_TOKS];

    ASSERT_EQ(1u, parse(&p, "\x1b[12;34H", t), "");
    EXPECT_EQ(TERM_TOK_CSI, t[0].type, "");
    EXPECT_EQ('H', t[0].ch, "");
    EXPECT_EQ(2, t[0].nparams, "");
    EXPECT_EQ(12, t[0].params[0], "");
    EXPECT_EQ(34, t[0].params[1], "");
    EXPECT_EQ(0, t[0].priv, "");

    ASSERT_EQ(1u, parse(&p, "\x1b[H", t), "");
    EXPECT_EQ(0, t[0].nparams, "no parameters");
    EXPECT_EQ(7u, term_param(&t[0], 0, 7), "absent parameter takes the default");

    ASSERT_EQ(1u, parse(&p, "\x1b[;5H", t), "");
    EXPECT_EQ(2, t[0].nparams, "empty first parameter");
    EXPECT_EQ(0, t[0].params[0], "");
    EXPECT_EQ(5, t[0].params[1], "");
    EXPECT_EQ(1u, term_param(&t[0], 0, 1), "0 takes the default");

    ASSERT_EQ(1u, parse(&p, "\x1b[3~", t), "");
    EXPECT_EQ('~', t[0].ch, "");
    EXPECT_EQ(3, t[0].params[0], "");

    ASSERT_EQ(1u, parse(&p, "\x1b[1;5C", t), "");
    EXPECT_EQ('C', t[0].ch, "");
    EXPECT_EQ(2, t[0].nparams, "");
    EXPECT_EQ(5, t[0].params[1], "");

    ASSERT_EQ(1u, parse(&p, "\x1b[?25l", t), "");
    EXPECT_EQ('?', t[0].priv, "");
    EXPECT_EQ('l', t[0].ch, "");
    EXPECT_EQ(25, t[0].params[0], "");

    ASSERT_EQ(1u, parse(&p, "\x1b[ q", t), "intermediate byte");
    EXPECT_EQ(' ', t[0].inter, "");
    EXPECT_EQ('q', t[0].ch, "");

    ASSERT_EQ(1u, parse(&p, "\x1b[1;38:2::3;4m", t), "");
    EXPECT_EQ(6, t[0].nparams, "");
    EXPECT_EQ(0x1c, t[0].subparams, "the ones after a colon");
    ASSERT_EQ(1u, parse(&p, "\x1b[1;2m", t), "");
    EXPECT_EQ(0, t[0].subparams, "");

    END_TEST;
}

static bool csi_limits(void) {
    BEGIN_TEST;
    term_parser_t p;
    term_parser_init(&p, 0);
    term_token_t t[MAX_TOKS];

    ASSERT_EQ(1u, parse(&p, "\x1b[99999999;70000m", t), "");
    EXPECT_EQ(0xffff, t[0].params[0], "saturates");
    EXPECT_EQ(0xffff, t[0].params[1], "saturates");

    ASSERT_EQ(1u, parse(&p, "\x1b[1;2;3;4;5;6;7;8;9;10m", t), "");
    EXPECT_EQ(TERM_MAX_PARAMS, t[0].nparams, "extra parameters dropped");
    EXPECT_EQ(8, t[0].params[TERM_MAX_PARAMS - 1], "");

    // a private marker after a parameter makes the sequence malformed: consumed, no token
    ASSERT_EQ(1u, parse(&p, "\x1b[1?hx", t), "");
    EXPECT_EQ(TERM_TOK_PRINT, t[0].type, "");
    EXPECT_EQ('x', t[0].ch, "");

    END_TEST;
}

static bool esc_and_ss3(void) {
    BEGIN_TEST;
    term_parser_t p;
    term_parser_init(&p, 0);
    term_token_t t[MAX_TOKS];

    ASSERT_EQ(1u, parse(&p, "\x1bOP", t), "");
    EXPECT_EQ(TERM_TOK_SS3, t[0].type, "");
    EXPECT_EQ('P', t[0].ch, "");

    ASSERT_EQ(1u, parse(&p, "\x1bO5P", t), "SS3 with a modifier");
    EXPECT_EQ(TERM_TOK_SS3, t[0].type, "");
    EXPECT_EQ(5, t[0].params[0], "");

    ASSERT_EQ(1u, parse(&p, "\x1bx", t), "");
    EXPECT_EQ(TERM_TOK_ESC, t[0].type, "Alt-x");
    EXPECT_EQ('x', t[0].ch, "");

    ASSERT_EQ(1u, parse(&p, "\x1b\x7f", t), "");
    EXPECT_EQ(TERM_TOK_ESC, t[0].type, "Alt-Backspace");
    EXPECT_EQ(0x7f, t[0].ch, "");

    ASSERT_EQ(1u, parse(&p, "\x1b(B", t), "");
    EXPECT_EQ(TERM_TOK_ESC, t[0].type, "");
    EXPECT_EQ('(', t[0].inter, "");
    EXPECT_EQ('B', t[0].ch, "");

    ASSERT_EQ(1u,
              parse(&p,
                    "\x1b"
                    "7",
                    t),
              "");
    EXPECT_EQ('7', t[0].ch, "");
    EXPECT_EQ(0, t[0].inter, "");

    // on input ESC ] is Alt-]
    ASSERT_EQ(1u, parse(&p, "\x1b]", t), "");
    EXPECT_EQ(TERM_TOK_ESC, t[0].type, "");
    EXPECT_EQ(']', t[0].ch, "");

    END_TEST;
}

static bool restart_and_cancel(void) {
    BEGIN_TEST;
    term_parser_t p;
    term_parser_init(&p, 0);
    term_token_t t[MAX_TOKS];

    // ESC ESC [ A: a lone Escape, then Up
    ASSERT_EQ(2u, parse(&p, "\x1b\x1b[A", t), "");
    EXPECT_EQ(TERM_TOK_ESC, t[0].type, "");
    EXPECT_EQ(0, t[0].ch, "");
    EXPECT_EQ(TERM_TOK_CSI, t[1].type, "");
    EXPECT_EQ('A', t[1].ch, "");

    // ESC inside a CSI abandons it
    ASSERT_EQ(1u, parse(&p, "\x1b[12\x1b[A", t), "");
    EXPECT_EQ(TERM_TOK_CSI, t[0].type, "");
    EXPECT_EQ(0, t[0].nparams, "nothing left over from the abandoned sequence");

    // CAN cancels, the next byte is plain
    ASSERT_EQ(1u,
              parse(&p,
                    "\x1b[12\x18"
                    "A",
                    t),
              "");
    EXPECT_EQ(TERM_TOK_PRINT, t[0].type, "");
    EXPECT_EQ('A', t[0].ch, "");

    // a control inside a CSI passes through without ending it
    ASSERT_EQ(2u, parse(&p, "\x1b[1\r2H", t), "");
    EXPECT_EQ(TERM_TOK_CONTROL, t[0].type, "");
    EXPECT_EQ('\r', t[0].ch, "");
    EXPECT_EQ(TERM_TOK_CSI, t[1].type, "");
    EXPECT_EQ(12, t[1].params[0], "");

    // a high byte ends an escape and is printed
    ASSERT_EQ(1u, parse(&p, "\x1b\xc3", t), "");
    EXPECT_EQ(TERM_TOK_PRINT, t[0].type, "");
    EXPECT_EQ(0xc3, t[0].ch, "");

    END_TEST;
}

static bool timeout(void) {
    BEGIN_TEST;
    term_parser_t p;
    term_parser_init(&p, 0);
    term_token_t t[MAX_TOKS];
    term_token_t tok;

    EXPECT_FALSE(term_parser_timeout(&p, &tok), "nothing pending");

    ASSERT_EQ(0u, parse(&p, "\x1b", t), "");
    EXPECT_FALSE(term_parser_idle(&p), "");
    ASSERT_TRUE(term_parser_timeout(&p, &tok), "a lone ESC");
    EXPECT_EQ(TERM_TOK_ESC, tok.type, "");
    EXPECT_EQ(0, tok.ch, "");
    EXPECT_TRUE(term_parser_idle(&p), "");

    ASSERT_EQ(0u, parse(&p, "\x1b[1", t), "");
    EXPECT_FALSE(term_parser_timeout(&p, &tok), "a partial CSI is dropped");
    EXPECT_TRUE(term_parser_idle(&p), "");
    ASSERT_EQ(1u, parse(&p, "A", t), "");
    EXPECT_EQ(TERM_TOK_PRINT, t[0].type, "");

    END_TEST;
}

static bool output_strings(void) {
    BEGIN_TEST;
    term_parser_t p;
    term_parser_init(&p, TERM_PARSER_OUTPUT);
    term_token_t t[MAX_TOKS];

    ASSERT_EQ(1u, parse(&p, "\x1b]0;title\x07X", t), "OSC ended by BEL");
    EXPECT_EQ(TERM_TOK_PRINT, t[0].type, "");
    EXPECT_EQ('X', t[0].ch, "");

    ASSERT_EQ(1u, parse(&p, "\x1bPq#0;stuff\x1b\\Y", t), "DCS ended by ST");
    EXPECT_EQ('Y', t[0].ch, "");

    ASSERT_EQ(1u, parse(&p, "\x1b]junk\x1b[2J", t), "ESC in a string starts a sequence");
    EXPECT_EQ(TERM_TOK_CSI, t[0].type, "");
    EXPECT_EQ('J', t[0].ch, "");
    EXPECT_EQ(2, t[0].params[0], "");

    ASSERT_EQ(3u, parse(&p, "\x1bPC: lost\r\nY", t), "a string ends with its line");
    EXPECT_EQ(TERM_TOK_CONTROL, t[0].type, "");
    EXPECT_EQ('\r', t[0].ch, "");
    EXPECT_EQ('\n', t[1].ch, "");
    EXPECT_EQ('Y', t[2].ch, "");

    term_token_t tok;
    ASSERT_EQ(0u, parse(&p, "\x1b]long string", t), "");
    EXPECT_FALSE(term_parser_timeout(&p, &tok), "");
    EXPECT_FALSE(term_parser_idle(&p), "a timeout does not end a string");

    END_TEST;
}

BEGIN_TEST_CASE(term_parser_tests)
RUN_TEST(plain_bytes)
RUN_TEST(csi_params)
RUN_TEST(csi_limits)
RUN_TEST(esc_and_ss3)
RUN_TEST(restart_and_cancel)
RUN_TEST(timeout)
RUN_TEST(output_strings)
END_TEST_CASE(term_parser_tests)
