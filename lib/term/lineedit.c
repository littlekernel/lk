/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/term/lineedit.h>

#include <string.h>

static bool is_cont(char c) {
    return ((uint8_t)c & 0xc0) == 0x80;
}

static bool is_space(char c) {
    return c == ' ' || c == '\t';
}

// columns between two byte offsets
static size_t columns(const char *s, size_t from, size_t to) {
    size_t n = 0;
    for (size_t i = from; i < to; i++) {
        n += !is_cont(s[i]);
    }
    return n;
}

static size_t prev_char(const term_lineedit_t *le, size_t pos) {
    if (pos > 0) {
        pos--;
    }
    while (pos > 0 && is_cont(le->buf[pos])) {
        pos--;
    }
    return pos;
}

static size_t next_char(const term_lineedit_t *le, size_t pos) {
    if (pos < le->len) {
        pos++;
    }
    while (pos < le->len && is_cont(le->buf[pos])) {
        pos++;
    }
    return pos;
}

static size_t prev_word(const term_lineedit_t *le, size_t pos) {
    while (pos > 0 && is_space(le->buf[pos - 1])) {
        pos--;
    }
    while (pos > 0 && !is_space(le->buf[pos - 1])) {
        pos--;
    }
    return pos;
}

static size_t next_word(const term_lineedit_t *le, size_t pos) {
    while (pos < le->len && is_space(le->buf[pos])) {
        pos++;
    }
    while (pos < le->len && !is_space(le->buf[pos])) {
        pos++;
    }
    return pos;
}

// remove bytes [from, to)
static void cut(term_lineedit_t *le, size_t from, size_t to) {
    memmove(le->buf + from, le->buf + to, le->len - to + 1);
    le->len -= to - from;
    le->cursor = from;
}

// how many continuation bytes follow this lead byte
static size_t cont_len(uint8_t lead) {
    return lead >= 0xf0 ? 3 : (lead >= 0xe0 ? 2 : (lead >= 0xc0 ? 1 : 0));
}

// Whether the character before the cursor is still short of the continuation bytes its lead
// byte promises.
static bool wants_cont(const term_lineedit_t *le) {
    size_t pos = le->cursor;
    size_t have = 0;
    while (pos > 0 && is_cont(le->buf[pos - 1])) {
        pos--;
        have++;
    }
    return pos > 0 && have < cont_len((uint8_t)le->buf[pos - 1]);
}

static void insert(term_lineedit_t *le, char c) {
    if (le->len + 1 + cont_len((uint8_t)c) >= le->cap) {
        return; // a whole character or nothing
    }
    if (is_cont(c) && !wants_cont(le)) {
        // a stray one (a Latin-1 terminal) takes a column on the screen but counts for none
        // here, which would put the cursor in the wrong place
        return;
    }
    memmove(le->buf + le->cursor + 1, le->buf + le->cursor, le->len - le->cursor + 1);
    le->buf[le->cursor++] = c;
    le->len++;
}

void term_lineedit_set(term_lineedit_t *le, const char *text) {
    size_t n = strlen(text);
    if (n >= le->cap) {
        n = le->cap - 1;
        while (n > 0 && is_cont(text[n])) {
            n--; // don't keep half a code point
        }
    }
    memcpy(le->buf, text, n);
    le->buf[n] = 0;
    le->len = le->cursor = n;
}

void term_lineedit_init(term_lineedit_t *le, char *buf, size_t cap, char *hist, size_t hist_cap) {
    le->buf = buf;
    le->cap = cap;
    le->buf[0] = 0;
    le->len = le->cursor = le->scroll = 0;
    le->hist = hist;
    le->hist_cap = hist_cap;
    le->hist_len = 0;
    le->hist_pos = -1;
}

// the history line n back from the newest (0 is the newest), or NULL
static const char *hist_line(const term_lineedit_t *le, int n) {
    size_t end = le->hist_len; // one past the NUL of the line being looked at
    while (end > 0) {
        size_t start = end - 1;
        while (start > 0 && le->hist[start - 1] != 0) {
            start--;
        }
        if (n-- == 0) {
            return le->hist + start;
        }
        end = start;
    }
    return NULL;
}

static bool hist_browse(term_lineedit_t *le, int dir) {
    int pos = le->hist_pos + dir;
    if (pos < -1) {
        return false;
    }
    if (pos == -1) {
        le->hist_pos = -1;
        term_lineedit_set(le, "");
        return true;
    }
    const char *line = hist_line(le, pos);
    if (!line) {
        return false;
    }
    le->hist_pos = pos;
    term_lineedit_set(le, line);
    return true;
}

void term_lineedit_commit(term_lineedit_t *le) {
    size_t n = le->len + 1;
    const char *newest = hist_line(le, 0);
    if (le->len > 0 && n <= le->hist_cap && !(newest && strcmp(newest, le->buf) == 0)) {
        // drop the oldest lines until it fits
        size_t drop = 0;
        while (le->hist_len - drop + n > le->hist_cap) {
            drop += strlen(le->hist + drop) + 1;
        }
        memmove(le->hist, le->hist + drop, le->hist_len - drop);
        le->hist_len -= drop;
        memcpy(le->hist + le->hist_len, le->buf, n);
        le->hist_len += n;
    }
    le->hist_pos = -1;
    term_lineedit_set(le, "");
}

int term_lineedit_key(term_lineedit_t *le, const term_key_t *key) {
    const unsigned int mods = key->mods;
    const bool alt = mods & TERM_MOD_ALT;
    const bool ctrl = mods & TERM_MOD_CTRL;

    switch (key->code) {
        case TERM_KEY_ENTER:
            return mods ? TERM_LINEEDIT_IGNORED : TERM_LINEEDIT_ENTER;
        case TERM_KEY_LEFT:
            le->cursor = (alt || ctrl) ? prev_word(le, le->cursor) : prev_char(le, le->cursor);
            return TERM_LINEEDIT_CHANGED;
        case TERM_KEY_RIGHT:
            le->cursor = (alt || ctrl) ? next_word(le, le->cursor) : next_char(le, le->cursor);
            return TERM_LINEEDIT_CHANGED;
        case TERM_KEY_HOME:
            le->cursor = 0;
            return TERM_LINEEDIT_CHANGED;
        case TERM_KEY_END:
            le->cursor = le->len;
            return TERM_LINEEDIT_CHANGED;
        case TERM_KEY_BACKSPACE:
            if (alt || ctrl) {
                cut(le, prev_word(le, le->cursor), le->cursor);
            } else {
                cut(le, prev_char(le, le->cursor), le->cursor);
            }
            return TERM_LINEEDIT_CHANGED;
        case TERM_KEY_DELETE:
            cut(le, le->cursor, next_char(le, le->cursor));
            return TERM_LINEEDIT_CHANGED;
        case TERM_KEY_UP:
        case TERM_KEY_DOWN:
            if (mods) {
                return TERM_LINEEDIT_IGNORED;
            }
            hist_browse(le, key->code == TERM_KEY_UP ? 1 : -1);
            return TERM_LINEEDIT_CHANGED;
        case TERM_KEY_CHAR:
            break;
        default:
            return TERM_LINEEDIT_IGNORED;
    }

    if (mods == 0) {
        insert(le, (char)key->ch);
        return TERM_LINEEDIT_CHANGED;
    }

    if (mods == TERM_MOD_CTRL) {
        switch (key->ch) {
            case 'a':
                le->cursor = 0;
                return TERM_LINEEDIT_CHANGED;
            case 'e':
                le->cursor = le->len;
                return TERM_LINEEDIT_CHANGED;
            case 'b':
                le->cursor = prev_char(le, le->cursor);
                return TERM_LINEEDIT_CHANGED;
            case 'f':
                le->cursor = next_char(le, le->cursor);
                return TERM_LINEEDIT_CHANGED;
            case 'd':
                cut(le, le->cursor, next_char(le, le->cursor));
                return TERM_LINEEDIT_CHANGED;
            case 'u':
                cut(le, 0, le->cursor);
                return TERM_LINEEDIT_CHANGED;
            case 'k':
                cut(le, le->cursor, le->len);
                return TERM_LINEEDIT_CHANGED;
            case 'w':
                cut(le, prev_word(le, le->cursor), le->cursor);
                return TERM_LINEEDIT_CHANGED;
            case 'p':
                hist_browse(le, 1);
                return TERM_LINEEDIT_CHANGED;
            case 'n':
                hist_browse(le, -1);
                return TERM_LINEEDIT_CHANGED;
        }
        return TERM_LINEEDIT_IGNORED;
    }

    if (mods == TERM_MOD_ALT) {
        switch (key->ch) {
            case 'b':
                le->cursor = prev_word(le, le->cursor);
                return TERM_LINEEDIT_CHANGED;
            case 'f':
                le->cursor = next_word(le, le->cursor);
                return TERM_LINEEDIT_CHANGED;
            case 'd':
                cut(le, le->cursor, next_word(le, le->cursor));
                return TERM_LINEEDIT_CHANGED;
        }
    }
    return TERM_LINEEDIT_IGNORED;
}

void term_lineedit_render(term_lineedit_t *le, term_out_t *o, unsigned int row, unsigned int col,
                          unsigned int width) {
    if (width == 0) {
        return;
    }

    // keep the cursor column in [scroll, scroll + width), with a little context when
    // scrolling left
    const size_t cursor_col = columns(le->buf, 0, le->cursor);
    if (cursor_col < le->scroll) {
        le->scroll = cursor_col > width / 4 ? cursor_col - width / 4 : 0;
    } else if (cursor_col >= le->scroll + width) {
        le->scroll = cursor_col - width + 1;
    }

    // byte range of the visible columns
    size_t start = 0;
    for (size_t c = 0; c < le->scroll && start < le->len; c++) {
        start = next_char(le, start);
    }
    size_t end = start;
    for (size_t c = 0; c < width && end < le->len; c++) {
        end = next_char(le, end);
    }

    term_out_move(o, row, col);
    term_out_write(o, le->buf + start, end - start);
    const size_t shown = columns(le->buf, start, end);
    term_out_erase_chars(o, width - (unsigned int)shown); // no further: the row may go on
    term_out_move(o, row, col + (unsigned int)(cursor_col - le->scroll));
}
