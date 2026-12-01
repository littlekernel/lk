/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <app/irc/parse.h>

#include <stdint.h>

namespace irc {

namespace {

// the next space separated word; leading spaces are skipped first
std::string_view next_word(std::string_view *s) {
    while (!s->empty() && s->front() == ' ') {
        s->remove_prefix(1);
    }
    size_t end = s->find(' ');
    if (end == std::string_view::npos) {
        end = s->size();
    }
    std::string_view word = s->substr(0, end);
    s->remove_prefix(end);
    return word;
}

void split_prefix(message *m) {
    std::string_view p = m->prefix;
    size_t at = p.find('@');
    if (at != std::string_view::npos) {
        m->host = p.substr(at + 1);
        p = p.substr(0, at);
    }
    size_t bang = p.find('!');
    if (bang != std::string_view::npos) {
        m->user = p.substr(bang + 1);
        p = p.substr(0, bang);
    }
    m->nick = p;
}

char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

// the length of a well formed UTF-8 sequence at s, or 0
size_t utf8_len(std::string_view s) {
    const uint8_t c = (uint8_t)s[0];
    size_t n;
    uint32_t min;
    if (c < 0x80) {
        return 1;
    } else if (c >= 0xc2 && c <= 0xdf) {
        n = 2;
        min = 0x80;
    } else if (c >= 0xe0 && c <= 0xef) {
        n = 3;
        min = 0x800;
    } else if (c >= 0xf0 && c <= 0xf4) {
        n = 4;
        min = 0x10000;
    } else {
        return 0;
    }
    if (s.size() < n) {
        return 0;
    }
    uint32_t cp = c & (0x7f >> n);
    for (size_t i = 1; i < n; i++) {
        const uint8_t b = (uint8_t)s[i];
        if ((b & 0xc0) != 0x80) {
            return 0;
        }
        cp = (cp << 6) | (b & 0x3f);
    }
    if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
        return 0; // overlong, out of range or a surrogate
    }
    if (cp >= 0x80 && cp <= 0x9f) {
        return 0; // C1 controls, which a terminal may act on
    }
    return n;
}

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

bool is_hex(char c) {
    return is_digit(c) || (lower(c) >= 'a' && lower(c) <= 'f');
}

// mIRC formatting: the length of the code at s, 0 if there is none
size_t format_len(std::string_view s) {
    switch (s[0]) {
        case 0x02: // bold
        case 0x0f: // reset
        case 0x11: // monospace
        case 0x16: // reverse
        case 0x1d: // italic
        case 0x1e: // strikethrough
        case 0x1f: // underline
            return 1;
        case 0x03: { // colour: ^C[fg[,bg]], one or two digits each
            size_t i = 1;
            for (size_t d = 0; d < 2 && i < s.size() && is_digit(s[i]); d++) {
                i++;
            }
            if (i > 1 && i + 1 < s.size() && s[i] == ',' && is_digit(s[i + 1])) {
                i += 2;
                if (i < s.size() && is_digit(s[i])) {
                    i++;
                }
            }
            return i;
        }
        case 0x04: { // hex colour: ^D[RRGGBB[,RRGGBB]]
            size_t i = 1;
            auto hex6 = [&](size_t at) {
                if (at + 6 > s.size()) {
                    return false;
                }
                for (size_t k = 0; k < 6; k++) {
                    if (!is_hex(s[at + k])) {
                        return false;
                    }
                }
                return true;
            };
            if (hex6(i)) {
                i += 6;
                if (i < s.size() && s[i] == ',' && hex6(i + 1)) {
                    i += 7;
                }
            }
            return i;
        }
    }
    return 0;
}

} // namespace

bool parse(std::string_view line, message *m) {
    *m = message{};

    if (line.starts_with('@')) {
        next_word(&line); // IRCv3 tags
    }
    while (!line.empty() && line.front() == ' ') {
        line.remove_prefix(1);
    }
    if (line.starts_with(':')) {
        line.remove_prefix(1);
        m->prefix = next_word(&line);
        split_prefix(m);
    }

    m->command = next_word(&line);
    if (m->command.empty()) {
        return false;
    }

    while (m->nparams < max_params) {
        while (!line.empty() && line.front() == ' ') {
            line.remove_prefix(1);
        }
        if (line.empty()) {
            break;
        }
        if (line.front() == ':' || m->nparams == max_params - 1) {
            // the trailing parameter runs to the end of the line, spaces and all
            if (line.front() == ':') {
                line.remove_prefix(1);
            }
            m->params[m->nparams++] = line;
            break;
        }
        m->params[m->nparams++] = next_word(&line);
    }
    return true;
}

int numeric(const message &m) {
    if (m.command.size() != 3 || !is_digit(m.command[0]) || !is_digit(m.command[1]) ||
        !is_digit(m.command[2])) {
        return -1;
    }
    return (m.command[0] - '0') * 100 + (m.command[1] - '0') * 10 + (m.command[2] - '0');
}

bool is_channel(std::string_view target) {
    if (target.empty()) {
        return false;
    }
    switch (target.front()) {
        case '#':
        case '&':
        case '+':
        case '!':
            return true;
    }
    return false;
}

bool equal_nocase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); i++) {
        if (lower(a[i]) != lower(b[i])) {
            return false;
        }
    }
    return true;
}

bool ctcp(std::string_view text, std::string_view *command, std::string_view *args) {
    if (text.size() < 2 || text.front() != '\x01') {
        return false;
    }
    text.remove_prefix(1);
    if (text.back() == '\x01') {
        text.remove_suffix(1);
    }
    size_t sp = text.find(' ');
    if (sp == std::string_view::npos) {
        *command = text;
        *args = std::string_view();
    } else {
        *command = text.substr(0, sp);
        *args = text.substr(sp + 1);
    }
    return !command->empty();
}

size_t sanitize(std::string_view text, char *out, size_t cap) {
    if (cap == 0) {
        return 0;
    }
    size_t n = 0;
    while (!text.empty()) {
        size_t skip = format_len(text);
        if (skip) {
            text.remove_prefix(skip);
            continue;
        }
        const uint8_t c = (uint8_t)text.front();
        if (c < 0x20 || c == 0x7f) {
            // a tab reads as a space; every other control is dropped
            if (c == '\t' && n + 1 < cap) {
                out[n++] = ' ';
            }
            text.remove_prefix(1);
            continue;
        }
        size_t len = utf8_len(text);
        const char *src = text.data();
        if (len == 0) {
            src = "?";
            len = 1;
            text.remove_prefix(1);
        } else {
            text.remove_prefix(len);
        }
        if (n + len >= cap) {
            break;
        }
        for (size_t i = 0; i < len; i++) {
            out[n++] = src[i];
        }
    }
    out[n] = 0;
    return n;
}

} // namespace irc
