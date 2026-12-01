/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <app/irc/scrollback.h>

#include <new>
#include <string.h>

/*
 * Lines are packed oldest first in one buffer, each as
 *
 *   u16 length, u8 style, u8 prefix length, text, u16 length
 *
 * so they can be walked in both directions. When the buffer fills, at least a quarter of it is
 * freed at once from the front and the rest moved down, which keeps the copying to a few
 * times the buffer size per buffer's worth of lines.
 */

namespace irc {

namespace {

constexpr size_t header = 4;
constexpr size_t trailer = 2;
constexpr size_t overhead = header + trailer;

uint16_t load16(const char *p) {
    uint16_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

void store16(char *p, uint16_t v) {
    memcpy(p, &v, sizeof(v));
}

bool is_cont(char c) {
    return ((uint8_t)c & 0xc0) == 0x80;
}

} // namespace

scrollback::~scrollback() {
    delete[] buf_;
}

bool scrollback::init(size_t capacity) {
    delete[] buf_;
    buf_ = new (std::nothrow) char[capacity];
    cap_ = buf_ ? capacity : 0;
    used_ = newest_ = count_ = 0;
    return buf_ != nullptr;
}

void scrollback::drop_oldest(size_t need) {
    size_t drop = 0;
    size_t dropped = 0;
    while (dropped < count_ && (cap_ - used_ + drop < need || drop < cap_ / 4)) {
        drop += load16(buf_ + drop) + overhead;
        dropped++;
    }
    memmove(buf_, buf_ + drop, used_ - drop);
    used_ -= drop;
    count_ -= dropped;
    newest_ = count_ ? newest_ - drop : 0;
}

void scrollback::append(style s, size_t prefix_len, std::string_view text) {
    if (!buf_) {
        return;
    }
    size_t len = text.size();
    const size_t max = cap_ / 2 > overhead ? cap_ / 2 - overhead : 0;
    if (len > 0xffff) {
        len = 0xffff;
    }
    if (len > max) {
        len = max;
    }
    while (len > 0 && len < text.size() && is_cont(text[len])) {
        len--; // whole code points only
    }
    if (prefix_len > len) {
        prefix_len = len;
    }
    if (prefix_len > 0xff) {
        prefix_len = 0;
    }

    const size_t need = len + overhead;
    if (cap_ - used_ < need) {
        drop_oldest(need);
    }

    char *p = buf_ + used_;
    store16(p, (uint16_t)len);
    p[2] = (char)s;
    p[3] = (char)prefix_len;
    memcpy(p + header, text.data(), len);
    store16(p + header + len, (uint16_t)len);
    newest_ = used_;
    used_ += need;
    count_++;
}

size_t scrollback::next(size_t pos) const {
    if (pos == none || pos >= newest_) {
        return none;
    }
    return pos + load16(buf_ + pos) + overhead;
}

size_t scrollback::prev(size_t pos) const {
    if (pos == none || pos == 0) {
        return none;
    }
    return pos - load16(buf_ + pos - trailer) - overhead;
}

scrollback::line scrollback::get(size_t pos) const {
    const char *p = buf_ + pos;
    return line{ (style)p[2], (uint8_t)p[3], std::string_view(p + header, load16(p)) };
}

size_t columns(std::string_view text) {
    size_t n = 0;
    for (char c : text) {
        n += !is_cont(c);
    }
    return n;
}

wrap_layout::wrap_layout(size_t w, std::string_view text, size_t prefix_len)
    : width(w ? w : 1), indent(0) {
    size_t cols = columns(text.substr(0, prefix_len < text.size() ? prefix_len : text.size()));
    if (cols * 2 < width) {
        indent = cols;
    }
}

size_t wrap_row(const wrap_layout &w, std::string_view text, size_t start, bool first,
                size_t *next) {
    const size_t avail = first ? w.width : w.width - w.indent;

    // the end of avail columns, and the last space seen before it
    size_t end = start;
    size_t cols = 0;
    size_t last_space = SIZE_MAX;
    while (end < text.size() && cols < avail) {
        if (text[end] == ' ') {
            last_space = end;
        }
        end++;
        while (end < text.size() && is_cont(text[end])) {
            end++;
        }
        cols++;
    }

    if (end < text.size() && text[end] != ' ' && last_space != SIZE_MAX && last_space > start) {
        end = last_space; // break at a space rather than mid-word
    }

    size_t n = end;
    while (n < text.size() && text[n] == ' ') {
        n++;
    }
    *next = n;
    return end;
}

size_t wrap_rows(const wrap_layout &w, std::string_view text) {
    size_t rows = 0;
    size_t pos = 0;
    do {
        size_t next;
        wrap_row(w, text, pos, rows == 0, &next);
        pos = next;
        rows++;
    } while (pos < text.size());
    return rows;
}

} // namespace irc
