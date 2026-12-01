/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string_view>

/*
 * Scrollback for one IRC window: the most recent lines that fit in a fixed byte budget,
 * oldest dropped first, and the word wrap that lays a line out on the screen.
 *
 *   irc::scrollback sb;
 *   if (!sb.init(16384)) { ... }
 *   sb.append(irc::style::message, 6, "<nick> hello");     // the first 6 bytes are the nick
 *
 *   for (size_t pos = sb.newest(); pos != irc::scrollback::none; pos = sb.prev(pos)) {
 *       irc::scrollback::line l = sb.get(pos);
 *       ...
 *   }
 *
 * Text is stored as given; sanitize it first (irc::sanitize).
 */

namespace irc {

enum class style : uint8_t {
    normal,    // server text, numerics
    message,   // someone's message: the prefix is their nick
    own,       // our own message
    highlight, // a message mentioning our nick, or a private one
    action,    // /me
    notice,
    event, // joins, parts, mode changes
    error,
};

class scrollback {
  public:
    static constexpr size_t none = SIZE_MAX;

    struct line {
        style s;
        size_t prefix_len; // bytes of text that are the nick or other lead-in
        std::string_view text;
    };

    scrollback() = default;
    ~scrollback();
    scrollback(const scrollback &) = delete;
    scrollback &operator=(const scrollback &) = delete;

    // Allocate the buffer. A line longer than half of it is cut short.
    bool init(size_t capacity);

    void append(style s, size_t prefix_len, std::string_view text);

    size_t count() const { return count_; }

    // Positions of lines, none past either end.
    size_t oldest() const { return count_ ? 0 : none; }
    size_t newest() const { return count_ ? newest_ : none; }
    size_t next(size_t pos) const;
    size_t prev(size_t pos) const;

    line get(size_t pos) const;

  private:
    void drop_oldest(size_t need);

    char *buf_ = nullptr;
    size_t cap_ = 0;
    size_t used_ = 0;
    size_t newest_ = 0;
    size_t count_ = 0;
};

/*
 * Word wrap. A line's first row has the full width; later rows are indented by the width of
 * its prefix (unless that is half the width or more), so wrapped text lines up after the nick.
 * Rows break after the last space that fits, or mid-word when a word is wider than the row.
 * Columns are code points.
 */
struct wrap_layout {
    size_t width;
    size_t indent; // for rows after the first

    wrap_layout(size_t width, std::string_view text, size_t prefix_len);
};

// The row of text starting at byte start: returns its end, and in *next where the following
// row starts (spaces at a break are skipped), or text.size() when this was the last row.
size_t wrap_row(const wrap_layout &w, std::string_view text, size_t start, bool first,
                size_t *next);

// How many rows a line takes.
size_t wrap_rows(const wrap_layout &w, std::string_view text);

// Columns (code points) in text.
size_t columns(std::string_view text);

} // namespace irc
