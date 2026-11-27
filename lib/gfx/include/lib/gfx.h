/*
 * Copyright (c) 2010, 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <inttypes.h>
#include <lk/compiler.h>
#include <stdbool.h>
#include <sys/types.h>

// gfx: 2D drawing on a framebuffer in memory.
//
// Colours are always ARGB 8888 (0xAARRGGBB) at the API; each surface converts them to its own
// format. Coordinates are clipped to the surface, so drawing partly off it is fine.
//
// Draw on the display:
//
//     struct display_framebuffer fb;
//     if (display_get_framebuffer(&fb) < 0) return;
//     gfx_surface *s = gfx_create_surface_from_display(&fb);
//     if (!s) return;
//     gfx_fillrect(s, 10, 10, 100, 50, 0xff0000ff);
//     gfx_line(s, 0, 0, s->width - 1, s->height - 1, 0xffffffff);
//     gfx_flush(s);    // or gfx_flush_rows(s, first, last) for part of it
//     gfx_surface_destroy(s);
//
// An offscreen surface (the buffer allocated, freed on destroy), blended onto another:
//
//     gfx_surface *sprite = gfx_create_surface(NULL, 32, 32, 32, GFX_FORMAT_ARGB_8888);
//     gfx_fillrect(sprite, 0, 0, 32, 32, 0x80ff0000);    // half transparent red
//     gfx_surface_blend(s, sprite, 100, 100);
//
// Text, one glyph at a time from a 1bpp font (here 8 pixels wide, one byte a row):
//
//     gfx_draw_mono_bitmap(s, x, y, 8, 16, &font[c * 16], 1, fg, bg, false);
//
// Display drivers name the format they hand out in their rules.mk (GFX_FORMATS += RGB_565);
// only the named formats are built, every one if no module names any, and with just one the
// calls skip the per-format dispatch entirely.
//
// The drawing calls don't allocate, take a lock or use floating point, so they are safe from a
// print callback with interrupts off. The surface is not locked: serialize drawing on a shared
// surface yourself.

__BEGIN_CDECLS

// different graphics formats
typedef enum {
    GFX_FORMAT_NONE,
    GFX_FORMAT_RGB_565,
    GFX_FORMAT_RGB_332,
    GFX_FORMAT_RGB_2220,
    GFX_FORMAT_ARGB_8888,
    GFX_FORMAT_RGB_x888,
    GFX_FORMAT_MONO_1, // 8 pixels a byte, MSB first unless GFX_MONO1_LSB_FIRST is defined
    GFX_FORMAT_MONO,   // 8 bit luma

    GFX_FORMAT_MAX
} gfx_format;

// per-format drawing routines, private to lib/gfx
struct gfx_ops;

/**
 * @brief  Describe a graphics drawing surface
 *
 * The gfx_surface object represents a framebuffer that can be rendered
 * to: a pointer to the pixel memory, its size and its layout.
 *
 * @ingroup graphics
 */
typedef struct gfx_surface {
    void *ptr;
    gfx_format format;
    uint width;
    uint height;
    uint stride;    // row length in pixels, or in bytes for GFX_FORMAT_MONO_1
    uint pixelsize; // bytes per pixel (1 for GFX_FORMAT_MONO_1)
    size_t len;     // bytes of pixel memory
    bool free_on_destroy;

    const struct gfx_ops *ops;

    // pushes rows starty..endy (inclusive) to the display, if it needs telling
    void (*flush)(uint starty, uint endy);
} gfx_surface;

// copy a rect from x,y with width x height to x2, y2; the two may overlap
void gfx_copyrect(gfx_surface *surface, uint x, uint y, uint width, uint height, uint x2, uint y2);

// fill a rect within the surface with a color
void gfx_fillrect(gfx_surface *surface, uint x, uint y, uint width, uint height, uint color);

// draw a pixel at x, y in the surface
void gfx_putpixel(gfx_surface *surface, uint x, uint y, uint color);

// draw a single pixel line from x1,y1 to x2,y2, both ends included; nothing is drawn if
// either end is off the surface
void gfx_line(gfx_surface *surface, uint x1, uint y1, uint x2, uint y2, uint color);

// draw a 1bpp bitmap, width x height, at x,y (which may be negative). Bit n of a row is
// column n (LSB leftmost); each row is bits_stride bytes. Set bits draw fg, clear bits bg,
// or nothing when transparent. One call per glyph is the way to draw text.
void gfx_draw_mono_bitmap(gfx_surface *surface, int x, int y, uint width, uint height,
                          const uint8_t *bits, uint bits_stride, uint32_t fg, uint32_t bg,
                          bool transparent);

// fill the entire surface with a color and flush it
void gfx_clear(gfx_surface *surface, uint color);

// whether this build has the code for a format: only those named in GFX_FORMATS are built
// (lib/gfx/late.mk), all of them if no module names any
bool gfx_format_supported(gfx_format format);

// the value an ARGB 8888 colour is stored as in this surface's format
uint32_t gfx_translate_color(const gfx_surface *surface, uint32_t color);

// copy a surface onto another of the same format at destx, desty; an ARGB 8888 source
// blends by its alpha
void gfx_surface_blend(struct gfx_surface *target, struct gfx_surface *source, uint destx, uint desty);

// clean the cache over the surface and push it to the display
void gfx_flush(struct gfx_surface *surface);

// the same for rows start..end, inclusive
void gfx_flush_rows(struct gfx_surface *surface, uint start, uint end);

// surface setup; ptr NULL allocates the buffer, freed by gfx_surface_destroy()
gfx_surface *gfx_create_surface(void *ptr, uint width, uint height, uint stride, gfx_format format);

// utility routine to make a surface out of a display framebuffer
struct display_framebuffer;
gfx_surface *gfx_create_surface_from_display(struct display_framebuffer *) __NONNULL((1));

// free the surface
// optionally frees the buffer if the free bit is set
void gfx_surface_destroy(struct gfx_surface *surface);

// utility routine to fill the display with a little moire pattern
void gfx_draw_pattern(void);

// fill the screen with white
void gfx_draw_pattern_white(void);

__END_CDECLS
