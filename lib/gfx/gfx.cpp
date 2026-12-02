/*
 * Copyright (c) 2008-2010, 2015, 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/**
 * @defgroup graphics Graphics
 *
 * @{
 */

/**
 * @file
 * @brief  Graphics drawing library
 */

// The C entry points clip, convert the ARGB colour once with the surface's format, and call
// through the surface's ops table. Each table is put together from two kinds of template:
//
// - format traits (fmt_*): how an ARGB colour is stored, and which storage it uses
// - storage (store_*): fill, copy and line on stored pixel values, which only depend on the
//   pixel size, so there is one copy of each per size rather than per format
//
// MONO_1 is a storage of its own, since its pixels are bits.

#include <arch/ops.h>
#include <assert.h>
#include <dev/display.h>
#include <lib/gfx.h>
#include <lk/debug.h>
#include <lk/trace.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define LOCAL_TRACE 0

// per-format routines, called with clipped coordinates
struct gfx_ops {
    uint32_t (*translate_color)(uint32_t argb);
    void (*putpixel)(gfx_surface *s, uint x, uint y, uint32_t argb);
    // the rest take an already converted pixel value
    void (*fillrect)(gfx_surface *s, uint x, uint y, uint w, uint h, uint32_t pixel);
    void (*copyrect)(gfx_surface *s, uint x, uint y, uint w, uint h, uint x2, uint y2);
    void (*line)(gfx_surface *s, uint x1, uint y1, uint x2, uint y2, uint32_t pixel);
    // all of src (clipped to w x h) to dx, dy: a surface of the same format, copied
    void (*blit)(gfx_surface *dst, const gfx_surface *src, uint dx, uint dy, uint w, uint h);
    // an ARGB 8888 surface, blended by its alpha
    void (*blend_argb)(gfx_surface *dst, const gfx_surface *src, uint dx, uint dy, uint w,
                       uint h);
    // a 1bpp bitmap (LSB leftmost) from column skip of each row; clear bits are left alone
    // when transparent
    void (*mono_bitmap)(gfx_surface *s, uint x, uint y, uint w, uint h, const uint8_t *bits,
                        uint bits_stride, uint skip, uint32_t fg, uint32_t bg, bool transparent);
    uint pixelsize;
};

namespace {

// a register sized word for filling, allowed to alias the pixels it overwrites
typedef unsigned long __attribute__((may_alias)) fill_word;

template <typename T>
inline T *pixel_at(gfx_surface *s, uint x, uint y) {
    return static_cast<T *>(s->ptr) + (size_t)y * s->stride + x;
}

template <typename T>
inline const T *pixel_at(const gfx_surface *s, uint x, uint y) {
    return static_cast<const T *>(s->ptr) + (size_t)y * s->stride + x;
}

// Fills spans of pixels of a whole byte size with one value. The value is looked at once,
// when constructed, so a rect classifies it once and then fills each row inline.
template <typename T>
class span_filler {
public:
    explicit span_filler(T v) : v_(v) {
        // a value whose bytes are all the same, black and white included, is a memset
        bytes_same_ = true;
        for (size_t i = 1; i < sizeof(T); i++) {
            bytes_same_ = bytes_same_ && (uint8_t)(v >> (8 * i)) == (uint8_t)v;
        }
        // the value repeated across a word, when more than one fits
        word_ = v;
        if constexpr (kPerWord > 1) {
            for (size_t i = 1; i < kPerWord; i++) {
                word_ = (word_ << (8 * sizeof(T))) | v;
            }
        }
    }

    __ALWAYS_INLINE void fill(T *p, size_t n) const {
        // short spans (glyphs, small rects) aren't worth any setup
        if (n * sizeof(T) <= 32) {
            while (n-- > 0) {
                *p++ = v_;
            }
            return;
        }
        if (bytes_same_) {
            memset(p, (uint8_t)v_, n * sizeof(T));
            return;
        }
        if constexpr (kPerWord > 1) {
            // a word at a time once aligned; a buffer that isn't T aligned never gets there and
            // is filled a pixel at a time
            while (n > 0 && ((uintptr_t)p % sizeof(fill_word)) != 0) {
                *p++ = v_;
                n--;
            }
            fill_word *wp = reinterpret_cast<fill_word *>(p);
            const size_t words = n / kPerWord;
            for (size_t i = 0; i < words; i++) {
                wp[i] = word_;
            }
            p += words * kPerWord;
            n -= words * kPerWord;
        }
        while (n-- > 0) {
            *p++ = v_;
        }
    }

private:
    static constexpr size_t kPerWord = sizeof(fill_word) / sizeof(T);

    T v_;
    bool bytes_same_;
    fill_word word_;
};

// Bresenham from the midpoint, both ends drawn. The cursor plots the current pixel and
// steps by one pixel in x or y, either sign.
template <typename Cursor>
void bresenham(Cursor c, uint x1, uint y1, uint x2, uint y2) {
    const int dx = (int)x2 - (int)x1;
    const int dy = (int)y2 - (int)y1;
    const int sx = (dx > 0) - (dx < 0);
    const int sy = (dy > 0) - (dy < 0);
    const uint ax = (uint)(dx < 0 ? -dx : dx);
    const uint ay = (uint)(dy < 0 ? -dy : dy);

    c.plot();
    if (ax >= ay) {
        uint err = ax / 2;
        for (uint i = 0; i < ax; i++) {
            err += ay;
            if (err >= ax) {
                err -= ax;
                c.step_y(sy);
            }
            c.step_x(sx);
            c.plot();
        }
    } else {
        uint err = ay / 2;
        for (uint i = 0; i < ay; i++) {
            err += ax;
            if (err >= ay) {
                err -= ay;
                c.step_x(sx);
            }
            c.step_y(sy);
            c.plot();
        }
    }
}

// a 1bpp bitmap a pixel at a time through the storage's row
template <typename S>
void mono_bitmap_generic(gfx_surface *s, uint x, uint y, uint w, uint h, const uint8_t *bits,
                 uint bits_stride, uint skip, uint32_t fg, uint32_t bg, bool transparent) {
    for (uint j = 0; j < h; j++, bits += bits_stride) {
        const typename S::row dp(s, x, y + j);
        for (uint i = 0; i < w; i++) {
            const uint b = skip + i;
            if ((bits[b >> 3] >> (b & 7)) & 1) {
                dp.set(i, fg);
            } else if (!transparent) {
                dp.set(i, bg);
            }
        }
    }
}

// pixels of 1, 2 or 4 bytes
template <typename T>
struct store_bytes {
    using pixel = T;

    static void set(gfx_surface *s, uint x, uint y, uint32_t v) { *pixel_at<T>(s, x, y) = (T)v; }
    static uint32_t get(const gfx_surface *s, uint x, uint y) { return *pixel_at<T>(s, x, y); }

    // pixels x.. of row y, indexed from 0
    struct row {
        T *p;
        row(gfx_surface *s, uint x, uint y) : p(pixel_at<T>(s, x, y)) {}
        uint32_t get(uint i) const { return p[i]; }
        void set(uint i, uint32_t v) const { p[i] = (T)v; }
    };

    static void mono_bitmap(gfx_surface *s, uint x, uint y, uint w, uint h, const uint8_t *bits,
                            uint bits_stride, uint skip, uint32_t fg, uint32_t bg,
                            bool transparent) {
        mono_bitmap_generic<store_bytes>(s, x, y, w, h, bits, bits_stride, skip, fg, bg,
                                         transparent);
    }

    static void blit(gfx_surface *d, const gfx_surface *src, uint dx, uint dy, uint w, uint h) {
        for (uint j = 0; j < h; j++) {
            memmove(pixel_at<T>(d, dx, dy + j), pixel_at<T>(src, 0, j), (size_t)w * sizeof(T));
        }
    }

    static void fillrect(gfx_surface *s, uint x, uint y, uint w, uint h, uint32_t v) {
        const span_filler<T> filler((T)v);
        // a local copy: the pixel stores may alias the surface, so s->stride would be
        // reloaded every row
        const size_t stride = s->stride;
        T *row = pixel_at<T>(s, x, y);
        if (w == stride) {
            // whole rows with no padding are one span
            filler.fill(row, (size_t)w * h);
            return;
        }
        for (uint j = 0; j < h; j++, row += stride) {
            filler.fill(row, w);
        }
    }

    // a row at a time, bottom up when the copy moves down so no source row is overwritten
    // before it is read
    static void copyrect(gfx_surface *s, uint x, uint y, uint w, uint h, uint x2, uint y2) {
        const T *src = pixel_at<T>(s, x, y);
        T *dst = pixel_at<T>(s, x2, y2);
        if (w == s->stride) {
            // whole rows with no padding: one move
            memmove(dst, src, (size_t)w * h * sizeof(T));
            return;
        }
        const ptrdiff_t stride = s->stride;
        if (y2 > y) {
            src += stride * (h - 1);
            dst += stride * (h - 1);
            for (uint j = 0; j < h; j++, src -= stride, dst -= stride) {
                memmove(dst, src, (size_t)w * sizeof(T));
            }
        } else {
            for (uint j = 0; j < h; j++, src += stride, dst += stride) {
                memmove(dst, src, (size_t)w * sizeof(T));
            }
        }
    }

    struct cursor {
        T *p;
        ptrdiff_t stride;
        T v;
        void plot() { *p = v; }
        void step_x(int d) { p += d; }
        void step_y(int d) { p += d * stride; }
    };

    static void line(gfx_surface *s, uint x1, uint y1, uint x2, uint y2, uint32_t v) {
        if (y1 == y2) {
            span_filler<T>((T)v).fill(pixel_at<T>(s, MIN(x1, x2), y1),
                                      (size_t)(MAX(x1, x2) - MIN(x1, x2)) + 1);
            return;
        }
        bresenham(cursor{pixel_at<T>(s, x1, y1), (ptrdiff_t)s->stride, (T)v}, x1, y1, x2, y2);
    }
};

// 8 pixels a byte
struct store_mono1 {
    using pixel = uint8_t;

    // the bits of a byte from pixel `from` (0-7) to the end, and before pixel `to` (1-8)
    static uint8_t mask_from(uint from) {
#ifdef GFX_MONO1_LSB_FIRST
        return (uint8_t)(0xffu << from);
#else
        return (uint8_t)(0xffu >> from);
#endif
    }
    static uint8_t mask_to(uint to) {
#ifdef GFX_MONO1_LSB_FIRST
        return (uint8_t)(0xffu >> (8 - to));
#else
        return (uint8_t)(0xffu << (8 - to));
#endif
    }
    static uint8_t bit(uint x) { return (uint8_t)(mask_from(x & 7) & mask_to((x & 7) + 1)); }

    static uint8_t *row_at(gfx_surface *s, uint y) {
        return static_cast<uint8_t *>(s->ptr) + (size_t)y * s->stride;
    }

    static void set(gfx_surface *s, uint x, uint y, uint32_t v) {
        uint8_t *p = row_at(s, y) + (x >> 3);
        if (v) {
            *p |= bit(x);
        } else {
            *p &= (uint8_t)~bit(x);
        }
    }

    static uint32_t get(const gfx_surface *s, uint x, uint y) {
        const uint8_t *row = static_cast<const uint8_t *>(s->ptr) + (size_t)y * s->stride;
        return (row[x >> 3] & bit(x)) ? 1 : 0;
    }

    // pixels x.. of row y, indexed from 0
    struct row {
        uint8_t *p;
        uint x;
        row(gfx_surface *s, uint x_, uint y) : p(row_at(s, y)), x(x_) {}
        uint32_t get(uint i) const { return (p[(x + i) >> 3] & bit(x + i)) ? 1 : 0; }
        void set(uint i, uint32_t v) const {
            if (v) {
                p[(x + i) >> 3] |= bit(x + i);
            } else {
                p[(x + i) >> 3] &= (uint8_t)~bit(x + i);
            }
        }
    };

    static void blit(gfx_surface *d, const gfx_surface *src, uint dx, uint dy, uint w, uint h) {
        // a destination on a byte boundary takes whole bytes, the rest goes a pixel at a time
        const uint whole = ((dx & 7) == 0) ? (w & ~7u) : 0;
        for (uint j = 0; j < h; j++) {
            if (whole) {
                memmove(row_at(d, dy + j) + (dx >> 3),
                        static_cast<const uint8_t *>(src->ptr) + (size_t)j * src->stride,
                        whole >> 3);
            }
            for (uint i = whole; i < w; i++) {
                set(d, dx + i, dy + j, get(src, i, j));
            }
        }
    }

    static uint8_t reverse8(uint8_t v) {
        v = (uint8_t)((v & 0xf0) >> 4 | (v & 0x0f) << 4);
        v = (uint8_t)((v & 0xcc) >> 2 | (v & 0x33) << 2);
        return (uint8_t)((v & 0xaa) >> 1 | (v & 0x55) << 1);
    }

    // a destination byte's worth of pixels at a time: their source bits pulled out, moved into
    // place and written under one mask
    static void mono_bitmap(gfx_surface *s, uint x, uint y, uint w, uint h, const uint8_t *bits,
                            uint bits_stride, uint skip, uint32_t fg, uint32_t bg,
                            bool transparent) {
        for (uint j = 0; j < h; j++, bits += bits_stride) {
            uint8_t *p = row_at(s, y + j) + (x >> 3);
            for (uint i = 0; i < w; p++) {
                const uint at = (x + i) & 7;          // first pixel's place in this byte
                const uint n = MIN(8 - at, w - i);    // pixels in this byte
                const uint b = skip + i;              // first pixel's bit in the bitmap
                uint v = bits[b >> 3] >> (b & 7);
                if ((b & 7) + n > 8) {
                    v |= (uint)bits[(b >> 3) + 1] << (8 - (b & 7));
                }
                // pixel k at bit at + k, least significant first
                uint8_t set = (uint8_t)((v & ((1u << n) - 1)) << at);
                uint8_t mask = (uint8_t)(((1u << n) - 1) << at);
#ifndef GFX_MONO1_LSB_FIRST
                set = reverse8(set);
                mask = reverse8(mask);
#endif
                const uint8_t written = transparent ? set : mask;
                const uint8_t value = (uint8_t)((fg ? set : 0) | (!transparent && bg ? mask & ~set : 0));
                *p = (uint8_t)((*p & ~written) | value);
                i += n;
            }
        }
    }

    static void span(uint8_t *row, uint x, uint w, bool on) {
        const uint x1 = x + w;
        const uint b0 = x >> 3, b1 = (x1 - 1) >> 3;
        const auto apply = [on](uint8_t *p, uint8_t m) {
            if (on) {
                *p |= m;
            } else {
                *p &= (uint8_t)~m;
            }
        };
        if (b0 == b1) {
            apply(&row[b0], mask_from(x & 7) & mask_to(((x1 - 1) & 7) + 1));
            return;
        }
        apply(&row[b0], mask_from(x & 7));
        if (b1 > b0 + 1) {
            memset(&row[b0 + 1], on ? 0xff : 0, b1 - b0 - 1);
        }
        apply(&row[b1], mask_to(((x1 - 1) & 7) + 1));
    }

    static void fillrect(gfx_surface *s, uint x, uint y, uint w, uint h, uint32_t v) {
        uint8_t *row = row_at(s, y);
        const size_t stride = s->stride; // local: the stores may alias the surface
        if (((x | w) & 7) == 0) {
            // whole bytes, and whole rows with no padding as one memset
            const uint bytes = w >> 3;
            if (bytes == stride) {
                memset(row, v ? 0xff : 0, (size_t)bytes * h);
                return;
            }
            for (uint j = 0; j < h; j++, row += stride) {
                memset(row + (x >> 3), v ? 0xff : 0, bytes);
            }
            return;
        }
        for (uint j = 0; j < h; j++, row += stride) {
            span(row, x, w, v != 0);
        }
    }

    static void copyrect(gfx_surface *s, uint x, uint y, uint w, uint h, uint x2, uint y2) {
        const uint stride = s->stride;
        uint8_t *base = static_cast<uint8_t *>(s->ptr);

        // rows go bottom up when moving down, so no source row is overwritten before it is read
        const bool rows_up = y2 > y;

        // whole bytes are a memmove per row
        if (((x | x2 | w) & 7) == 0) {
            const uint bytes = w >> 3;
            for (uint n = 0; n < h; n++) {
                const uint i = rows_up ? h - 1 - n : n;
                memmove(base + (y2 + i) * stride + (x2 >> 3), base + (y + i) * stride + (x >> 3),
                        bytes);
            }
            return;
        }

        // per pixel; within a row only an in-place move to the right has to run right to left
        const bool cols_left = (y2 == y) && (x2 > x);
        for (uint n = 0; n < h; n++) {
            const uint i = rows_up ? h - 1 - n : n;
            const uint8_t *src_row = base + (y + i) * stride;
            uint8_t *dst_row = base + (y2 + i) * stride;
            for (uint m = 0; m < w; m++) {
                const uint j = cols_left ? w - 1 - m : m;
                const uint sx = x + j, dx = x2 + j;
                if (src_row[sx >> 3] & bit(sx)) {
                    dst_row[dx >> 3] |= bit(dx);
                } else {
                    dst_row[dx >> 3] &= (uint8_t)~bit(dx);
                }
            }
        }
    }

    struct cursor {
        gfx_surface *s;
        uint x, y;
        uint32_t v;
        void plot() { set(s, x, y, v); }
        void step_x(int d) { x += (uint)d; }
        void step_y(int d) { y += (uint)d; }
    };

    static void line(gfx_surface *s, uint x1, uint y1, uint x2, uint y2, uint32_t v) {
        if (y1 == y2) {
            span(row_at(s, y1), MIN(x1, x2), MAX(x1, x2) - MIN(x1, x2) + 1, v != 0);
            return;
        }
        bresenham(cursor{s, x1, y1, v}, x1, y1, x2, y2);
    }
};

// v / 255 rounded to nearest, exact for v in [0, 255 * 255]
inline uint32_t div255_round(uint32_t v) {
    v += 128;
    return (v + (v >> 8)) >> 8;
}

// source over destination, non premultiplied. The colour treats the destination as
// opaque; the alpha composes, so an opaque destination stays opaque. Red and blue go
// through together, 16 bits apart, which is room for each product and the rounding.
__ALWAYS_INLINE inline uint32_t alpha32_over(uint32_t dest, uint32_t src) {
    const uint32_t a = src >> 24;
    const uint32_t ainv = 255 - a;

    uint32_t rb = (src & 0xff00ff) * a + (dest & 0xff00ff) * ainv + 0x800080;
    rb = ((rb + ((rb >> 8) & 0xff00ff)) >> 8) & 0xff00ff;
    const uint32_t g = div255_round(((src >> 8) & 0xff) * a + ((dest >> 8) & 0xff) * ainv);

    return (a + div255_round((dest >> 24) * ainv)) << 24 | rb | g << 8;
}

// colour formats: how an ARGB 8888 colour is stored, and in what, and back (opaque, the
// components widened by repeating their bits)

struct fmt_rgb565 {
    using store = store_bytes<uint16_t>;
    static constexpr uint32_t from_argb(uint32_t c) {
        return ((c >> 3) & 0x1f) | ((c >> 10) & 0x3f) << 5 | ((c >> 19) & 0x1f) << 11;
    }
    static constexpr uint32_t to_argb(uint32_t p) {
        const uint32_t r = (p >> 11) & 0x1f, g = (p >> 5) & 0x3f, b = p & 0x1f;
        return 0xff000000 | ((r << 3) | (r >> 2)) << 16 | ((g << 2) | (g >> 4)) << 8 |
               ((b << 3) | (b >> 2));
    }
};

struct fmt_rgb332 {
    using store = store_bytes<uint8_t>;
    static constexpr uint32_t from_argb(uint32_t c) {
        return ((c >> 6) & 0x3) | ((c >> 13) & 0x7) << 2 | ((c >> 21) & 0x7) << 5;
    }
    static constexpr uint32_t to_argb(uint32_t p) {
        const uint32_t r = (p >> 5) & 0x7, g = (p >> 2) & 0x7, b = p & 0x3;
        return 0xff000000 | ((r << 5) | (r << 2) | (r >> 1)) << 16 |
               ((g << 5) | (g << 2) | (g >> 1)) << 8 | (b * 0x55);
    }
};

struct fmt_rgb2220 {
    using store = store_bytes<uint8_t>;
    static constexpr uint32_t from_argb(uint32_t c) {
        return ((c >> 6) & 0x3) << 2 | ((c >> 14) & 0x3) << 4 | ((c >> 22) & 0x3) << 6;
    }
    static constexpr uint32_t to_argb(uint32_t p) {
        return 0xff000000 | (((p >> 6) & 0x3) * 0x55) << 16 | (((p >> 4) & 0x3) * 0x55) << 8 |
               (((p >> 2) & 0x3) * 0x55);
    }
};

// ARGB 8888 and xRGB 8888 both store the colour as given
struct fmt_argb8888 {
    using store = store_bytes<uint32_t>;
    static constexpr uint32_t from_argb(uint32_t c) { return c; }
    static constexpr uint32_t to_argb(uint32_t p) { return p; }
};

// Rec. 709 luma
struct fmt_mono8 {
    using store = store_bytes<uint8_t>;
    static constexpr uint32_t from_argb(uint32_t c) {
        return (((c >> 16) & 0xff) * 218 + ((c >> 8) & 0xff) * 732 + (c & 0xff) * 74) >> 10;
    }
    static constexpr uint32_t to_argb(uint32_t p) { return 0xff000000 | (p & 0xff) * 0x010101; }
};

// any colour but black is on
struct fmt_mono1 {
    using store = store_mono1;
    static constexpr uint32_t from_argb(uint32_t c) { return (c & 0x00ffffff) ? 1 : 0; }
    static constexpr uint32_t to_argb(uint32_t p) { return p ? 0xffffffff : 0xff000000; }
};

template <typename F>
uint32_t translate(uint32_t argb) {
    return F::from_argb(argb);
}

template <typename F>
void putpixel(gfx_surface *s, uint x, uint y, uint32_t argb) {
    F::store::set(s, x, y, F::from_argb(argb));
}

template <typename F>
void blend_argb(gfx_surface *d, const gfx_surface *src, uint dx, uint dy, uint w, uint h) {
    using row = typename F::store::row;
    for (uint j = 0; j < h; j++) {
        const uint32_t *sp = pixel_at<uint32_t>(src, 0, j);
        const row dp(d, dx, dy + j);
        for (uint i = 0; i < w; i++) {
            const uint32_t c = sp[i];
            const uint32_t a = c >> 24;
            if (a == 0) {
                continue;
            }
            if (a != 255) {
                dp.set(i, F::from_argb(alpha32_over(F::to_argb(dp.get(i)), c)));
            } else {
                dp.set(i, F::from_argb(c));
            }
        }
    }
}


template <typename F>
constexpr gfx_ops make_ops(uint pixelsize) {
    using S = typename F::store;
    return gfx_ops{
        &translate<F>, &putpixel<F>, &S::fillrect,     &S::copyrect,       &S::line,
        &S::blit,      &blend_argb<F>, &S::mono_bitmap, pixelsize,
    };
}

// Only the formats named in GFX_FORMATS (lib/gfx/late.mk) are built. ARGB 8888 and xRGB 8888
// share a table, so naming either gives both (ARGB sources blend onto an xRGB display).
#if GFX_FORMAT_ENABLE_ARGB_8888 || GFX_FORMAT_ENABLE_RGB_X888
#define GFX_TABLE_ARGB8888 1
#endif

#if GFX_FORMAT_ENABLE_RGB_565
constexpr gfx_ops ops_rgb565 = make_ops<fmt_rgb565>(2);
#endif
#if GFX_FORMAT_ENABLE_RGB_332
constexpr gfx_ops ops_rgb332 = make_ops<fmt_rgb332>(1);
#endif
#if GFX_FORMAT_ENABLE_RGB_2220
constexpr gfx_ops ops_rgb2220 = make_ops<fmt_rgb2220>(1);
#endif
#if GFX_TABLE_ARGB8888
constexpr gfx_ops ops_argb8888 = make_ops<fmt_argb8888>(4);
#endif
#if GFX_FORMAT_ENABLE_MONO
constexpr gfx_ops ops_mono8 = make_ops<fmt_mono8>(1);
#endif
#if GFX_FORMAT_ENABLE_MONO_1
constexpr gfx_ops ops_mono1 = make_ops<fmt_mono1>(1);
#endif

// With a single table built, every surface uses it: the entry points call it directly rather
// than through the surface, so the calls can be inlined.
#if GFX_FORMAT_ENABLE_RGB_565 + GFX_FORMAT_ENABLE_RGB_332 + GFX_FORMAT_ENABLE_RGB_2220 + \
        GFX_TABLE_ARGB8888 + GFX_FORMAT_ENABLE_MONO + GFX_FORMAT_ENABLE_MONO_1 == 1
#if GFX_FORMAT_ENABLE_RGB_565
constexpr const gfx_ops *kOnlyOps = &ops_rgb565;
#elif GFX_FORMAT_ENABLE_RGB_332
constexpr const gfx_ops *kOnlyOps = &ops_rgb332;
#elif GFX_FORMAT_ENABLE_RGB_2220
constexpr const gfx_ops *kOnlyOps = &ops_rgb2220;
#elif GFX_TABLE_ARGB8888
constexpr const gfx_ops *kOnlyOps = &ops_argb8888;
#elif GFX_FORMAT_ENABLE_MONO
constexpr const gfx_ops *kOnlyOps = &ops_mono8;
#else
constexpr const gfx_ops *kOnlyOps = &ops_mono1;
#endif
constexpr bool kSingleTable = true;
#else
constexpr const gfx_ops *kOnlyOps = nullptr;
constexpr bool kSingleTable = false;
#endif

inline const gfx_ops *ops_of(const gfx_surface *s) {
    if constexpr (kSingleTable) {
        return kOnlyOps;
    } else {
        return s->ops;
    }
}

// the table for a format, or null if it isn't built
const gfx_ops *ops_for(gfx_format format) {
    switch (format) {
#if GFX_FORMAT_ENABLE_RGB_565
        case GFX_FORMAT_RGB_565: return &ops_rgb565;
#endif
#if GFX_FORMAT_ENABLE_RGB_332
        case GFX_FORMAT_RGB_332: return &ops_rgb332;
#endif
#if GFX_FORMAT_ENABLE_RGB_2220
        case GFX_FORMAT_RGB_2220: return &ops_rgb2220;
#endif
#if GFX_TABLE_ARGB8888
        case GFX_FORMAT_ARGB_8888:
        case GFX_FORMAT_RGB_x888: return &ops_argb8888;
#endif
#if GFX_FORMAT_ENABLE_MONO
        case GFX_FORMAT_MONO: return &ops_mono8;
#endif
#if GFX_FORMAT_ENABLE_MONO_1
        case GFX_FORMAT_MONO_1: return &ops_mono1;
#endif
        default: return nullptr;
    }
}

} // namespace

/**
 * @brief  Copy a rectangle of pixels from one part of the display to another.
 */
void gfx_copyrect(gfx_surface *surface, uint x, uint y, uint width, uint height, uint x2, uint y2) {
    if (x >= surface->width || x2 >= surface->width) {
        return;
    }
    if (y >= surface->height || y2 >= surface->height) {
        return;
    }
    if (width == 0 || height == 0) {
        return;
    }

    // clip the size to both source and destination
    width = MIN(width, MIN(surface->width - x, surface->width - x2));
    height = MIN(height, MIN(surface->height - y, surface->height - y2));

    ops_of(surface)->copyrect(surface, x, y, width, height, x2, y2);
}

/**
 * @brief  Fill a rectangle on the screen with a constant color.
 */
void gfx_fillrect(gfx_surface *surface, uint x, uint y, uint width, uint height, uint color) {
    LTRACEF("surface %p, x %u y %u w %u h %u c %u\n", surface, x, y, width, height, color);
    if (unlikely(x >= surface->width) || y >= surface->height) {
        return;
    }
    if (width == 0 || height == 0) {
        return;
    }

    width = MIN(width, surface->width - x);
    height = MIN(height, surface->height - y);

    ops_of(surface)->fillrect(surface, x, y, width, height, ops_of(surface)->translate_color(color));
}

/**
 * @brief  Write a single pixel to the screen.
 */
void gfx_putpixel(gfx_surface *surface, uint x, uint y, uint color) {
    if (unlikely(x >= surface->width) || y >= surface->height) {
        return;
    }

    ops_of(surface)->putpixel(surface, x, y, color);
}

void gfx_line(gfx_surface *surface, uint x1, uint y1, uint x2, uint y2, uint color) {
    if (unlikely(x1 >= surface->width) || unlikely(x2 >= surface->width)) {
        return;
    }
    if (y1 >= surface->height || y2 >= surface->height) {
        return;
    }

    ops_of(surface)->line(surface, x1, y1, x2, y2, ops_of(surface)->translate_color(color));
}

void gfx_draw_mono_bitmap(gfx_surface *surface, int x, int y, uint width, uint height,
                          const uint8_t *bits, uint bits_stride, uint32_t fg, uint32_t bg,
                          bool transparent) {
    // clip, columns and rows off the left and top skipped in the bitmap
    uint skip = 0;
    if (x < 0) {
        if ((uint)-(int64_t)x >= width) {
            return;
        }
        skip = (uint)-(int64_t)x;
        width -= skip;
        x = 0;
    }
    if (y < 0) {
        if ((uint)-(int64_t)y >= height) {
            return;
        }
        bits += (size_t)(uint)-(int64_t)y * bits_stride;
        height -= (uint)-(int64_t)y;
        y = 0;
    }
    if ((uint)x >= surface->width || (uint)y >= surface->height || width == 0 || height == 0) {
        return;
    }
    width = MIN(width, surface->width - (uint)x);
    height = MIN(height, surface->height - (uint)y);

    const gfx_ops *ops = ops_of(surface);
    ops->mono_bitmap(surface, (uint)x, (uint)y, width, height, bits, bits_stride, skip,
                     ops->translate_color(fg), transparent ? 0 : ops->translate_color(bg),
                     transparent);
}

void gfx_clear(gfx_surface *surface, uint color) {
    gfx_fillrect(surface, 0, 0, surface->width, surface->height, color);
    gfx_flush(surface);
}

bool gfx_format_supported(gfx_format format) {
    return ops_for(format) != nullptr;
}

uint32_t gfx_translate_color(const gfx_surface *surface, uint32_t color) {
    return ops_of(surface)->translate_color(color);
}

/**
 * @brief  Copy a surface onto another at destx, desty.
 *
 * An ARGB 8888 source blends by its alpha onto a target of any format; any other source
 * copies onto a target of the same format.
 */
void gfx_surface_blend(struct gfx_surface *target, struct gfx_surface *source, uint destx, uint desty) {
    LTRACEF("target %p, source %p, destx %u, desty %u\n", target, source, destx, desty);

    const bool blend = source->format == GFX_FORMAT_ARGB_8888;
    if (!blend && source->format != target->format) {
        dprintf(INFO, "gfx: no blend from format %d onto format %d\n", source->format,
                target->format);
        return;
    }

    if (destx >= target->width || desty >= target->height) {
        return;
    }
    const uint width = MIN(source->width, target->width - destx);
    const uint height = MIN(source->height, target->height - desty);

    if (blend) {
        ops_of(target)->blend_argb(target, source, destx, desty, width, height);
    } else {
        ops_of(target)->blit(target, source, destx, desty, width, height);
    }
}

/**
 * @brief  Ensure all graphics rendering is sent to display
 */
void gfx_flush(gfx_surface *surface) {
    arch_clean_cache_range((addr_t)surface->ptr, surface->len);

    if (surface->flush) {
        surface->flush(0, surface->height - 1);
    }
}

/**
 * @brief  Ensure that a sub-region of the display is up to date.
 */
void gfx_flush_rows(struct gfx_surface *surface, uint start, uint end) {
    if (start > end) {
        uint temp = start;
        start = end;
        end = temp;
    }

    if (start >= surface->height) {
        return;
    }
    if (end >= surface->height) {
        end = surface->height - 1;
    }

    uint32_t runlen = surface->stride * surface->pixelsize;
    arch_clean_cache_range((addr_t)surface->ptr + start * runlen, (end - start + 1) * runlen);

    if (surface->flush) {
        surface->flush(start, end);
    }
}

/**
 * @brief  Create a new graphics surface object
 */
gfx_surface *gfx_create_surface(void *ptr, uint width, uint height, uint stride, gfx_format format) {
    DEBUG_ASSERT(width > 0);
    DEBUG_ASSERT(height > 0);
    if (format == GFX_FORMAT_MONO_1) {
        DEBUG_ASSERT(stride >= ((width + 7) >> 3)); // 8 pixels per byte. Stride is ceil(width / 8) bytes
    } else {
        DEBUG_ASSERT(stride >= width);
    }

    DEBUG_ASSERT(format > GFX_FORMAT_NONE && format < GFX_FORMAT_MAX);
    const gfx_ops *ops = ops_for(format);
    if (!ops) {
        dprintf(INFO, "gfx: format %d is not built in; add it to GFX_FORMATS (lib/gfx/late.mk)\n",
                format);
        return nullptr;
    }

    gfx_surface *surface = static_cast<gfx_surface *>(malloc(sizeof(gfx_surface)));
    if (!surface) {
        return nullptr;
    }

    surface->free_on_destroy = false;
    surface->format = format;
    surface->width = width;
    surface->height = height;
    surface->stride = stride;
    surface->ops = ops;
    surface->pixelsize = ops->pixelsize;
    surface->len = (size_t)surface->height * surface->stride * surface->pixelsize;

    if (ptr == nullptr) {
        // allocate a buffer
        ptr = malloc(surface->len);
        if (!ptr) {
            free(surface);
            return nullptr;
        }
        surface->free_on_destroy = true;
    }
    surface->ptr = ptr;
    surface->flush = nullptr;

    return surface;
}

/**
 * @brief  Create a new graphics surface object from a display
 */
gfx_surface *gfx_create_surface_from_display(struct display_framebuffer *fb) {
    DEBUG_ASSERT(fb);
    gfx_format format;
    switch (fb->image.format) {
        case IMAGE_FORMAT_RGB_565:
            format = GFX_FORMAT_RGB_565;
            break;
        case IMAGE_FORMAT_RGB_332:
            format = GFX_FORMAT_RGB_332;
            break;
        case IMAGE_FORMAT_RGB_2220:
            format = GFX_FORMAT_RGB_2220;
            break;
        case IMAGE_FORMAT_ARGB_8888:
            format = GFX_FORMAT_ARGB_8888;
            break;
        case IMAGE_FORMAT_RGB_x888:
            format = GFX_FORMAT_RGB_x888;
            break;
        case IMAGE_FORMAT_MONO_8:
            format = GFX_FORMAT_MONO;
            break;
        case IMAGE_FORMAT_MONO_1:
            format = GFX_FORMAT_MONO_1;
            break;
        default:
            dprintf(INFO, "invalid graphics format)");
            DEBUG_ASSERT(0);
            return nullptr;
    }

    gfx_surface *surface = gfx_create_surface(fb->image.pixels, fb->image.width, fb->image.height,
                                              fb->image.stride, format);
    if (!surface) {
        return nullptr;
    }

    surface->flush = fb->flush;

    return surface;
}

/**
 * @brief  Destroy a graphics surface and free all resources allocated to it.
 *
 * @param  surface  Surface to destroy.  This pointer is no longer valid after
 *    this call.
 */
void gfx_surface_destroy(struct gfx_surface *surface) {
    if (surface->free_on_destroy) {
        free(surface->ptr);
    }
    free(surface);
}

/**
 * @brief  Write a test pattern to the default display.
 */
void gfx_draw_pattern(void) {
    struct display_framebuffer fb;
    if (display_get_framebuffer(&fb) < 0) {
        return;
    }

    gfx_surface *surface = gfx_create_surface_from_display(&fb);
    if (!surface) {
        return;
    }

    for (uint y = 0; y < surface->height; y++) {
        for (uint x = 0; x < surface->width; x++) {
            const uint scaledx = x * 256 / surface->width;
            const uint scaledy = y * 256 / surface->height;

            gfx_putpixel(surface, x, y, (0xff << 24) | (scaledx * scaledy) << 16 | (scaledx >> 1) << 8 | scaledy >> 1);
        }
    }

    gfx_flush(surface);

    gfx_surface_destroy(surface);
}

/**
 * @brief  Fill default display with white
 */
void gfx_draw_pattern_white(void) {
    struct display_framebuffer fb;
    if (display_get_framebuffer(&fb) < 0) {
        return;
    }

    gfx_surface *surface = gfx_create_surface_from_display(&fb);
    if (!surface) {
        return;
    }

    gfx_clear(surface, 0xffffffff);

    gfx_surface_destroy(surface);
}
