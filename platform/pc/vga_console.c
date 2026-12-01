/*
 * Copyright (c) 2009 Corey Tabaka
 * Copyright (c) 2016 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <arch/x86.h>
#include <assert.h>
#include <lib/term/attr.h>
#include <platform/pc.h>
#include <platform/vga_console.h>
#include <string.h>

/*
 * 80x25 text mode console.
 *
 * Under a hypervisor every access to text memory and every CRTC port write is a
 * trap, so the console never reads text memory back and keeps writes to a
 * minimum: the screen contents live in a RAM copy, scrolling the whole screen moves
 * the CRTC start address down through the 32KB text window instead of copying the
 * screen, and only the newly exposed row is written. When the window runs out the
 * screen is rewritten from the RAM copy at the top of the window. Scrolling part of
 * the screen moves the rows in the RAM copy and rewrites that part. The hardware
 * cursor follows at each newline and when vga_console_sync_cursor() is called, not on
 * every character.
 *
 * The drawing operations below (put, fill, scroll, cursor) take coordinates that are
 * already in range and attributes in lib/term's form, resolved to concrete colours.
 */

/* text memory window, in character cells */
#define VRAM       ((volatile uint16_t *)(0xB8000U + KERNEL_ASPACE_BASE))
#define VRAM_CELLS (0x8000 / 2)

#define COLS      80
#define ROWS      25
#define CELLS     (COLS * ROWS)
#define TAB_WIDTH 8

/* CRTC registers */
#define CRTC_START_HI  0x0C
#define CRTC_START_LO  0x0D
#define CRTC_CURSOR_HI 0x0E
#define CRTC_CURSOR_LO 0x0F

/* a cursor location past the end of text memory, which hides it */
#define CURSOR_HIDDEN 0xffff

/* the RAM copy of the visible screen */
static uint16_t screen[CELLS];

/* cell offset in text memory of the top row, programmed into the CRTC start address */
static unsigned int origin;
static unsigned int curr_x;
static unsigned int curr_y;
static bool cursor_visible = true;
static bool cursor_dirty;
static bool console_initialized = false;
/* while suspended only the RAM copy is kept up to date */
static bool suspended;

/* the stores to text memory are unsigned long sized, which a row is a multiple of */
static_assert((COLS * sizeof(uint16_t)) % sizeof(unsigned long) == 0, "");

static const term_attr_t default_attr = TERM_ATTR(TERM_COLOR_WHITE, TERM_COLOR_BLACK, 0);

/* a cell: the character and its VGA attribute byte */
static uint16_t cell(uint8_t ch, term_attr_t attr) {
    // ANSI numbers colours red green yellow blue; VGA has blue and red the other way round
    static const uint8_t vga_color[16] = { 0, 4, 2, 6, 1, 5, 3, 7, 8, 12, 10, 14, 9, 13, 11, 15 };
    const unsigned int fg = vga_color[term_attr_fg(attr) & 15];
    // the top bit of the background is blink with the BIOS defaults: dark backgrounds only
    const unsigned int bg = vga_color[term_attr_bg(attr) & 7];
    return (uint16_t)(((bg << 4 | fg) << 8) | ch);
}

/* index and data in one 16 bit write, one trap instead of two */
static void crtc_write16(uint8_t reg_hi, uint8_t reg_lo, uint16_t val) {
    outpw(CGA_INDEX_REG, (uint16_t)(reg_hi | (val & 0xff00)));
    outpw(CGA_INDEX_REG, (uint16_t)(reg_lo | (val << 8)));
}

/* copy screen cells [first, first + count) to text memory, count a multiple of a row */
static void vram_copy(unsigned int first, unsigned int count) {
    volatile unsigned long *dst = (volatile unsigned long *)(VRAM + origin + first);
    const uint16_t *src = screen + first;
    for (size_t i = 0; i < count * sizeof(uint16_t) / sizeof(unsigned long); i++) {
        unsigned long w;
        memcpy(&w, src + i * (sizeof(w) / sizeof(*src)), sizeof(w));
        dst[i] = w;
    }
}

static void update_cursor(void) {
    if (suspended) {
        return;
    }
    const uint16_t loc =
        cursor_visible ? (uint16_t)(origin + curr_y * COLS + curr_x) : CURSOR_HIDDEN;
    crtc_write16(CRTC_CURSOR_HI, CRTC_CURSOR_LO, loc);
    cursor_dirty = false;
}

static void put(unsigned int x, unsigned int y, uint8_t ch, term_attr_t attr) {
    const unsigned int i = y * COLS + x;
    const uint16_t c = cell(ch, attr);
    screen[i] = c;
    if (!suspended) {
        VRAM[origin + i] = c;
    }
}

static void fill(unsigned int x, unsigned int y, unsigned int w, unsigned int h, term_attr_t attr) {
    const uint16_t blank = cell(' ', attr);
    for (unsigned int r = y; r < y + h; r++) {
        for (unsigned int i = r * COLS + x; i < r * COLS + x + w; i++) {
            screen[i] = blank;
            if (!suspended) {
                VRAM[origin + i] = blank;
            }
        }
    }
}

/* the whole screen up a row: the CRTC start address moves, one row is written */
static void scroll_screen_up(uint16_t blank) {
    memmove(screen, screen + COLS, (CELLS - COLS) * sizeof(uint16_t));
    for (unsigned int i = CELLS - COLS; i < CELLS; i++) {
        screen[i] = blank;
    }
    if (suspended) {
        return;
    }

    if (origin + COLS + CELLS <= VRAM_CELLS) {
        origin += COLS;
        vram_copy(CELLS - COLS, COLS);
    } else {
        /* the window is off screen at the top, so redrawing there is not visible */
        origin = 0;
        vram_copy(0, CELLS);
    }
    crtc_write16(CRTC_START_HI, CRTC_START_LO, (uint16_t)origin);
}

/* rows top through bottom up by n, down for n < 0 */
static void scroll(unsigned int top, unsigned int bottom, int n, term_attr_t attr) {
    const uint16_t blank = cell(' ', attr);
    if (top == 0 && bottom == ROWS - 1 && n > 0) {
        for (int i = 0; i < n; i++) {
            scroll_screen_up(blank);
        }
        return;
    }

    const unsigned int rows = bottom - top + 1;
    const unsigned int shift = (unsigned int)(n > 0 ? n : -n);
    const unsigned int keep = rows - shift;
    uint16_t *base = screen + top * COLS;
    if (n > 0) {
        memmove(base, base + shift * COLS, keep * COLS * sizeof(uint16_t));
        for (unsigned int i = keep * COLS; i < rows * COLS; i++) {
            base[i] = blank;
        }
    } else {
        memmove(base + shift * COLS, base, keep * COLS * sizeof(uint16_t));
        for (unsigned int i = 0; i < shift * COLS; i++) {
            base[i] = blank;
        }
    }
    if (!suspended) {
        vram_copy(top * COLS, rows * COLS);
    }
}

static void cursor(unsigned int x, unsigned int y, bool visible) {
    curr_x = x;
    curr_y = y;
    cursor_visible = visible;
    update_cursor();
}

static void newline(void) {
    if (curr_y == ROWS - 1) {
        scroll(0, ROWS - 1, 1, default_attr);
    } else {
        curr_y++;
    }
}

void vga_console_init(void) {
    fill(0, 0, COLS, ROWS, default_attr);
    origin = 0;
    vram_copy(0, CELLS);
    crtc_write16(CRTC_START_HI, CRTC_START_LO, 0);
    cursor(0, 0, true);
    console_initialized = true;
}

void vga_console_suspend(void) {
    suspended = true;
}

void vga_console_resume(void) {
    suspended = false;
    origin = 0;
    vram_copy(0, CELLS);
    crtc_write16(CRTC_START_HI, CRTC_START_LO, 0);
    update_cursor();
}

bool vga_console_present(void) {
    return console_initialized;
}

void vga_console_sync_cursor(void) {
    if (cursor_dirty) {
        update_cursor();
    }
}

void vga_console_putc(char c) {
    switch (c) {
        case '\t':
            curr_x = (curr_x + TAB_WIDTH) & ~(TAB_WIDTH - 1);
            if (curr_x >= COLS) {
                curr_x = 0;
                newline();
            }
            break;
        case '\r':
            curr_x = 0;
            break;
        case '\n':
            newline();
            update_cursor();
            return;
        case '\b':
            if (curr_x > 0) {
                curr_x--;
                put(curr_x, curr_y, ' ', default_attr);
            }
            break;
        default:
            put(curr_x, curr_y, (uint8_t)c, default_attr);
            if (++curr_x == COLS) {
                curr_x = 0;
                newline();
            }
            break;
    }

    cursor_dirty = true;
}
