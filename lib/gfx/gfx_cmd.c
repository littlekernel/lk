/*
 * Copyright (c) 2008-2010, 2015, 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// The gfx console command: test patterns, a Mandelbrot set and a benchmark. Built with
// floating point for the Mandelbrot set; the drawing code in gfx.cpp is not.

#include <dev/display.h>
#include <lib/gfx.h>
#include <lk/console_cmd.h>
#include <lk/debug.h>
#include <platform/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if LK_DEBUGLEVEL > 1

static int cmd_gfx(int argc, const console_cmd_args *argv);

STATIC_COMMAND_START
STATIC_COMMAND("gfx", "gfx commands", &cmd_gfx)
STATIC_COMMAND_END(gfx);

static int gfx_draw_mandelbrot(gfx_surface *surface) {
    float a, b, dx, dy, mag, c, ci;
    uint32_t color, iter, x, y;

    dx = 3.0f / ((float)surface->width);
    dy = 3.0f / ((float)surface->height);
    c = -2.0;
    ci = -1.5;
    for (y = 0; y < surface->height; y++) {
        c = -2.0;
        for (x = 0; x < surface->width; x++) {
            a = 0;
            b = 0;
            mag = 0;
            iter = 0;
            while ((mag < 4.0f) && (iter < 200)) {
                float a1;
                a1 = a * a - b * b + c;
                b = 2.0f * a * b + ci;
                a = a1;
                mag = a * a + b * b;
                iter++;
            }
            c = c + dx;
            if (iter == 200) {
                color = 0;
            } else {
                color = 0x231AF9 * iter;
            }
            gfx_putpixel(surface, x, y, 0xff << 24 | color);
        }
        if (y > 0) {
            gfx_flush_rows(surface, y - 1, y);
        }
        ci = ci + dy;
    }

    return 0;
}

static int gfx_draw_rgb_bars(gfx_surface *surface) {
    uint x, y;

    uint step = surface->height * 100 / 256;
    uint color;

    for (y = 0; y < surface->height; y++) {
        // R
        for (x = 0; x < surface->width / 3; x++) {
            color = y * 100 / step;
            gfx_putpixel(surface, x, y, 0xff << 24 | color << 16);
        }
        // G
        for (; x < 2 * (surface->width / 3); x++) {
            color = y * 100 / step;
            gfx_putpixel(surface, x, y, 0xff << 24 | color << 8);
        }
        // B
        for (; x < surface->width; x++) {
            color = y * 100 / step;
            gfx_putpixel(surface, x, y, 0xff << 24 | color);
        }
    }

    return 0;
}


static const char *bench_format_name(gfx_format f) {
    switch (f) {
        case GFX_FORMAT_RGB_565: return "rgb565";
        case GFX_FORMAT_RGB_332: return "rgb332";
        case GFX_FORMAT_RGB_2220: return "rgb2220";
        case GFX_FORMAT_ARGB_8888: return "argb8888";
        case GFX_FORMAT_RGB_x888: return "xrgb8888";
        case GFX_FORMAT_MONO_1: return "mono1";
        case GFX_FORMAT_MONO: return "mono8";
        default: return "?";
    }
}

// microseconds per call of each primitive on an offscreen surface of every format
static void gfx_bench(uint w, uint h) {
    static const gfx_format formats[] = {
        GFX_FORMAT_ARGB_8888, GFX_FORMAT_RGB_x888, GFX_FORMAT_RGB_565, GFX_FORMAT_RGB_332,
        GFX_FORMAT_RGB_2220, GFX_FORMAT_MONO, GFX_FORMAT_MONO_1,
    };

    printf("%ux%u offscreen; clear, scroll and putpixel (every pixel once) per frame\n", w, h);
    printf("%-9s %9s %9s %9s %9s %9s %9s %9s %9s\n", "format", "clear us", "8x8 ns", "scroll us",
           "pixels us", "line us", "glyph ns", "copy64 us", "blend64 us");

    for (size_t i = 0; i < countof(formats); i++) {
        const gfx_format f = formats[i];
        if (!gfx_format_supported(f)) {
            printf("%-9s not built (GFX_FORMATS)\n", bench_format_name(f));
            continue;
        }
        const uint stride = (f == GFX_FORMAT_MONO_1) ? (w + 7) / 8 : w;
        gfx_surface *s = gfx_create_surface(NULL, w, h, stride, f);
        if (!s || !s->ptr) {
            printf("%-9s out of memory\n", bench_format_name(f));
            if (s) {
                free(s);
            }
            continue;
        }
        memset(s->ptr, 0, s->len);

        lk_bigtime_t t;
        const uint reps = 8;

        t = current_time_hires();
        for (uint n = 0; n < reps; n++) {
            gfx_fillrect(s, 0, 0, w, h, 0xff000000 | (n * 0x10101));
        }
        const uint clear = (uint)((current_time_hires() - t) / reps);

        const uint small = 10000;
        t = current_time_hires();
        for (uint n = 0; n < small; n++) {
            gfx_fillrect(s, (n * 37) % (w - 8), (n * 23) % (h - 8), 8, 8, 0xff00ff00 + n);
        }
        const uint fill8 = (uint)((current_time_hires() - t) * 1000 / small);

        // scroll up one 12 pixel text row, the way gfxconsole does
        t = current_time_hires();
        for (uint n = 0; n < reps; n++) {
            gfx_copyrect(s, 0, 12, w, h - 12, 0, 0);
        }
        const uint scroll = (uint)((current_time_hires() - t) / reps);

        t = current_time_hires();
        for (uint y = 0; y < h; y++) {
            for (uint x = 0; x < w; x++) {
                gfx_putpixel(s, x, y, 0xff000000 | (x * y));
            }
        }
        const uint putpixel = (uint)(current_time_hires() - t);

        const uint lines = 100;
        t = current_time_hires();
        for (uint n = 0; n < lines; n++) {
            gfx_line(s, (n * 7) % w, 0, w - 1 - (n * 13) % w, h - 1, 0xffffffff);
        }
        const uint line = (uint)((current_time_hires() - t) / lines);

        // 6x12 glyphs, like lib/font's, over a background
        static const uint8_t glyph[12] = {0x0c, 0x12, 0x21, 0x21, 0x3f, 0x21,
                                          0x21, 0x21, 0x00, 0x1e, 0x00, 0x00};
        const uint glyphs = 10000;
        t = current_time_hires();
        for (uint n = 0; n < glyphs; n++) {
            gfx_draw_mono_bitmap(s, (int)((n * 6) % (w - 6)), (int)((n / 100 * 12) % (h - 12)), 6,
                                 12, glyph, 1, 0xffffffff, 0xff000000, false);
        }
        const uint glyph_ns = (uint)((current_time_hires() - t) * 1000 / glyphs);

        // a 64x64 surface of the same format copied on, and a half transparent ARGB one
        // blended on
        const uint blits = 100;
        int copy = -1, blend = -1;
        gfx_surface *sprite = gfx_create_surface(NULL, 64, 64, (f == GFX_FORMAT_MONO_1) ? 8 : 64, f);
        // ARGB sources need ARGB_8888 in the build
        gfx_surface *argb = gfx_format_supported(GFX_FORMAT_ARGB_8888)
                                ? gfx_create_surface(NULL, 64, 64, 64, GFX_FORMAT_ARGB_8888)
                                : NULL;
        if (sprite && f != GFX_FORMAT_ARGB_8888) {
            memset(sprite->ptr, 0x5a, sprite->len);
            t = current_time_hires();
            for (uint n = 0; n < blits; n++) {
                gfx_surface_blend(s, sprite, (n * 37) % (w - 64), (n * 23) % (h - 64));
            }
            copy = (int)((current_time_hires() - t) / blits);
        }
        if (argb) {
            memset(argb->ptr, 0x80, argb->len);
            t = current_time_hires();
            for (uint n = 0; n < blits; n++) {
                gfx_surface_blend(s, argb, (n * 37) % (w - 64), (n * 23) % (h - 64));
            }
            blend = (int)((current_time_hires() - t) / blits);
        }
        if (sprite) {
            gfx_surface_destroy(sprite);
        }
        if (argb) {
            gfx_surface_destroy(argb);
        }

        // an ARGB 8888 source always blends, so it has no copy; "-" for what wasn't run
        printf("%-9s %9u %9u %9u %9u %9u %9u ", bench_format_name(f), clear, fill8, scroll,
               putpixel, line, glyph_ns);
        if (copy >= 0) {
            printf("%9d ", copy);
        } else {
            printf("%9s ", "-");
        }
        if (blend >= 0) {
            printf("%9d\n", blend);
        } else {
            printf("%9s\n", "-");
        }

        gfx_surface_destroy(s);
    }

    // the cost of pushing a whole frame to the display, if there is one
    struct display_framebuffer fb;
    if (display_get_framebuffer(&fb) >= 0) {
        gfx_surface *s = gfx_create_surface_from_display(&fb);
        if (s) {
            lk_bigtime_t t0 = current_time_hires();
            gfx_flush(s);
            printf("display %ux%u %s: gfx_flush %u us\n", s->width, s->height,
                   bench_format_name(s->format), (uint)(current_time_hires() - t0));
            gfx_surface_destroy(s);
        }
    }
}

static int cmd_gfx(int argc, const console_cmd_args *argv) {
    if (argc < 2) {
        printf("not enough arguments:\n");
usage:
        printf("%s display_info : output information bout the current display\n", argv[0].str);
        printf("%s rgb_bars   : Fill frame buffer with rgb bars\n", argv[0].str);
        printf("%s test_pattern : Fill frame with test pattern\n", argv[0].str);
        printf("%s fill r g b   : Fill frame buffer with RGB888 value and force update\n", argv[0].str);
        printf("%s mandelbrot   : Fill frame buffer with Mandelbrot fractal\n", argv[0].str);
        printf("%s bench [w h]  : time the primitives on offscreen surfaces (default 640x480)\n",
               argv[0].str);

        return -1;
    }

    if (!strcmp(argv[1].str, "bench")) {
        const uint w = (argc >= 4) ? (uint)argv[2].u : 640;
        const uint h = (argc >= 4) ? (uint)argv[3].u : 480;
        if (w < 64 || h < 64) {
            printf("bench needs at least 64x64\n");
            return -1;
        }
        gfx_bench(w, h);
        return 0;
    }

    struct display_framebuffer fb;
    if (display_get_framebuffer(&fb) < 0) {
        printf("no display to draw on!\n");
        return -1;
    }

    gfx_surface *surface = gfx_create_surface_from_display(&fb);
    if (!surface) {
        printf("can't make a surface for the display\n");
        return -1;
    }

    if (!strcmp(argv[1].str, "display_info")) {
        printf("display:\n");
        printf("\tframebuffer %p\n", fb.image.pixels);
        printf("\twidth %u height %u stride %u\n", fb.image.width, fb.image.height, fb.image.stride);
        printf("\tformat %u\n", fb.image.format);
    } else if (!strcmp(argv[1].str, "rgb_bars")) {
        gfx_draw_rgb_bars(surface);
    } else if (!strcmp(argv[1].str, "test_pattern")) {
        gfx_draw_pattern();
    } else if (!strcmp(argv[1].str, "fill")) {
        if (argc < 5) {
            gfx_surface_destroy(surface);
            goto usage;
        }
        uint x, y;

        for (y = 0; y < surface->height; y++) {
            for (x = 0; x < surface->width; x++) {
                /* write pixel to frame buffer */
                gfx_putpixel(surface, x, y, (0xff << 24) | (argv[2].i << 16) | (argv[3].i << 8) | argv[4].i);
            }
        }
    } else if (!strcmp(argv[1].str, "mandelbrot")) {
        gfx_draw_mandelbrot(surface);
    } else {
        printf("unrecognized subcommand\n");
        gfx_surface_destroy(surface);
        goto usage;
    }

    gfx_flush(surface);

    gfx_surface_destroy(surface);

    return 0;
}

#endif
