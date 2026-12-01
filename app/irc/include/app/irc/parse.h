/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <stddef.h>
#include <string_view>

/*
 * IRC protocol text handling for app/irc: no state, no allocation.
 *
 *   irc::message m;
 *   if (irc::parse(line, &m)) {             // one line, CR LF already stripped
 *       if (m.command == "PRIVMSG" && m.nparams == 2) {
 *           ... m.nick sent m.params[1] to m.params[0] ...
 *       }
 *   }
 *
 *   char clean[512];
 *   size_t n = irc::sanitize(m.params[1], clean, sizeof(clean));   // safe to print
 */

namespace irc {

// RFC 2812 allows 15 parameters, the trailing one included
constexpr size_t max_params = 15;

struct message {
    std::string_view prefix; // the whole prefix, without the ':'
    std::string_view nick;   // the prefix split as nick!user@host; a server name lands in nick
    std::string_view user;
    std::string_view host;
    std::string_view command; // as sent: a word or a three digit numeric
    std::string_view params[max_params];
    size_t nparams;
};

// Split one line. IRCv3 message tags are skipped. Returns false when there is no command.
bool parse(std::string_view line, message *m);

// The three digit numeric of a reply, or -1 for a word command.
int numeric(const message &m);

// Whether a target names a channel rather than a nick.
bool is_channel(std::string_view target);

// ASCII case-insensitive equality, which is what nick and channel comparisons need here.
bool equal_nocase(std::string_view a, std::string_view b);

// A CTCP request or reply (\x01COMMAND args\x01) inside a message, the closing \x01 optional.
bool ctcp(std::string_view text, std::string_view *command, std::string_view *args);

// Copy text for display into out (NUL terminated, returns its length): mIRC formatting codes
// and control characters are removed, and anything that is not well formed UTF-8, or that
// encodes a C1 control, becomes '?'. Whole code points only, so the result can't end mid
// character.
size_t sanitize(std::string_view text, char *out, size_t cap);

} // namespace irc
