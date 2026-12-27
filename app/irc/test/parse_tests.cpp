/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <app/irc/parse.h>
#include <lib/unittest.h>
#include <string.h>

using std::string_view;

namespace {

bool full_message() {
    BEGIN_TEST;
    irc::message m;

    ASSERT_TRUE(irc::parse(":nick!~user@host.example PRIVMSG #chan :hello there, all", &m));
    EXPECT_TRUE(m.prefix == "nick!~user@host.example");
    EXPECT_TRUE(m.nick == "nick");
    EXPECT_TRUE(m.user == "~user");
    EXPECT_TRUE(m.host == "host.example");
    EXPECT_TRUE(m.command == "PRIVMSG");
    ASSERT_EQ(2u, m.nparams);
    EXPECT_TRUE(m.params[0] == "#chan");
    EXPECT_TRUE(m.params[1] == "hello there, all");
    EXPECT_EQ(-1, irc::numeric(m));

    END_TEST;
}

bool shapes() {
    BEGIN_TEST;
    irc::message m;

    ASSERT_TRUE(irc::parse("PING :irc.example.net", &m), "no prefix");
    EXPECT_TRUE(m.prefix.empty());
    EXPECT_TRUE(m.command == "PING");
    ASSERT_EQ(1u, m.nparams);
    EXPECT_TRUE(m.params[0] == "irc.example.net");

    ASSERT_TRUE(irc::parse(":irc.example.net 001 me :Welcome to the network", &m), "numeric");
    EXPECT_EQ(1, irc::numeric(m));
    EXPECT_TRUE(m.nick == "irc.example.net", "a server prefix lands in nick");
    EXPECT_TRUE(m.user.empty());
    ASSERT_EQ(2u, m.nparams);

    ASSERT_TRUE(irc::parse(":srv 353 me = #chan :@op +voice plain", &m));
    EXPECT_EQ(353, irc::numeric(m));
    ASSERT_EQ(4u, m.nparams);
    EXPECT_TRUE(m.params[1] == "=");
    EXPECT_TRUE(m.params[3] == "@op +voice plain");

    ASSERT_TRUE(irc::parse(":a!b@c JOIN #chan", &m), "no trailing");
    ASSERT_EQ(1u, m.nparams);
    EXPECT_TRUE(m.params[0] == "#chan");

    ASSERT_TRUE(irc::parse(":a!b@c QUIT :", &m), "empty trailing");
    ASSERT_EQ(1u, m.nparams);
    EXPECT_TRUE(m.params[0].empty());

    ASSERT_TRUE(irc::parse("@time=2026-11-30T12:00:00Z;id=1 :x!y@z NICK newnick", &m), "tags");
    EXPECT_TRUE(m.nick == "x");
    EXPECT_TRUE(m.command == "NICK");
    EXPECT_TRUE(m.params[0] == "newnick");

    ASSERT_TRUE(irc::parse(":x  MODE   #c  +o   nick ", &m), "extra spaces");
    ASSERT_EQ(3u, m.nparams);
    EXPECT_TRUE(m.params[2] == "nick");

    ASSERT_TRUE(irc::parse("NICK", &m));
    EXPECT_EQ(0u, m.nparams);

    EXPECT_FALSE(irc::parse("", &m));
    EXPECT_FALSE(irc::parse(":prefix.only", &m));
    EXPECT_FALSE(irc::parse("   ", &m));

    END_TEST;
}

bool param_limit() {
    BEGIN_TEST;
    irc::message m;

    // fifteen parameters: the last one keeps the rest of the line, even without a ':'
    ASSERT_TRUE(irc::parse("CMD 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17", &m));
    ASSERT_EQ(irc::max_params, m.nparams);
    EXPECT_TRUE(m.params[13] == "14");
    EXPECT_TRUE(m.params[14] == "15 16 17");

    END_TEST;
}

bool helpers() {
    BEGIN_TEST;

    EXPECT_TRUE(irc::is_channel("#lk"));
    EXPECT_TRUE(irc::is_channel("&local"));
    EXPECT_FALSE(irc::is_channel("nick"));
    EXPECT_FALSE(irc::is_channel(""));

    EXPECT_TRUE(irc::equal_nocase("Nick", "nICK"));
    EXPECT_FALSE(irc::equal_nocase("nick", "nick2"));

    string_view cmd, args;
    ASSERT_TRUE(irc::ctcp("\x01"
                          "ACTION waves hello\x01",
                          &cmd, &args));
    EXPECT_TRUE(cmd == "ACTION");
    EXPECT_TRUE(args == "waves hello");
    ASSERT_TRUE(irc::ctcp("\x01VERSION\x01", &cmd, &args));
    EXPECT_TRUE(cmd == "VERSION");
    EXPECT_TRUE(args.empty());
    ASSERT_TRUE(irc::ctcp("\x01PING 12345", &cmd, &args), "closing \\x01 is optional");
    EXPECT_TRUE(args == "12345");
    EXPECT_FALSE(irc::ctcp("plain text", &cmd, &args));
    EXPECT_FALSE(irc::ctcp("\x01\x01", &cmd, &args));

    END_TEST;
}

bool sanitizing() {
    BEGIN_TEST;
    char out[64];

    struct {
        const char *in;
        const char *out;
    } cases[] = {
        { "plain", "plain" },
        { "\x02"
          "bold\x02 \x1funder\x0f",
          "bold under" },
        { "\x03"
          "4red\x03 \x03"
          "04,12both\x03"
          "99x",
          "red bothx" },
        { "\x03,5comma stays", ",5comma stays" },
        { "\x04"
          "ff00AAhex\x04"
          "zz",
          "hexzz" },
        { "bell\x07 esc\x1b[2J del\x7f", "bell esc[2J del" },
        { "tab\there", "tab here" },
        { "caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80",
          "caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80" },
        { "\xc2\x9b"
          "2J",
          "?"
          "?"
          "2J" }, // C1 CSI as UTF-8
        { "\x9b"
          "2J",
          "?2J" },                             // raw C1 byte
        { "\xc0\xaf \xed\xa0\x80", "?? ???" }, // overlong, surrogate
        { "cut \xe2\x82", "cut ??" },          // truncated sequence
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t n = irc::sanitize(cases[i].in, out, sizeof(out));
        bool ok = strcmp(out, cases[i].out) == 0 && n == strlen(cases[i].out);
        if (!ok) {
            unittest_printf("case %zu: got '%s'\n", i, out);
        }
        EXPECT_TRUE(ok);
    }

    // the output is capped without splitting a code point
    char small[6];
    EXPECT_EQ(4u, irc::sanitize("abcd\xe2\x82\xac", small, sizeof(small)));
    EXPECT_EQ(0, strcmp(small, "abcd"));
    EXPECT_EQ(0u, irc::sanitize("abc", small, 1));
    EXPECT_EQ(0, small[0]);

    END_TEST;
}

} // namespace

BEGIN_TEST_CASE(irc_parse_tests)
RUN_TEST(full_message)
RUN_TEST(shapes)
RUN_TEST(param_limit)
RUN_TEST(helpers)
RUN_TEST(sanitizing)
END_TEST_CASE(irc_parse_tests)
