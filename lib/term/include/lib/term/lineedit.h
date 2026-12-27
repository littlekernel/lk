/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lib/term/keys.h>
#include <lib/term/out.h>
#include <lk/compiler.h>
#include <stdbool.h>
#include <stddef.h>

/*
 * A single line editor for full-screen programs: the editing state and a renderer for one
 * row of the screen. Keys: printable text, Left/Right, Home/End, Ctrl-A/E, Backspace, Delete,
 * Ctrl-U/K (kill to start/end), Ctrl-W and Alt-Backspace (kill word), Ctrl- or Alt-Left/Right
 * and Alt-B/F (word motion), Up/Down and Ctrl-P/N (history). Text is UTF-8 and the cursor
 * moves by code point; every code point is taken to be one column wide.
 *
 * Usage:
 *
 *   static char line[256], history[2048];
 *   term_lineedit_t le;
 *   term_lineedit_init(&le, line, sizeof(line), history, sizeof(history));
 *
 *   switch (term_lineedit_key(&le, &key)) {
 *       case TERM_LINEEDIT_ENTER:
 *           do_something(term_lineedit_text(&le));
 *           term_lineedit_commit(&le);       // into history, and clear
 *           break;
 *       case TERM_LINEEDIT_CHANGED:
 *           term_lineedit_render(&le, &out, rows - 1, prompt_len, cols - prompt_len);
 *           break;
 *       case TERM_LINEEDIT_IGNORED:
 *           ... a key for the program ...
 *   }
 */

__BEGIN_CDECLS

typedef struct term_lineedit {
    char *buf; // NUL terminated
    size_t cap;
    size_t len;
    size_t cursor; // byte offset, on a code point boundary
    size_t scroll; // first column shown by the renderer

    // history: NUL terminated lines, oldest first, packed at the start of hist
    char *hist;
    size_t hist_cap;
    size_t hist_len;
    int hist_pos; // lines back from the newest while browsing, -1 when editing a new line
} term_lineedit_t;

enum term_lineedit_result {
    TERM_LINEEDIT_IGNORED, // not an editing key
    TERM_LINEEDIT_CHANGED, // the line or cursor changed (or the key was absorbed): render
    TERM_LINEEDIT_ENTER,   // Enter: the line is ready
};

// hist may be NULL with hist_cap 0 for no history.
void term_lineedit_init(term_lineedit_t *le, char *buf, size_t cap, char *hist, size_t hist_cap);

int term_lineedit_key(term_lineedit_t *le, const term_key_t *key);

static inline const char *term_lineedit_text(const term_lineedit_t *le) {
    return le->buf;
}

// Add the line to history (unless empty or the same as the newest) and clear it.
void term_lineedit_commit(term_lineedit_t *le);

// Replace the line, cursor at the end.
void term_lineedit_set(term_lineedit_t *le, const char *text);

// Draw the line into columns [col, col + width) of row, scrolled to keep the cursor in view,
// and leave the terminal's cursor on it. Uses the current attribute.
void term_lineedit_render(term_lineedit_t *le, term_out_t *o, unsigned int row, unsigned int col,
                          unsigned int width);

__END_CDECLS
