// Copyright (c) 2026 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

// lib/gfx against a naive per-pixel model of each operation. Every surface sits in a buffer
// with guard bytes before and after it and padding at the end of each row, all seeded with
// noise, and the whole buffer is compared after each operation, so a write outside the
// clipped rect fails as surely as a wrong pixel inside it.

#include <lib/gfx.h>
#include <lib/unittest.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace {

constexpr size_t kGuard = 64;

uint32_t rng_state;

void rng_seed(uint32_t seed) { rng_state = seed; }

uint32_t rng() {
    rng_state = rng_state * 1664525u + 1013904223u;
    return rng_state ^ (rng_state >> 16);
}

// a value in [0, n)
uint rng_below(uint n) { return n ? rng() % n : 0; }

constexpr gfx_format kFormats[] = {
    GFX_FORMAT_RGB_565,  GFX_FORMAT_RGB_332, GFX_FORMAT_RGB_2220, GFX_FORMAT_ARGB_8888,
    GFX_FORMAT_RGB_x888, GFX_FORMAT_MONO_1,  GFX_FORMAT_MONO,
};

const char *format_name(gfx_format f) {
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

uint bytes_per_pixel(gfx_format f) {
    switch (f) {
        case GFX_FORMAT_RGB_565: return 2;
        case GFX_FORMAT_ARGB_8888:
        case GFX_FORMAT_RGB_x888: return 4;
        default: return 1;
    }
}

// the stored value of an ARGB 8888 colour, written out longhand
uint32_t model_convert(gfx_format f, uint32_t c) {
    const uint32_t r = (c >> 16) & 0xff, g = (c >> 8) & 0xff, b = c & 0xff;
    switch (f) {
        case GFX_FORMAT_RGB_565: return (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3);
        case GFX_FORMAT_RGB_332: return (r >> 5) << 5 | (g >> 5) << 2 | (b >> 6);
        case GFX_FORMAT_RGB_2220: return (r >> 6) << 6 | (g >> 6) << 4 | (b >> 6) << 2;
        case GFX_FORMAT_ARGB_8888:
        case GFX_FORMAT_RGB_x888: return c;
        case GFX_FORMAT_MONO: return (r * 218 + g * 732 + b * 74) >> 10;
        case GFX_FORMAT_MONO_1: return (c & 0xffffff) ? 1 : 0;
        default: return 0;
    }
}

// A surface over a guarded, noise filled buffer, and a second copy of the buffer that the
// model draws on.
struct test_surface {
    gfx_format format;
    uint width, height;
    uint stride;   // as gfx counts it: pixels, or bytes for mono1
    uint rowbytes; // bytes per row
    size_t len;    // pixel bytes, without the guards
    uint8_t *mem;  // the surface's buffer, guards included
    uint8_t *model;
    gfx_surface *s;

    bool init(gfx_format f, uint w, uint h) {
        format = f;
        width = w;
        height = h;
        if (f == GFX_FORMAT_MONO_1) {
            stride = (w + 7) / 8 + 2;
            rowbytes = stride;
        } else {
            stride = w + 3;
            rowbytes = stride * bytes_per_pixel(f);
        }
        len = (size_t)rowbytes * h;
        mem = static_cast<uint8_t *>(malloc(len + 2 * kGuard));
        model = static_cast<uint8_t *>(malloc(len + 2 * kGuard));
        if (!mem || !model) {
            return false;
        }
        for (size_t i = 0; i < len + 2 * kGuard; i++) {
            mem[i] = (uint8_t)rng();
        }
        memcpy(model, mem, len + 2 * kGuard);
        s = gfx_create_surface(mem + kGuard, w, h, stride, f);
        return s != nullptr;
    }

    void destroy() {
        if (s) {
            gfx_surface_destroy(s);
        }
        free(mem);
        free(model);
        s = nullptr;
        mem = model = nullptr;
    }

    uint8_t *mpix() { return model + kGuard; }

    // mono1 bit for pixel x within its byte
    static uint8_t mono1_mask(uint x) {
#ifdef GFX_MONO1_LSB_FIRST
        return (uint8_t)(1u << (x & 7));
#else
        return (uint8_t)(0x80u >> (x & 7));
#endif
    }

    uint32_t get(const uint8_t *pix, uint x, uint y) const {
        const uint8_t *row = pix + (size_t)y * rowbytes;
        switch (bytes_per_pixel(format)) {
            case 2: {
                uint16_t v;
                memcpy(&v, row + x * 2, 2);
                return v;
            }
            case 4: {
                uint32_t v;
                memcpy(&v, row + x * 4, 4);
                return v;
            }
            default:
                if (format == GFX_FORMAT_MONO_1) {
                    return (row[x / 8] & mono1_mask(x)) ? 1 : 0;
                }
                return row[x];
        }
    }

    void set(uint8_t *pix, uint x, uint y, uint32_t v) const {
        uint8_t *row = pix + (size_t)y * rowbytes;
        switch (bytes_per_pixel(format)) {
            case 2: {
                const uint16_t v16 = (uint16_t)v;
                memcpy(row + x * 2, &v16, 2);
                break;
            }
            case 4:
                memcpy(row + x * 4, &v, 4);
                break;
            default:
                if (format == GFX_FORMAT_MONO_1) {
                    if (v) {
                        row[x / 8] |= mono1_mask(x);
                    } else {
                        row[x / 8] &= (uint8_t)~mono1_mask(x);
                    }
                } else {
                    row[x] = (uint8_t)v;
                }
                break;
        }
    }

    uint32_t mget(uint x, uint y) { return get(mpix(), x, y); }
    void mset(uint x, uint y, uint32_t v) { set(mpix(), x, y, v); }

    // compare the surface against the model, guards and row padding included
    bool matches(const char *what) const {
        if (memcmp(mem, model, len + 2 * kGuard) == 0) {
            return true;
        }
        for (size_t i = 0; i < len + 2 * kGuard; i++) {
            if (mem[i] != model[i]) {
                const long off = (long)i - (long)kGuard;
                if (off < 0 || (size_t)off >= len) {
                    unittest_printf("\n%s %s: guard byte %ld changed (0x%02x, model 0x%02x)\n",
                                    format_name(format), what, off, mem[i], model[i]);
                } else {
                    unittest_printf("\n%s %s: row %ld byte %ld is 0x%02x, model 0x%02x\n",
                                    format_name(format), what, off / rowbytes, off % rowbytes,
                                    mem[i], model[i]);
                }
                return false;
            }
        }
        return false;
    }
};

uint64_t min64(uint64_t a, uint64_t b) { return a < b ? a : b; }

void model_fillrect(test_surface &t, uint x, uint y, uint w, uint h, uint32_t color) {
    if (x >= t.width || y >= t.height) {
        return;
    }
    const uint x_end = (uint)min64((uint64_t)x + w, t.width);
    const uint y_end = (uint)min64((uint64_t)y + h, t.height);
    const uint32_t v = model_convert(t.format, color);
    for (uint j = y; j < y_end; j++) {
        for (uint i = x; i < x_end; i++) {
            t.mset(i, j, v);
        }
    }
}

void model_putpixel(test_surface &t, uint x, uint y, uint32_t color) {
    if (x < t.width && y < t.height) {
        t.mset(x, y, model_convert(t.format, color));
    }
}

uint32_t random_color(gfx_format f) {
    // mostly opaque black or white on mono1, where nearly every random colour is a 1
    if (f == GFX_FORMAT_MONO_1 && rng_below(4) != 0) {
        return (rng() & 1) ? 0xffffffff : 0xff000000;
    }
    return rng();
}

// a coordinate that is usually inside the surface and sometimes past its edge
uint random_coord(uint limit) {
    return rng_below(8) == 0 ? limit + rng_below(8) : rng_below(limit);
}

bool fillrect_matches_model() {
    BEGIN_TEST;

    rng_seed(1);
    for (auto f : kFormats) {
        test_surface t{};
        ASSERT_TRUE(t.init(f, 37, 23), "surface");
        for (int n = 0; n < 60; n++) {
            const uint x = random_coord(t.width), y = random_coord(t.height);
            const uint w = rng_below(t.width + 4), h = rng_below(t.height + 4);
            const uint32_t c = random_color(f);
            gfx_fillrect(t.s, x, y, w, h, c);
            model_fillrect(t, x, y, w, h, c);
        }
        EXPECT_TRUE(t.matches("fillrect"));
        t.destroy();
    }

    END_TEST;
}

bool fillrect_mono1_aligned() {
    BEGIN_TEST;

    // byte aligned spans take a separate path on mono1
    rng_seed(2);
    test_surface t{};
    ASSERT_TRUE(t.init(GFX_FORMAT_MONO_1, 64, 9), "surface");
    for (int n = 0; n < 20; n++) {
        const uint x = rng_below(8) * 8, w = rng_below(9) * 8;
        const uint y = rng_below(t.height), h = rng_below(t.height);
        const uint32_t c = random_color(t.format);
        gfx_fillrect(t.s, x, y, w, h, c);
        model_fillrect(t, x, y, w, h, c);
    }
    EXPECT_TRUE(t.matches("aligned fillrect"));
    t.destroy();

    END_TEST;
}

bool putpixel_matches_model() {
    BEGIN_TEST;

    rng_seed(3);
    for (auto f : kFormats) {
        test_surface t{};
        ASSERT_TRUE(t.init(f, 19, 11), "surface");
        for (int n = 0; n < 200; n++) {
            const uint x = random_coord(t.width), y = random_coord(t.height);
            const uint32_t c = random_color(f);
            gfx_putpixel(t.s, x, y, c);
            model_putpixel(t, x, y, c);
        }
        EXPECT_TRUE(t.matches("putpixel"));
        t.destroy();
    }

    END_TEST;
}

bool color_conversion() {
    BEGIN_TEST;

    static const uint32_t colors[] = {
        0xff000000, 0xffffffff, 0xffff0000, 0xff00ff00, 0xff0000ff, 0x00808080,
        0xff123456, 0xfffedcba, 0xff7f7f7f, 0xff010101, 0x00ffffff, 0x80c0ffee,
    };

    rng_seed(4);
    for (auto f : kFormats) {
        if (f == GFX_FORMAT_MONO_1) {
            continue; // covered by the fill tests, with its two colours
        }
        test_surface t{};
        ASSERT_TRUE(t.init(f, 4, 1), "surface");
        for (auto c : colors) {
            gfx_fillrect(t.s, 1, 0, 1, 1, c);
            const uint32_t got = t.get(t.mem + kGuard, 1, 0);
            const uint32_t want = model_convert(f, c);
            if (got != want) {
                unittest_printf("\n%s: 0x%08x stored as 0x%x, want 0x%x\n", format_name(f), c,
                                got, want);
                all_ok = false;
            }
        }
        t.destroy();
    }

    END_TEST;
}

void model_copyrect(test_surface &t, uint x, uint y, uint w, uint h, uint x2, uint y2) {
    if (x >= t.width || x2 >= t.width || y >= t.height || y2 >= t.height || !w || !h) {
        return;
    }
    w = (uint)min64(w, min64(t.width - x, t.width - x2));
    h = (uint)min64(h, min64(t.height - y, t.height - y2));

    // read the whole source first, so overlap doesn't matter
    uint32_t *tmp = static_cast<uint32_t *>(malloc(sizeof(uint32_t) * w * h));
    if (!tmp) {
        return;
    }
    for (uint j = 0; j < h; j++) {
        for (uint i = 0; i < w; i++) {
            tmp[j * w + i] = t.mget(x + i, y + j);
        }
    }
    for (uint j = 0; j < h; j++) {
        for (uint i = 0; i < w; i++) {
            t.mset(x2 + i, y2 + j, tmp[j * w + i]);
        }
    }
    free(tmp);
}

// a source and destination offset from each other by up to a few pixels each way, so
// most copies overlap, plus a share of unrelated ones
void random_copy(const test_surface &t, uint *x, uint *y, uint *w, uint *h, uint *x2, uint *y2) {
    *x = random_coord(t.width);
    *y = random_coord(t.height);
    *w = rng_below(t.width + 4);
    *h = rng_below(t.height + 4);
    if (rng_below(4) == 0) {
        *x2 = random_coord(t.width);
        *y2 = random_coord(t.height);
    } else {
        *x2 = (uint)((int)*x + (int)rng_below(19) - 9);
        *y2 = (uint)((int)*y + (int)rng_below(7) - 3);
    }
}

bool copyrect_matches_model() {
    BEGIN_TEST;

    rng_seed(6);
    for (auto f : kFormats) {
        test_surface t{};
        ASSERT_TRUE(t.init(f, 41, 17), "surface");
        for (int n = 0; n < 80; n++) {
            uint x, y, w, h, x2, y2;
            random_copy(t, &x, &y, &w, &h, &x2, &y2);
            gfx_copyrect(t.s, x, y, w, h, x2, y2);
            model_copyrect(t, x, y, w, h, x2, y2);
            if (!t.matches("copyrect")) {
                unittest_printf("copy %u,%u %ux%u to %u,%u\n", x, y, w, h, x2, y2);
                all_ok = false;
                break;
            }
        }
        t.destroy();
    }

    END_TEST;
}

bool copyrect_every_direction() {
    BEGIN_TEST;

    // one overlapping copy in each of the eight directions, and in place
    rng_seed(7);
    for (auto f : kFormats) {
        for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++) {
                test_surface t{};
                ASSERT_TRUE(t.init(f, 40, 12), "surface");
                const uint x = 8, y = 3, x2 = (uint)(8 + dx * 3), y2 = (uint)(3 + dy * 2);
                gfx_copyrect(t.s, x, y, 24, 7, x2, y2);
                model_copyrect(t, x, y, 24, 7, x2, y2);
                if (!t.matches("copyrect direction")) {
                    unittest_printf("dx %d dy %d\n", dx, dy);
                    all_ok = false;
                }
                t.destroy();
            }
        }
    }

    END_TEST;
}

bool copyrect_mono1_aligned() {
    BEGIN_TEST;

    // whole bytes take mono1's memmove path
    rng_seed(8);
    for (int n = 0; n < 30; n++) {
        test_surface t{};
        ASSERT_TRUE(t.init(GFX_FORMAT_MONO_1, 64, 10), "surface");
        const uint x = rng_below(8) * 8, x2 = rng_below(8) * 8, w = (1 + rng_below(8)) * 8;
        const uint y = rng_below(t.height), y2 = rng_below(t.height), h = rng_below(t.height);
        gfx_copyrect(t.s, x, y, w, h, x2, y2);
        model_copyrect(t, x, y, w, h, x2, y2);
        if (!t.matches("aligned copyrect")) {
            unittest_printf("copy %u,%u %ux%u to %u,%u\n", x, y, w, h, x2, y2);
            all_ok = false;
        }
        t.destroy();
    }

    END_TEST;
}

bool clipping_huge_sizes() {
    BEGIN_TEST;

    // sizes whose end coordinate wraps a uint must still clip to the surface
    rng_seed(9);
    for (auto f : kFormats) {
        test_surface t{};
        ASSERT_TRUE(t.init(f, 21, 9), "surface");
        const uint huge[] = {UINT_MAX, UINT_MAX - 3, UINT_MAX - 20};
        for (auto big : huge) {
            const uint32_t c = random_color(f);
            gfx_fillrect(t.s, 5, 2, big, 3, c);
            model_fillrect(t, 5, 2, big, 3, c);
            gfx_fillrect(t.s, 1, 4, 2, big, c);
            model_fillrect(t, 1, 4, 2, big, c);
            gfx_copyrect(t.s, 3, 1, big, big, 6, 2);
            model_copyrect(t, 3, 1, big, big, 6, 2);
        }
        EXPECT_TRUE(t.matches("huge sizes"));
        t.destroy();
    }

    END_TEST;
}

// Bresenham from the midpoint, both endpoints drawn; a line with an endpoint off the
// surface draws nothing
void model_line(test_surface &t, uint x1, uint y1, uint x2, uint y2, uint32_t color) {
    if (x1 >= t.width || x2 >= t.width || y1 >= t.height || y2 >= t.height) {
        return;
    }
    const uint32_t v = model_convert(t.format, color);
    const int dx = (int)x2 - (int)x1, dy = (int)y2 - (int)y1;
    const int sx = (dx > 0) - (dx < 0), sy = (dy > 0) - (dy < 0);
    const int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
    int px = (int)x1, py = (int)y1;
    t.mset((uint)px, (uint)py, v);
    if (ax >= ay) {
        int err = ax / 2;
        for (int i = 0; i < ax; i++) {
            err += ay;
            if (err >= ax) {
                err -= ax;
                py += sy;
            }
            px += sx;
            t.mset((uint)px, (uint)py, v);
        }
    } else {
        int err = ay / 2;
        for (int i = 0; i < ay; i++) {
            err += ax;
            if (err >= ay) {
                err -= ay;
                px += sx;
            }
            py += sy;
            t.mset((uint)px, (uint)py, v);
        }
    }
}

bool line_matches_model() {
    BEGIN_TEST;

    rng_seed(10);
    for (auto f : kFormats) {
        test_surface t{};
        ASSERT_TRUE(t.init(f, 33, 21), "surface");
        // every octant from the middle, then random ones (some off the surface)
        static const int ends[][2] = {{30, 12}, {30, 2},  {20, 0},  {3, 0},   {0, 7},
                                      {0, 20},  {12, 20}, {29, 20}, {16, 10}, {16, 0}};
        for (auto &e : ends) {
            const uint32_t c = random_color(f);
            gfx_line(t.s, 16, 10, (uint)e[0], (uint)e[1], c);
            model_line(t, 16, 10, (uint)e[0], (uint)e[1], c);
        }
        for (int n = 0; n < 40; n++) {
            const uint x1 = random_coord(t.width), y1 = random_coord(t.height);
            const uint x2 = random_coord(t.width), y2 = random_coord(t.height);
            const uint32_t c = random_color(f);
            gfx_line(t.s, x1, y1, x2, y2, c);
            model_line(t, x1, y1, x2, y2, c);
        }
        EXPECT_TRUE(t.matches("line"));
        t.destroy();
    }

    END_TEST;
}

void model_mono_bitmap(test_surface &t, int x, int y, uint w, uint h, const uint8_t *bits,
                       uint stride, uint32_t fg, uint32_t bg, bool transparent) {
    for (uint j = 0; j < h; j++) {
        for (uint i = 0; i < w; i++) {
            const int64_t px = (int64_t)x + i, py = (int64_t)y + j;
            if (px < 0 || py < 0 || px >= t.width || py >= t.height) {
                continue;
            }
            if ((bits[j * stride + i / 8] >> (i % 8)) & 1) {
                t.mset((uint)px, (uint)py, model_convert(t.format, fg));
            } else if (!transparent) {
                t.mset((uint)px, (uint)py, model_convert(t.format, bg));
            }
        }
    }
}

bool mono_bitmap_matches_model() {
    BEGIN_TEST;

    rng_seed(13);
    uint8_t bits[3 * 20];
    for (auto &b : bits) {
        b = (uint8_t)rng();
    }
    for (auto f : kFormats) {
        test_surface t{};
        ASSERT_TRUE(t.init(f, 29, 17), "surface");
        for (int n = 0; n < 60; n++) {
            // partly off every edge, sometimes entirely off
            const int x = (int)rng_below(t.width + 24) - 20;
            const int y = (int)rng_below(t.height + 24) - 20;
            const uint w = 1 + rng_below(24), h = 1 + rng_below(20);
            const uint32_t fg = random_color(f), bg = random_color(f);
            const bool transparent = rng() & 1;
            gfx_draw_mono_bitmap(t.s, x, y, w, h, bits, 3, fg, bg, transparent);
            model_mono_bitmap(t, x, y, w, h, bits, 3, fg, bg, transparent);
            if (!t.matches("mono bitmap")) {
                unittest_printf("%ux%u at %d,%d%s\n", w, h, x, y, transparent ? " transparent" : "");
                all_ok = false;
                break;
            }
        }
        // coordinates far enough off to overflow a careless clip
        gfx_draw_mono_bitmap(t.s, INT_MIN, 2, 8, 2, bits, 3, 0xffffffff, 0, false);
        gfx_draw_mono_bitmap(t.s, 2, INT_MIN, 8, 2, bits, 3, 0xffffffff, 0, false);
        gfx_draw_mono_bitmap(t.s, -4, 1, UINT_MAX, 2, bits, 3, 0xffffffff, 0, true);
        model_mono_bitmap(t, -4, 1, t.width + 4, 2, bits, 3, 0xffffffff, 0, true);
        EXPECT_TRUE(t.matches("mono bitmap far off"));
        t.destroy();
    }

    END_TEST;
}

void model_blit(test_surface &dst, const test_surface &src, uint dx, uint dy) {
    if (dx >= dst.width || dy >= dst.height) {
        return;
    }
    const uint w = (uint)min64(src.width, dst.width - dx);
    const uint h = (uint)min64(src.height, dst.height - dy);
    for (uint j = 0; j < h; j++) {
        for (uint i = 0; i < w; i++) {
            dst.mset(dx + i, dy + j, src.get(src.mem + kGuard, i, j));
        }
    }
}

// every format but ARGB 8888 blends onto its own format as a copy
bool blend_copies_opaque_formats() {
    BEGIN_TEST;

    rng_seed(5);
    for (auto f : kFormats) {
        if (f == GFX_FORMAT_ARGB_8888) {
            continue;
        }
        test_surface dst{}, src{};
        ASSERT_TRUE(dst.init(f, 30, 20), "dst");
        ASSERT_TRUE(src.init(f, 11, 7), "src");
        for (int n = 0; n < 12; n++) {
            const uint dx = random_coord(dst.width), dy = random_coord(dst.height);
            gfx_surface_blend(dst.s, src.s, dx, dy);
            model_blit(dst, src, dx, dy);
        }
        EXPECT_TRUE(dst.matches("blend"));
        EXPECT_TRUE(src.matches("blend source"));
        dst.destroy();
        src.destroy();
    }

    END_TEST;
}

// the ARGB 8888 colour a stored value stands for: opaque, each component widened by
// repeating its bits
uint32_t model_to_argb(gfx_format f, uint32_t p) {
    auto widen = [](uint32_t v, uint bits) {
        uint32_t out = 0;
        for (int shift = 8 - (int)bits; shift > -(int)bits; shift -= (int)bits) {
            out |= shift >= 0 ? v << shift : v >> -shift;
        }
        return out & 0xff;
    };
    auto rgb = [](uint32_t r, uint32_t g, uint32_t b) { return 0xff000000 | r << 16 | g << 8 | b; };
    switch (f) {
        case GFX_FORMAT_RGB_565:
            return rgb(widen(p >> 11, 5), widen((p >> 5) & 0x3f, 6), widen(p & 0x1f, 5));
        case GFX_FORMAT_RGB_332:
            return rgb(widen(p >> 5, 3), widen((p >> 2) & 0x7, 3), widen(p & 0x3, 2));
        case GFX_FORMAT_RGB_2220:
            return rgb(widen(p >> 6, 2), widen((p >> 4) & 0x3, 2), widen((p >> 2) & 0x3, 2));
        case GFX_FORMAT_ARGB_8888:
        case GFX_FORMAT_RGB_x888: return p;
        case GFX_FORMAT_MONO: return rgb(p, p, p);
        case GFX_FORMAT_MONO_1: return p ? 0xffffffff : 0xff000000;
        default: return 0;
    }
}

// source over destination, non premultiplied, rounded to nearest; the colour treats the
// destination as opaque, the alpha composes
uint32_t model_over(uint32_t d, uint32_t src) {
    const uint32_t a = src >> 24;
    uint32_t out = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        const uint32_t sc = (src >> shift) & 0xff, dc = (d >> shift) & 0xff;
        out |= ((sc * a + dc * (255 - a) + 127) / 255) << shift;
    }
    const uint32_t da = d >> 24;
    return out | (a + (da * (255 - a) + 127) / 255) << 24;
}

bool blend_argb_onto_every_format() {
    BEGIN_TEST;

    rng_seed(11);
    for (auto f : kFormats) {
        test_surface dst{}, src{};
        ASSERT_TRUE(dst.init(f, 24, 16), "dst");
        ASSERT_TRUE(src.init(GFX_FORMAT_ARGB_8888, 9, 6), "src");
        // the noise covers mid alphas; make sure of the two ends
        src.set(src.mem + kGuard, 0, 0, 0x00123456);
        src.set(src.mem + kGuard, 1, 0, 0xff654321);
        src.set(src.mem + kGuard, 2, 0, 0x01ffffff);
        src.set(src.mem + kGuard, 3, 0, 0xfe000000);
        memcpy(src.model, src.mem, src.len + 2 * kGuard);
        for (int n = 0; n < 10; n++) {
            const uint dx = random_coord(dst.width), dy = random_coord(dst.height);
            gfx_surface_blend(dst.s, src.s, dx, dy);
            if (dx < dst.width && dy < dst.height) {
                const uint w = (uint)min64(src.width, dst.width - dx);
                const uint h = (uint)min64(src.height, dst.height - dy);
                for (uint j = 0; j < h; j++) {
                    for (uint i = 0; i < w; i++) {
                        const uint32_t s = src.get(src.mem + kGuard, i, j);
                        if ((s >> 24) == 0) {
                            continue; // transparent leaves every bit of the target alone
                        }
                        const uint32_t under = model_to_argb(f, dst.mget(dx + i, dy + j));
                        dst.mset(dx + i, dy + j, model_convert(f, model_over(under, s)));
                    }
                }
            }
            if (!dst.matches("argb blend")) {
                unittest_printf("blend at %u,%u\n", dx, dy);
                all_ok = false;
                break;
            }
        }
        EXPECT_TRUE(src.matches("argb blend source"));
        dst.destroy();
        src.destroy();
    }

    END_TEST;
}

bool blend_other_formats_leaves_target() {
    BEGIN_TEST;

    rng_seed(12);
    test_surface dst{}, src{};
    ASSERT_TRUE(dst.init(GFX_FORMAT_RGB_332, 16, 8), "dst");
    ASSERT_TRUE(src.init(GFX_FORMAT_RGB_565, 4, 4), "src");
    gfx_surface_blend(dst.s, src.s, 2, 2);
    EXPECT_TRUE(dst.matches("mismatched blend"));
    dst.destroy();
    src.destroy();

    END_TEST;
}

BEGIN_TEST_CASE(gfx_tests)
RUN_TEST(fillrect_matches_model)
RUN_TEST(fillrect_mono1_aligned)
RUN_TEST(putpixel_matches_model)
RUN_TEST(color_conversion)
RUN_TEST(copyrect_matches_model)
RUN_TEST(copyrect_every_direction)
RUN_TEST(copyrect_mono1_aligned)
RUN_TEST(clipping_huge_sizes)
RUN_TEST(line_matches_model)
RUN_TEST(mono_bitmap_matches_model)
RUN_TEST(blend_copies_opaque_formats)
RUN_TEST(blend_argb_onto_every_format)
RUN_TEST(blend_other_formats_leaves_target)
END_TEST_CASE(gfx_tests)

} // namespace
