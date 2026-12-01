/*
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <arch/x86/mtrr.h>
#include <dev/display.h>
#include <inttypes.h>
#include <kernel/vm.h>
#include <lib/term/emu.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <malloc.h>
#include <platform/fb_console.h>
#include <platform/pc/font9x16.h>
#include <string.h>

/*
 * Text console on a 32bpp linear framebuffer (multiboot or UEFI GOP), 9x16 cells, a VT100
 * subset by way of lib/term's emulator.
 *
 * Everything is drawn into a back buffer in RAM and the changed rectangle copied out, since
 * reading the framebuffer is slow. The cursor is drawn on the framebuffer only, by inverting
 * its cell, so the back buffer never holds it: any copy over the cell erases it, and it is
 * drawn again when the cursor is placed or the console is read.
 *
 * The drawing operations (put, fill, scroll, cursor) are the emulator's, and get coordinates
 * already in range and attributes resolved to concrete colours.
 */

#define DRAW_TEST_PATTERN 0

#define FONT_WIDTH  9
#define FONT_HEIGHT 16
#define FONT_GLYPHS 128

static uint32_t display_w, display_h, display_p;
static void *display_fb;
static void *display_fb_region;
static bool display_initialized = false;

static void *display_backbuffer = NULL;

static unsigned int console_cols;
static unsigned int console_rows;

static unsigned int curr_x;
static unsigned int curr_y;

// where the cursor is drawn on the framebuffer, if it is
static bool cursor_shown;
static unsigned int cursor_x, cursor_y;
static bool cursor_visible = true;
// characters were printed since the cursor was placed
static bool cursor_dirty;
static term_emu_t emu;

static const term_attr_t default_attr = TERM_ATTR(TERM_COLOR_WHITE, TERM_COLOR_BLACK, 0);

// the 16 ANSI colours, 0x00RRGGBB, as the VGA text palette draws them
static const uint32_t palette[16] = {
    0x000000, 0xaa0000, 0x00aa00, 0xaa5500, 0x0000aa, 0xaa00aa, 0x00aaaa, 0xaaaaaa,
    0x555555, 0xff5555, 0x55ff55, 0xffff55, 0x5555ff, 0xff55ff, 0x55ffff, 0xffffff,
};

static struct fb_console_boot_info pending_boot_info;
static bool have_pending_boot_info = false;

static void fb_console_stage_boot_info(const struct fb_console_boot_info *boot_info) {
    if (!boot_info) {
        return;
    }

    pending_boot_info = *boot_info;
    have_pending_boot_info = true;
}

static uint32_t *pixel_at(void *buf, unsigned int px, unsigned int py) {
    return (uint32_t *)((uint8_t *)buf + (size_t)py * display_p + (size_t)px * 4u);
}

// copy the cells [x, x + w) of rows [y, y + h) from the back buffer to the framebuffer
static void flush_cells(unsigned int x, unsigned int y, unsigned int w, unsigned int h) {
    const size_t bytes = (size_t)w * FONT_WIDTH * 4u;
    for (unsigned int py = y * FONT_HEIGHT; py < (y + h) * FONT_HEIGHT; py++) {
        memcpy(pixel_at(display_fb, x * FONT_WIDTH, py),
               pixel_at(display_backbuffer, x * FONT_WIDTH, py), bytes);
    }
    if (cursor_shown && cursor_x >= x && cursor_x < x + w && cursor_y >= y && cursor_y < y + h) {
        cursor_shown = false;
    }
}

// whole pixel rows, for scrolling: the copy is one block per row range
static void flush_rows(unsigned int y, unsigned int h) {
    memcpy(pixel_at(display_fb, 0, y * FONT_HEIGHT),
           pixel_at(display_backbuffer, 0, y * FONT_HEIGHT), (size_t)h * FONT_HEIGHT * display_p);
    if (cursor_shown && cursor_y >= y && cursor_y < y + h) {
        cursor_shown = false;
    }
}

static void cursor_hide(void) {
    if (cursor_shown) {
        flush_cells(cursor_x, cursor_y, 1, 1);
    }
}

static void cursor_draw(void) {
    cursor_hide();
    if (!cursor_visible) {
        return;
    }
    // inverted from the back buffer: reading the framebuffer itself is slow
    for (unsigned int py = curr_y * FONT_HEIGHT; py < (curr_y + 1) * FONT_HEIGHT; py++) {
        uint32_t *dst = pixel_at(display_fb, curr_x * FONT_WIDTH, py);
        const uint32_t *src = pixel_at(display_backbuffer, curr_x * FONT_WIDTH, py);
        for (unsigned int i = 0; i < FONT_WIDTH; i++) {
            dst[i] = src[i] ^ 0x00ffffff;
        }
    }
    cursor_shown = true;
    cursor_x = curr_x;
    cursor_y = curr_y;
    cursor_dirty = false;
}

static void put(void *ctx, unsigned int x, unsigned int y, uint8_t ch, term_attr_t attr) {
    const uint32_t fg = palette[term_attr_fg(attr) & 15];
    const uint32_t bg = palette[term_attr_bg(attr) & 15];
    const bool underline = term_attr_flags(attr) & TERM_ATTR_UNDERLINE;
    const uint16_t *bitmap = &font_9x16[(size_t)(ch < FONT_GLYPHS ? ch : '?') * FONT_HEIGHT];

    for (unsigned int row = 0; row < FONT_HEIGHT; row++) {
        const unsigned int bits = (underline && row == FONT_HEIGHT - 2) ? 0x1ff : bitmap[row];
        uint32_t *p = pixel_at(display_backbuffer, x * FONT_WIDTH, y * FONT_HEIGHT + row);
        for (unsigned int col = 0; col < FONT_WIDTH; col++) {
            p[col] = (bits & (1u << col)) ? fg : bg;
        }
    }
    flush_cells(x, y, 1, 1);
    cursor_hide(); // still drawn elsewhere when a line wrapped
    cursor_dirty = true;
}

static void fill(void *ctx, unsigned int x, unsigned int y, unsigned int w, unsigned int h,
                 term_attr_t attr) {
    const uint32_t bg = palette[term_attr_bg(attr) & 15];
    for (unsigned int py = y * FONT_HEIGHT; py < (y + h) * FONT_HEIGHT; py++) {
        uint32_t *p = pixel_at(display_backbuffer, x * FONT_WIDTH, py);
        for (unsigned int i = 0; i < w * FONT_WIDTH; i++) {
            p[i] = bg;
        }
    }
    flush_cells(x, y, w, h);
}

// rows top through bottom up by n, down for n < 0
static void scroll(void *ctx, unsigned int top, unsigned int bottom, int n, term_attr_t attr) {
    const unsigned int rows = bottom - top + 1;
    const unsigned int shift = (unsigned int)(n > 0 ? n : -n);
    const size_t row_bytes = (size_t)FONT_HEIGHT * display_p;
    uint8_t *base = (uint8_t *)pixel_at(display_backbuffer, 0, top * FONT_HEIGHT);
    if (n > 0) {
        memmove(base, base + shift * row_bytes, (rows - shift) * row_bytes);
    } else {
        memmove(base + shift * row_bytes, base, (rows - shift) * row_bytes);
    }
    // the exposed rows, without flushing them twice
    const uint32_t bg = palette[term_attr_bg(attr) & 15];
    const unsigned int first = n > 0 ? bottom + 1 - shift : top;
    for (unsigned int py = first * FONT_HEIGHT; py < (first + shift) * FONT_HEIGHT; py++) {
        uint32_t *p = pixel_at(display_backbuffer, 0, py);
        for (unsigned int i = 0; i < console_cols * FONT_WIDTH; i++) {
            p[i] = bg;
        }
    }
    flush_rows(top, rows);
}

static void cursor(void *ctx, unsigned int x, unsigned int y, bool visible) {
    curr_x = x;
    curr_y = y;
    cursor_visible = visible;
    cursor_draw();
}

static const term_emu_ops_t ops = {
    .put = put,
    .fill = fill,
    .scroll = scroll,
    .cursor = cursor,
};

static void fb_console_init_common(const struct fb_console_boot_info *boot_info) {
    if (!boot_info) {
        TRACEF("No multiboot framebuffer info available\n");
        return;
    }

    // The caller guarantees RGB mode; only validate bpp here.
    if (boot_info->framebuffer_bpp != 32) {
        TRACEF("Unsupported bpp: %d (only 32bpp supported)\n", boot_info->framebuffer_bpp);
        return;
    }

    uint64_t fb_size = (uint64_t)boot_info->framebuffer_height * boot_info->framebuffer_pitch;
    if (fb_size == 0) {
        TRACEF("Invalid framebuffer size: 0\n");
        return;
    }

    paddr_t fb_phys_addr = (paddr_t)boot_info->framebuffer_addr;
    paddr_t fb_map_base = ROUNDDOWN(fb_phys_addr, PAGE_SIZE);
    size_t fb_map_offset = (size_t)(fb_phys_addr - fb_map_base);
    size_t fb_map_size = PAGE_ALIGN((size_t)fb_size + fb_map_offset);

    status_t status = vmm_alloc_physical(vmm_get_kernel_aspace(), "display_fb", fb_map_size,
                                         &display_fb_region, 0, fb_map_base, 0, /* vmm_flags */
                                         ARCH_MMU_FLAG_PERM_READ | ARCH_MMU_FLAG_PERM_WRITE);
    if (status != NO_ERROR) {
        TRACEF("Failed to map framebuffer at %#" PRIx64 " (size %#zx): %d\n",
               boot_info->framebuffer_addr, fb_map_size, status);
        return;
    }

    display_fb = (void *)((uint8_t *)display_fb_region + fb_map_offset);
    display_w = boot_info->framebuffer_width;
    display_h = boot_info->framebuffer_height;
    display_p = boot_info->framebuffer_pitch;

    if (display_w < FONT_WIDTH || display_h < FONT_HEIGHT || display_p == 0) {
        TRACEF("Invalid framebuffer geometry: %ux%u pitch %u\n", display_w, display_h, display_p);
        return;
    }

    console_cols = display_w / FONT_WIDTH;
    console_rows = display_h / FONT_HEIGHT;

    /* Configure MTRR for the framebuffer to improve write throughput. */
    uint64_t fb_mtrr_phys_addr = boot_info->framebuffer_addr;

    /* Round framebuffer size up to the next power of 2 (MTRR requirement). */
    uint64_t mtrr_size = 1;
    while (mtrr_size < fb_size) {
        mtrr_size <<= 1;
    }

    if (x86_mtrr_set_framebuffer(fb_mtrr_phys_addr, mtrr_size) == NO_ERROR) {
        TRACEF("Framebuffer MTRR configured: addr=%#" PRIx64 " size=%#" PRIx64 "\n",
               fb_mtrr_phys_addr, mtrr_size);
    } else {
        TRACEF("WARNING: Could not configure MTRR for framebuffer, performance may be degraded\n");
    }

    /* Allocate backbuffer the same size as the framebuffer using VM system. */
    size_t buffer_size = (size_t)display_h * (size_t)display_p;
    status_t backbuffer_status =
        vmm_alloc(vmm_get_kernel_aspace(), "display_backbuffer", buffer_size, &display_backbuffer,
                  0, /* align_log2: 0 for default alignment */
                  0, /* vmm_flags: 0 for defaults */
                  ARCH_MMU_FLAG_PERM_READ | ARCH_MMU_FLAG_PERM_WRITE);
    if (backbuffer_status != NO_ERROR) {
        TRACEF("ERROR: Failed to allocate backbuffer via VM (%zu bytes): %d\n", buffer_size,
               backbuffer_status);
        return;
    }
    TRACEF("Display backbuffer allocated via VM: %p (%zu bytes)\n", display_backbuffer,
           buffer_size);

    // the pixels right of the last column and below the last row stay black
    memset(display_backbuffer, 0, buffer_size);
    memcpy(display_fb, display_backbuffer, buffer_size);
    fill(NULL, 0, 0, console_cols, console_rows, default_attr);
    term_emu_init(&emu, &ops, NULL, console_cols, console_rows);

    display_initialized = true;

#if DRAW_TEST_PATTERN
    gfx_draw_pattern();
#endif
}

void fb_console_init(const struct fb_console_boot_info *boot_info) {
    if (!boot_info) {
        TRACEF("No framebuffer info available\n");
        return;
    }

    fb_console_stage_boot_info(boot_info);
}

void fb_console_init_postvm(void) {
    if (!display_initialized) {
        if (!have_pending_boot_info) {
            return;
        }

        fb_console_init_common(&pending_boot_info);
    }
}

bool fb_console_present(void) {
    return display_initialized;
}

void fb_console_sync_cursor(void) {
    if (display_initialized && (cursor_dirty || !cursor_shown)) {
        curr_x = emu.x < console_cols ? emu.x : console_cols - 1;
        curr_y = emu.y < console_rows ? emu.y : console_rows - 1;
        cursor_draw();
    }
}

void fb_console_reset(void) {
    if (display_initialized) {
        term_emu_reset(&emu);
    }
}

void fb_console_size(unsigned int *cols, unsigned int *rows) {
    *cols = console_cols;
    *rows = console_rows;
}

void fb_console_dputc(char c) {
    if (!fb_console_present()) {
        return;
    }
    term_emu_putc(&emu, (uint8_t)c);
}
