/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include "client.h"

#include <stdio.h>
#include <string.h>

/*
 * Drawing. Everything goes through out_ and reaches the terminal in one write per frame
 * (render_frame). The text area is the terminal's scroll region, so a line arriving in the
 * window on screen is shown by scrolling the region and drawing just that line; anything
 * else (a window switch, paging, a burst of more lines than fit) redraws the area.
 */

namespace irc {

namespace {

using std::string_view;

constexpr term_attr_t bar_attr = TERM_ATTR(TERM_COLOR_WHITE, TERM_COLOR_BLUE, 0);

char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

// a nick's colour, the same every time it appears
term_attr_t nick_attr(string_view prefix) {
    static const uint8_t colours[] = {
        TERM_COLOR_GREEN,
        TERM_COLOR_CYAN,
        TERM_COLOR_MAGENTA,
        TERM_COLOR_YELLOW,
        TERM_COLOR_BRIGHT + TERM_COLOR_GREEN,
        TERM_COLOR_BRIGHT + TERM_COLOR_CYAN,
        TERM_COLOR_BRIGHT + TERM_COLOR_BLUE,
        TERM_COLOR_BRIGHT + TERM_COLOR_RED,
    };
    uint32_t h = 0;
    for (char c : prefix) {
        if (c != '<' && c != '>' && c != ' ' && c != '*' && c != '-') {
            h = h * 31 + (uint8_t)lower(c);
        }
    }
    return TERM_ATTR(colours[h % sizeof(colours)], TERM_COLOR_DEFAULT, 0);
}

void line_attrs(const scrollback::line &l, term_attr_t *prefix, term_attr_t *text) {
    const string_view p = l.text.substr(0, l.prefix_len);
    *prefix = *text = TERM_ATTR_DEFAULT;
    switch (l.s) {
        case style::normal:
            break;
        case style::message:
            *prefix = nick_attr(p);
            break;
        case style::own:
            *prefix = TERM_ATTR(TERM_COLOR_DEFAULT, TERM_COLOR_DEFAULT, TERM_ATTR_BOLD);
            break;
        case style::highlight:
            *prefix = TERM_ATTR(TERM_COLOR_BRIGHT + TERM_COLOR_YELLOW, TERM_COLOR_DEFAULT,
                                TERM_ATTR_BOLD);
            *text = TERM_ATTR(TERM_COLOR_DEFAULT, TERM_COLOR_DEFAULT, TERM_ATTR_BOLD);
            break;
        case style::action:
            *prefix = TERM_ATTR(TERM_COLOR_MAGENTA, TERM_COLOR_DEFAULT, 0);
            break;
        case style::notice:
            *prefix = TERM_ATTR(TERM_COLOR_BRIGHT + TERM_COLOR_MAGENTA, TERM_COLOR_DEFAULT, 0);
            break;
        case style::event:
            *prefix = *text = TERM_ATTR(TERM_COLOR_CYAN, TERM_COLOR_DEFAULT, 0);
            break;
        case style::error:
            *prefix = *text = TERM_ATTR(TERM_COLOR_BRIGHT + TERM_COLOR_RED, TERM_COLOR_DEFAULT, 0);
            break;
    }
}

// write text, no more than *avail columns of it, and take what was used off *avail
void put_clipped(term_out_t *o, string_view s, size_t *avail) {
    size_t end = 0;
    size_t cols = 0;
    while (end < s.size() && cols < *avail) {
        end++;
        while (end < s.size() && ((uint8_t)s[end] & 0xc0) == 0x80) {
            end++;
        }
        cols++;
    }
    term_out_write(o, s.data(), end);
    *avail -= cols;
}

// Names from the network (nicks, channels) and anything built from them go through sanitize()
// on the way to the terminal, like the scrollback text does.
void put_safe(term_out_t *o, string_view s, size_t *avail) {
    char buf[name_len + 64];
    size_t n = sanitize(s, buf, sizeof(buf));
    put_clipped(o, string_view(buf, n), avail);
}

void put_spaces(term_out_t *o, size_t n) {
    static const char spaces[] = "                                ";
    while (n > 0) {
        size_t k = n < sizeof(spaces) - 1 ? n : sizeof(spaces) - 1;
        term_out_write(o, spaces, k);
        n -= k;
    }
}

} // namespace

size_t client::line_rows(const scrollback::line &l) const {
    wrap_layout w(cols_, l.text, l.prefix_len);
    return wrap_rows(w, l.text);
}

size_t client::step_back(window *w, rowpos *p, size_t n) const {
    size_t done = 0;
    while (done < n) {
        if (p->row > 0) {
            p->row--;
        } else {
            size_t prev = w->sb.prev(p->line);
            if (prev == scrollback::none) {
                break;
            }
            p->line = prev;
            p->row = line_rows(w->sb.get(prev)) - 1;
        }
        done++;
    }
    return done;
}

void client::draw_row(unsigned int y, const scrollback::line &l, size_t row) {
    wrap_layout w(cols_, l.text, l.prefix_len);
    size_t pos = 0;
    size_t end = 0;
    for (size_t r = 0;; r++) {
        size_t next;
        end = wrap_row(w, l.text, pos, r == 0, &next);
        if (r == row || next >= l.text.size()) {
            break;
        }
        pos = next;
    }

    term_attr_t pattr, tattr;
    line_attrs(l, &pattr, &tattr);

    term_out_move(&out_, y, 0);
    size_t avail = cols_;
    if (row > 0) {
        term_out_attr(&out_, TERM_ATTR_DEFAULT);
        put_spaces(&out_, w.indent);
        avail -= w.indent;
    }
    if (pos < l.prefix_len) {
        size_t pend = end < l.prefix_len ? end : l.prefix_len;
        term_out_attr(&out_, pattr);
        put_clipped(&out_, l.text.substr(pos, pend - pos), &avail);
    }
    if (end > l.prefix_len) {
        size_t tstart = pos > l.prefix_len ? pos : l.prefix_len;
        term_out_attr(&out_, tattr);
        put_clipped(&out_, l.text.substr(tstart, end - tstart), &avail);
    }
    term_out_attr(&out_, TERM_ATTR_DEFAULT);
    if (avail > 0) {
        term_out_clear_eol(&out_);
    }
}

void client::draw_text() {
    window *w = current();
    const size_t n = text_rows();
    size_t blank = n;
    rowpos top = {};
    rowpos bottom = {};

    if (w->sb.count() > 0) {
        // the bottom row on screen is w->scroll rows back from the newest; the top one is
        // n - 1 rows above that, or the oldest row there is when there are fewer
        size_t above = 0;
        for (int pass = 0; pass < 2; pass++) {
            const size_t newest = w->sb.newest();
            bottom = { newest, line_rows(w->sb.get(newest)) - 1 };
            w->scroll = step_back(w, &bottom, w->scroll);
            top = bottom;
            above = step_back(w, &top, n - 1);
            if (above == n - 1 || w->scroll == 0) {
                break;
            }
            // scrolled past the oldest line: come back down until it is at the top
            size_t short_by = n - 1 - above;
            w->scroll = w->scroll > short_by ? w->scroll - short_by : 0;
        }
        blank = n - 1 - above;
    } else {
        w->scroll = 0; // or the first lines to arrive would count as scrolled back
    }

    term_out_attr(&out_, TERM_ATTR_DEFAULT);
    for (size_t y = 0; y < blank; y++) {
        term_out_move(&out_, 1 + y, 0);
        term_out_clear_eol(&out_);
    }
    if (blank < n) {
        rowpos p = top;
        for (size_t y = blank; y < n; y++) {
            const scrollback::line l = w->sb.get(p.line);
            draw_row(1 + y, l, p.row);
            if (p.line == bottom.line && p.row == bottom.row) {
                break;
            }
            if (p.row + 1 < line_rows(l)) {
                p.row++;
            } else {
                p.line = w->sb.next(p.line);
                p.row = 0;
            }
        }
    }
    need_status_ = true; // the "more" marker follows the scroll position
}

void client::live_append(window *w, const scrollback::line &l) {
    if (need_full_ || need_text_) {
        return; // the whole area is about to be drawn anyway
    }
    const size_t r = line_rows(l);
    if (frame_rows_ + r > text_rows()) {
        need_text_ = true; // a burst: one redraw instead of scrolling it all through
        return;
    }
    frame_rows_ += r;
    const unsigned int bottom = rows_ - 3;
    term_out_attr(&out_, TERM_ATTR_DEFAULT);
    for (size_t i = 0; i < r; i++) {
        term_out_move(&out_, bottom, 0);
        term_out_index(&out_);
        draw_row(bottom, l, i);
    }
    need_input_ = true; // put the cursor back
}

void client::draw_topic() {
    window *w = current();
    term_out_move(&out_, 0, 0);
    term_out_attr(&out_, bar_attr);
    size_t avail = cols_;
    put_clipped(&out_, " ", &avail);
    if (w == status()) {
        char buf[name_len + 48];
        snprintf(buf, sizeof(buf), "LK IRC: %s port %u", server_name_, cfg_.port);
        put_safe(&out_, buf, &avail);
    } else if (w->topic[0]) {
        put_clipped(&out_, w->topic, &avail); // sanitized when it arrived
    } else {
        put_safe(&out_, w->name, &avail);
    }
    put_spaces(&out_, avail);
    term_out_attr(&out_, TERM_ATTR_DEFAULT);
}

void client::draw_status() {
    window *w = current();
    term_out_move(&out_, rows_ - 2, 0);
    term_out_attr(&out_, bar_attr);
    size_t avail = cols_;
    char buf[name_len + 16];

    snprintf(buf, sizeof(buf), " [%s]", nick_);
    put_safe(&out_, buf, &avail);
    snprintf(buf, sizeof(buf), " [%zu:%s]", cur_ + 1, w->name[0] ? w->name : "status");
    put_safe(&out_, buf, &avail);
    if (!connected()) {
        put_clipped(&out_, " [disconnected]", &avail);
    }

    bool any = false;
    for (size_t i = 0; i < nwin_; i++) {
        const uint8_t a = win_[i]->activity;
        if (a == act_none || i == cur_) {
            continue;
        }
        term_out_attr(&out_, bar_attr);
        put_clipped(&out_, any ? "," : " [Act: ", &avail);
        any = true;
        term_attr_t attr = bar_attr;
        if (a == act_message) {
            attr = TERM_ATTR(TERM_COLOR_BRIGHT + TERM_COLOR_WHITE, TERM_COLOR_BLUE, TERM_ATTR_BOLD);
        } else if (a == act_highlight) {
            attr =
                TERM_ATTR(TERM_COLOR_BRIGHT + TERM_COLOR_MAGENTA, TERM_COLOR_BLUE, TERM_ATTR_BOLD);
        }
        term_out_attr(&out_, attr);
        snprintf(buf, sizeof(buf), "%zu", i + 1);
        put_clipped(&out_, buf, &avail);
    }
    term_out_attr(&out_, bar_attr);
    if (any) {
        put_clipped(&out_, "]", &avail);
    }
    if (w->scroll > 0) {
        put_clipped(&out_, " -- more --", &avail);
    }
    put_spaces(&out_, avail);
    term_out_attr(&out_, TERM_ATTR_DEFAULT);
}

void client::draw_input() {
    window *w = current();
    char prompt[name_len + 4];
    snprintf(prompt, sizeof(prompt), "[%s] ", w->name[0] ? w->name : "status");

    term_out_attr(&out_, TERM_ATTR_DEFAULT);
    term_out_move(&out_, rows_ - 1, 0);
    size_t avail = cols_ / 2;
    put_safe(&out_, prompt, &avail);
    const unsigned int pcols = cols_ / 2 - (unsigned int)avail;
    term_lineedit_render(&edit_, &out_, rows_ - 1, pcols, cols_ - pcols);
}

void client::redraw_all() {
    term_out_invalidate(&out_);
    term_out_attr(&out_, TERM_ATTR_DEFAULT);
    term_out_scroll_region(&out_, 1, rows_ - 3);
    term_out_clear_screen(&out_);
    draw_topic();
    draw_text();
    draw_status();
    draw_input();
}

void client::scroll_page(int dir) {
    window *w = current();
    const size_t step = text_rows() / 2 > 0 ? text_rows() / 2 : 1;
    if (dir > 0) {
        w->scroll += step;
    } else {
        w->scroll = w->scroll > step ? w->scroll - step : 0;
    }
    need_text_ = need_status_ = need_input_ = true;
}

void client::render_frame() {
    if (sized_) {
        if (need_full_) {
            redraw_all();
        } else {
            if (need_text_) {
                draw_text();
            }
            if (need_topic_) {
                draw_topic();
            }
            if (need_status_) {
                draw_status();
            }
            if (need_text_ || need_topic_ || need_status_ || need_input_) {
                draw_input(); // leaves the cursor in the input line
            }
        }
        need_full_ = need_text_ = need_topic_ = need_status_ = need_input_ = false;
    }
    frame_rows_ = 0;
    term_out_flush(&out_);
}

} // namespace irc
