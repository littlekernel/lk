/*
 * Copyright (c) 2008-2010, 2015 Travis Geiselbrecht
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

#include <arch/ops.h>
#include <assert.h>
#include <dev/display.h>
#include <lib/gfx.h>
#include <lk/console_cmd.h>
#include <lk/debug.h>
#include <lk/trace.h>
#include <platform/time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define LOCAL_TRACE 0

/*
 * Support different bit orders for 1bpp.
 *
 * Some formats treat the leftmost pixel of a byte as the MSB (Amiga planar bitplane, etc).
 * Other (chunky?) formats see LSB as first pixel. We need to construct valid bitmasks for
 * a run of pixels according to whichever convention applies.
 *
 * [START|END]_MASK allows us to index in to a byte, ensuring we manipulate only our target pixels.
 *
 */
#ifdef GFX_MONO1_LSB_FIRST
// LSB-first. Pixel 0 is bit 0
#define SPAN_MASK_FROM(start_bit) (0xFF << (start_bit))
#define SPAN_MASK_TO(end_bit)     (((end_bit) == 0) ? 0xFF : (0xFF >> (8 - (end_bit))))
#else
// MSB-first. Pixel 0 is bit 7
#define SPAN_MASK_FROM(start_bit) (0xFF >> (start_bit))
#define SPAN_MASK_TO(end_bit)     (((end_bit) == 0) ? 0xFF : (0xFF << (8 - (end_bit))))
#endif

#define MONO1_BIT_INDEX(x) ((x) & 7)

// Convert a 32bit ARGB image to its respective gamma corrected grayscale value.
static uint32_t ARGB8888_to_Luma(uint32_t in) {
    uint8_t out;

    uint32_t blue = (in & 0xFF) * 74;
    uint32_t green = ((in >> 8) & 0xFF) * 732;
    uint32_t red = ((in >> 16) & 0xFF) * 218;

    uint32_t intensity = red + blue + green;

    out = (intensity >> 10) & 0xFF;

    return out;
}

static uint32_t ARGB8888_to_Mono1(uint32_t in) {
    return (in & 0x00ffffff) ? 1 : 0;
}

static uint32_t ARGB8888_to_RGB565(uint32_t in) {
    uint16_t out;

    out = (in >> 3) & 0x1f;           // b
    out |= ((in >> 10) & 0x3f) << 5;  // g
    out |= ((in >> 19) & 0x1f) << 11; // r

    return out;
}

static uint32_t ARGB8888_to_RGB332(uint32_t in) {
    uint8_t out = 0;

    out = (in >> 6) & 0x3;          // b
    out |= ((in >> 13) & 0x7) << 2; // g
    out |= ((in >> 21) & 0x7) << 5; // r

    return out;
}

static uint32_t ARGB8888_to_RGB2220(uint32_t in) {
    uint8_t out = 0;

    out = ((in >> 6) & 0x3) << 2;
    out |= ((in >> 14) & 0x3) << 4;
    out |= ((in >> 22) & 0x3) << 6;

    return out;
}

// For per-pixel paths. Selects a target pixel within a byte.
static inline uint8_t mono1_bitmask(uint x) {
#ifdef GFX_MONO1_LSB_FIRST
    return (1 << MONO1_BIT_INDEX(x)); // LSB is first pixel
#else
    return (0x80 >> MONO1_BIT_INDEX(x)); // MSB is first pixel
#endif
}

/**
 * @brief  Copy a rectangle of pixels from one part of the display to another.
 */
void gfx_copyrect(gfx_surface *surface, uint x, uint y, uint width, uint height, uint x2, uint y2) {
    // trim
    if (x >= surface->width) {
        return;
    }
    if (x2 >= surface->width) {
        return;
    }
    if (y >= surface->height) {
        return;
    }
    if (y2 >= surface->height) {
        return;
    }
    if (width == 0 || height == 0) {
        return;
    }

    // clip the width to src or dest
    if (x + width > surface->width) {
        width = surface->width - x;
    }
    if (x2 + width > surface->width) {
        width = surface->width - x2;
    }

    // clip the height to src or dest
    if (y + height > surface->height) {
        height = surface->height - y;
    }
    if (y2 + height > surface->height) {
        height = surface->height - y2;
    }

    surface->copyrect(surface, x, y, width, height, x2, y2);
}

/**
 * @brief  Fill a rectangle on the screen with a constant color.
 */
void gfx_fillrect(gfx_surface *surface, uint x, uint y, uint width, uint height, uint color) {
    LTRACEF("surface %p, x %u y %u w %u h %u c %u\n", surface, x, y, width, height, color);
    // trim
    if (unlikely(x >= surface->width)) {
        return;
    }
    if (y >= surface->height) {
        return;
    }
    if (width == 0 || height == 0) {
        return;
    }

    // clip the width
    if (x + width > surface->width) {
        width = surface->width - x;
    }

    // clip the height
    if (y + height > surface->height) {
        height = surface->height - y;
    }

    surface->fillrect(surface, x, y, width, height, color);
}

/**
 * @brief  Write a single pixel to the screen.
 */
void gfx_putpixel(gfx_surface *surface, uint x, uint y, uint color) {
    if (unlikely(x >= surface->width)) {
        return;
    }
    if (y >= surface->height) {
        return;
    }

    surface->putpixel(surface, x, y, color);
}

/**
 * @brief Draw a horizontal span of pixels on a 1bpp mono surface.
 *
 *        Calculate masks for partial bytes, handle full bytes without masking.
 */
static void spanmono1(gfx_surface *surface, uint x, uint y, uint width, gfx_span_op op) {
    // Our span is x -> x+width
    if (width == 0) {
        return;
    }

    // Landed outside our target surface
    if (y >= surface->height || x >= surface->width) {
        return;
    }

    // Clip
    if ((x + width) > surface->width) {
        width = surface->width - x;
    }

    // First byte of scanline
    uint8_t *row = surface->ptr + y * surface->stride;

    uint x0 = x;
    uint x1 = x + width;

    uint b0 = x0 >> 3;       // Byte that contains first pixel of our span
    uint b1 = (x1 - 1) >> 3; // Byte that contains last pixel

    uint start_bit = x0 & 7; // Start of span within first byte
    uint end_bit = x1 & 7;   // End of span within last byte

    // Whole span is contained within a single byte.
    if (b0 == b1) {
        uint8_t mask = (SPAN_MASK_FROM(start_bit) & SPAN_MASK_TO(end_bit));
        switch (op) {
            case GFX_SPAN_SET:
                row[b0] |= mask;
                break;
            case GFX_SPAN_CLR:
                row[b0] &= ~mask;
                break;
            case GFX_SPAN_TOGGLE:
                row[b0] ^= mask;
                break;
        }
        return;
    }

    // Partial. Span crosses multiple bytes
    {
        uint8_t mask = SPAN_MASK_FROM(start_bit);
        switch (op) {
            case GFX_SPAN_SET:
                row[b0] |= mask;
                break;
            case GFX_SPAN_CLR:
                row[b0] &= ~mask;
                break;
            case GFX_SPAN_TOGGLE:
                row[b0] ^= mask;
                break;
        }
    }

    // Non-partial bytes, don't need to mask
    if (b1 > b0 + 1) {
        uint8_t *p = &row[b0 + 1];
        uint count = b1 - b0 - 1;
        switch (op) {
            case GFX_SPAN_SET:
                for (uint i = 0; i < count; i++) {
                    p[i] = 0xFF;
                }
                break;
            case GFX_SPAN_CLR:
                for (uint i = 0; i < count; i++) {
                    p[i] = 0x00;
                }
                break;
            case GFX_SPAN_TOGGLE:
                for (uint i = 0; i < count; i++) {
                    p[i] ^= 0xFF;
                }
                break;
        }
    }

    // Span crosses multiple bytes, flows in to first bits of next byte
    {
        uint8_t mask = SPAN_MASK_TO(end_bit);
        switch (op) {
            case GFX_SPAN_SET:
                row[b1] |= mask;
                break;
            case GFX_SPAN_CLR:
                row[b1] &= ~mask;
                break;
            case GFX_SPAN_TOGGLE:
                row[b1] ^= mask;
                break;
        }
    }
}

static void putpixel16(gfx_surface *surface, uint x, uint y, uint color) {
    uint16_t *dest = &((uint16_t *)surface->ptr)[x + y * surface->stride];

    // colors come in in ARGB 8888 form, flatten them
    *dest = (uint16_t)(surface->translate_color(color));
}

static void putpixel32(gfx_surface *surface, uint x, uint y, uint color) {
    uint32_t *dest = &((uint32_t *)surface->ptr)[x + y * surface->stride];

    *dest = color;
}

static void putpixel8(gfx_surface *surface, uint x, uint y, uint color) {
    uint8_t *dest = &((uint8_t *)surface->ptr)[x + y * surface->stride];

    // colors come in in ARGB 8888 form, flatten them
    *dest = (uint8_t)(surface->translate_color(color));
}

static void putpixel1(gfx_surface *surface, uint x, uint y, uint color) {
    uint8_t *dest = surface->ptr + y * surface->stride + (x >> 3);
    uint8_t mask = mono1_bitmask(x);

    if (color) {
        *dest |= mask;
    } else {
        *dest &= ~mask;
    }
}

static void copyrect1(gfx_surface *surface, uint x, uint y, uint width, uint height, uint x2, uint y2) {
    // Use faster path if we're byte-aligned
    if (MONO1_BIT_INDEX(x | x2 | width) == 0) {
        uint byte_x = x >> 3;
        uint byte_x2 = x2 >> 3;
        uint bytes = width >> 3;

        if (y2 < y) {
            for (uint i = 0; i < height; i++) {
                uint8_t *src = surface->ptr + (y + i) * (surface->stride + byte_x);
                uint8_t *dest = surface->ptr + (y2 + i) * (surface->stride + byte_x2);
                memmove(dest, src, bytes);
            }
        } else if (y2 > y) {
            for (int i = height - 1; i >= 0; i--) {
                uint8_t *src = surface->ptr + (y + i) * (surface->stride + byte_x);
                uint8_t *dest = surface->ptr + (y2 + i) * (surface->stride + byte_x2);
                memmove(dest, src, bytes);
            }
        } else {
            for (uint i = 0; i < height; i++) {
                uint8_t *src = surface->ptr + (y + i) * (surface->stride + byte_x);
                uint8_t *dst = surface->ptr + (y2 + i) * (surface->stride + byte_x2);
                memmove(dst, src, bytes);
            }
        }
        return;
    }

    // Fallback for per-pixel
    const uint8_t *src = surface->ptr + y * surface->stride + (x >> 3);
    uint8_t *dest = surface->ptr + y2 * surface->stride + (x2 >> 3);

    uint src_bit = (7 - MONO1_BIT_INDEX(x));
    uint dest_bit = (7 - MONO1_BIT_INDEX(x2));

    if ((dest < src) || (dest == src && dest_bit < src_bit)) {
        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                uint src_x = x + j, src_y = y + i;
                uint dest_x = x2 + j, dest_y = y2 + i;

                const uint8_t *src_ptr = surface->ptr + src_y * surface->stride + (src_x >> 3);
                uint8_t src_mask = (1 << (7 - MONO1_BIT_INDEX(src_x)));
                uint pixel = (*src_ptr & src_mask) ? 1 : 0;

                uint8_t *dest_ptr = surface->ptr + dest_y * surface->stride + (dest_x >> 3);
                uint8_t dest_mask = (1 << (7 - MONO1_BIT_INDEX(dest_x)));

                if (pixel) {
                    *dest_ptr |= dest_mask;
                } else {
                    *dest_ptr &= ~dest_mask;
                }
            }
        }
    } else {
        for (int i = height - 1; i >= 0; i--) {
            for (int j = width - 1; j >= 0; j--) {
                uint src_x = x + j, src_y = y + i;
                uint dest_x = x2 + j, dest_y = y2 + i;

                const uint8_t *src_ptr = surface->ptr + src_y * surface->stride + (src_x >> 3);
                uint8_t src_mask = (1 << (7 - MONO1_BIT_INDEX(src_x)));
                uint pixel = (*src_ptr & src_mask) ? 1 : 0;

                uint8_t *dest_ptr = surface->ptr + dest_y * surface->stride + (dest_x >> 3);
                uint8_t dest_mask = (1 << (7 - MONO1_BIT_INDEX(dest_x)));

                if (pixel) {
                    *dest_ptr |= dest_mask;
                } else {
                    *dest_ptr &= ~dest_mask;
                }
            }
        }
    }
}

static void fillrect1(gfx_surface *surface, uint x, uint y, uint width, uint height, uint color) {
    uint8_t v = surface->translate_color(color) ? 0xFF : 0x00;

    // Fast path for when we're byte-aligned
    if (MONO1_BIT_INDEX(x | width) == 0) {
        uint byte_x = x >> 3;
        uint bytes = width >> 3;

        for (uint i = 0; i < height; i++) {
            uint8_t *row = surface->ptr + (y + i) * surface->stride + byte_x;
            memset(row, v, bytes);
        }
        return;
    }

    // Fallback for per-pixel
    uint8_t color1 = v ? 1 : 0;

    for (uint i = 0; i < height; i++) {
        for (uint j = 0; j < width; j++) {
            uint pixel_x = x + j;
            uint pixel_y = y + i;

            uint8_t *pixel = surface->ptr + pixel_y * surface->stride + (pixel_x >> 3);
            uint8_t mask = mono1_bitmask(pixel_x);

            if (color1) {
                *pixel |= mask;
            } else {
                *pixel &= ~mask;
            }
        }
    }
}

static void copyrect8(gfx_surface *surface, uint x, uint y, uint width, uint height, uint x2, uint y2) {
    // copy
    const uint8_t *src = &((const uint8_t *)surface->ptr)[x + y * surface->stride];
    uint8_t *dest = &((uint8_t *)surface->ptr)[x2 + y2 * surface->stride];
    uint stride_diff = surface->stride - width;

    if (dest < src) {
        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                *dest = *src;
                dest++;
                src++;
            }
            dest += stride_diff;
            src += stride_diff;
        }
    } else {
        // copy backwards
        src += height * surface->stride + width;
        dest += height * surface->stride + width;

        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                *dest = *src;
                dest--;
                src--;
            }
            dest -= stride_diff;
            src -= stride_diff;
        }
    }
}

static void fillrect8(gfx_surface *surface, uint x, uint y, uint width, uint height, uint color) {
    uint8_t *dest = &((uint8_t *)surface->ptr)[x + y * surface->stride];
    uint stride_diff = surface->stride - width;

    uint8_t color8 = (uint8_t)(surface->translate_color(color));

    uint i, j;
    for (i = 0; i < height; i++) {
        for (j = 0; j < width; j++) {
            *dest = color8;
            dest++;
        }
        dest += stride_diff;
    }
}

static void copyrect16(gfx_surface *surface, uint x, uint y, uint width, uint height, uint x2, uint y2) {
    // copy
    const uint16_t *src = &((const uint16_t *)surface->ptr)[x + y * surface->stride];
    uint16_t *dest = &((uint16_t *)surface->ptr)[x2 + y2 * surface->stride];
    uint stride_diff = surface->stride - width;

    if (dest < src) {
        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                *dest = *src;
                dest++;
                src++;
            }
            dest += stride_diff;
            src += stride_diff;
        }
    } else {
        // copy backwards
        src += height * surface->stride + width;
        dest += height * surface->stride + width;

        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                *dest = *src;
                dest--;
                src--;
            }
            dest -= stride_diff;
            src -= stride_diff;
        }
    }
}

static void fillrect16(gfx_surface *surface, uint x, uint y, uint width, uint height, uint color) {
    uint16_t *dest = &((uint16_t *)surface->ptr)[x + y * surface->stride];
    uint stride_diff = surface->stride - width;

    uint16_t color16 = (uint16_t)(surface->translate_color(color));

    uint i, j;
    for (i = 0; i < height; i++) {
        for (j = 0; j < width; j++) {
            *dest = color16;
            dest++;
        }
        dest += stride_diff;
    }
}

static void copyrect32(gfx_surface *surface, uint x, uint y, uint width, uint height, uint x2, uint y2) {
    // copy
    const uint32_t *src = &((const uint32_t *)surface->ptr)[x + y * surface->stride];
    uint32_t *dest = &((uint32_t *)surface->ptr)[x2 + y2 * surface->stride];
    uint stride_diff = surface->stride - width;

    if (dest < src) {
        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                *dest = *src;
                dest++;
                src++;
            }
            dest += stride_diff;
            src += stride_diff;
        }
    } else {
        // copy backwards
        src += height * surface->stride + width;
        dest += height * surface->stride + width;

        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                *dest = *src;
                dest--;
                src--;
            }
            dest -= stride_diff;
            src -= stride_diff;
        }
    }
}

static void fillrect32(gfx_surface *surface, uint x, uint y, uint width, uint height, uint color) {
    uint32_t *dest = &((uint32_t *)surface->ptr)[x + y * surface->stride];
    uint stride_diff = surface->stride - width;

    uint i, j;
    for (i = 0; i < height; i++) {
        for (j = 0; j < width; j++) {
            *dest = color;
            dest++;
        }
        dest += stride_diff;
    }
}

void gfx_line(gfx_surface *surface, uint x1, uint y1, uint x2, uint y2, uint color) {
    if (unlikely(x1 >= surface->width)) {
        return;
    }
    if (unlikely(x2 >= surface->width)) {
        return;
    }

    if (y1 >= surface->height) {
        return;
    }
    if (y2 >= surface->height) {
        return;
    }

    int dx = x2 - x1;
    int dy = y2 - y1;

    int sdx = (0 < dx) - (dx < 0);
    int sdy = (0 < dy) - (dy < 0);

    uint dxabs = (dx > 0) ? dx : -dx;
    uint dyabs = (dy > 0) ? dy : -dy;

    uint x = dyabs >> 1;
    uint y = dxabs >> 1;

    uint px = x1;
    uint py = y1;

    if (dxabs >= dyabs) {
        // mostly horizontal line.
        for (uint i = 0; i < dxabs; i++) {
            y += dyabs;
            if (y >= dxabs) {
                y -= dxabs;
                py += sdy;
            }
            px += sdx;
            surface->putpixel(surface, px, py, color);
        }
    } else {
        // mostly vertical line.
        for (uint i = 0; i < dyabs; i++) {
            x += dxabs;
            if (x >= dyabs) {
                x -= dyabs;
                px += sdx;
            }
            py += sdy;
            surface->putpixel(surface, px, py, color);
        }
    }
}

static uint32_t alpha32_add_ignore_destalpha(uint32_t dest, uint32_t src) {
    uint32_t cdest[3];
    uint32_t csrc[3];

    uint32_t srca;
    uint32_t srcainv;

    srca = (src >> 24) & 0xff;
    if (srca == 0) {
        return dest;
    } else if (srca == 255) {
        return src;
    }
    srca++;
    srcainv = (255 - srca);

    cdest[0] = (dest >> 16) & 0xff;
    cdest[1] = (dest >> 8) & 0xff;
    cdest[2] = (dest >> 0) & 0xff;

    csrc[0] = (src >> 16) & 0xff;
    csrc[1] = (src >> 8) & 0xff;
    csrc[2] = (src >> 0) & 0xff;

    //    if (srca > 0)
    //        printf("s %d %d %d d %d %d %d a %d ai %d\n", csrc[0], csrc[1], csrc[2], cdest[0], cdest[1], cdest[2], srca, srcainv);

    uint32_t cres[3];

    cres[0] = ((csrc[0] * srca) / 256) + ((cdest[0] * srcainv) / 256);
    cres[1] = ((csrc[1] * srca) / 256) + ((cdest[1] * srcainv) / 256);
    cres[2] = ((csrc[2] * srca) / 256) + ((cdest[2] * srcainv) / 256);

    return (srca << 24) | (cres[0] << 16) | (cres[1] << 8) | (cres[2]);
}

/**
 * @brief  Copy pixels from source to dest.
 *
 * Currently does not support alpha channel.
 */
void gfx_surface_blend(struct gfx_surface *target, struct gfx_surface *source, uint destx, uint desty) {
    DEBUG_ASSERT(target->format == source->format);

    LTRACEF("target %p, source %p, destx %u, desty %u\n", target, source, destx, desty);

    if (destx >= target->width) {
        return;
    }
    if (desty >= target->height) {
        return;
    }

    uint width = source->width;
    if (destx + width > target->width) {
        width = target->width - destx;
    }

    uint height = source->height;
    if (desty + height > target->height) {
        height = target->height - desty;
    }

    // XXX total hack to deal with various blends
    if (source->format == GFX_FORMAT_RGB_565 && target->format == GFX_FORMAT_RGB_565) {
        // 16 bit to 16 bit
        const uint16_t *src = (const uint16_t *)source->ptr;
        uint16_t *dest = &((uint16_t *)target->ptr)[destx + desty * target->stride];
        uint dest_stride_diff = target->stride - width;
        uint source_stride_diff = source->stride - width;

        LTRACEF("w %u h %u dstride %u sstride %u\n", width, height, dest_stride_diff, source_stride_diff);

        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                *dest = *src;
                dest++;
                src++;
            }
            dest += dest_stride_diff;
            src += source_stride_diff;
        }
    } else if (source->format == GFX_FORMAT_ARGB_8888 && target->format == GFX_FORMAT_ARGB_8888) {
        // both are 32 bit modes, both alpha
        const uint32_t *src = (const uint32_t *)source->ptr;
        uint32_t *dest = &((uint32_t *)target->ptr)[destx + desty * target->stride];
        uint dest_stride_diff = target->stride - width;
        uint source_stride_diff = source->stride - width;

        LTRACEF("w %u h %u dstride %u sstride %u\n", width, height, dest_stride_diff, source_stride_diff);

        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                // XXX ignores destination alpha
                *dest = alpha32_add_ignore_destalpha(*dest, *src);
                dest++;
                src++;
            }
            dest += dest_stride_diff;
            src += source_stride_diff;
        }
    } else if (source->format == GFX_FORMAT_RGB_x888 && target->format == GFX_FORMAT_RGB_x888) {
        // both are 32 bit modes, no alpha
        const uint32_t *src = (const uint32_t *)source->ptr;
        uint32_t *dest = &((uint32_t *)target->ptr)[destx + desty * target->stride];
        uint dest_stride_diff = target->stride - width;
        uint source_stride_diff = source->stride - width;

        LTRACEF("w %u h %u dstride %u sstride %u\n", width, height, dest_stride_diff, source_stride_diff);

        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                *dest = *src;
                dest++;
                src++;
            }
            dest += dest_stride_diff;
            src += source_stride_diff;
        }
    } else if (source->format == GFX_FORMAT_MONO && target->format == GFX_FORMAT_MONO) {
        // both are 8 bit modes, no alpha
        const uint8_t *src = (const uint8_t *)source->ptr;
        uint8_t *dest = &((uint8_t *)target->ptr)[destx + desty * target->stride];
        uint dest_stride_diff = target->stride - width;
        uint source_stride_diff = source->stride - width;

        LTRACEF("w %u h %u dstride %u sstride %u\n", width, height, dest_stride_diff, source_stride_diff);

        uint i, j;
        for (i = 0; i < height; i++) {
            for (j = 0; j < width; j++) {
                *dest = *src;
                dest++;
                src++;
            }
            dest += dest_stride_diff;
            src += source_stride_diff;
        }
    } else {
        panic("gfx_surface_blend: unimplemented colorspace combination (source %d target %d)\n", source->format, target->format);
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

    DEBUG_ASSERT(format < GFX_FORMAT_MAX);

    gfx_surface *surface = malloc(sizeof(gfx_surface));

    surface->free_on_destroy = false;
    surface->format = format;
    surface->width = width;
    surface->height = height;
    surface->stride = stride;
    surface->alpha = MAX_ALPHA;

    // set up some function pointers
    switch (format) {
        case GFX_FORMAT_RGB_565:
            surface->translate_color = &ARGB8888_to_RGB565;
            surface->copyrect = &copyrect16;
            surface->fillrect = &fillrect16;
            surface->putpixel = &putpixel16;
            surface->pixelsize = 2;
            surface->len = (surface->height * surface->stride * surface->pixelsize);
            break;
        case GFX_FORMAT_RGB_x888:
        case GFX_FORMAT_ARGB_8888:
            surface->translate_color = NULL;
            surface->copyrect = &copyrect32;
            surface->fillrect = &fillrect32;
            surface->putpixel = &putpixel32;
            surface->pixelsize = 4;
            surface->len = (surface->height * surface->stride * surface->pixelsize);
            break;
        case GFX_FORMAT_MONO:
            surface->translate_color = &ARGB8888_to_Luma;
            surface->copyrect = &copyrect8;
            surface->fillrect = &fillrect8;
            surface->putpixel = &putpixel8;
            surface->pixelsize = 1;
            surface->len = (surface->height * surface->stride * surface->pixelsize);
            break;
        case GFX_FORMAT_MONO_1:
            surface->translate_color = &ARGB8888_to_Mono1;
            surface->copyrect = &copyrect1;
            surface->fillrect = &fillrect1;
            surface->spanmono1 = &spanmono1;
            surface->putpixel = &putpixel1;
            surface->pixelsize = 1;
            surface->len = (surface->height * surface->stride * surface->pixelsize);
            break;
        case GFX_FORMAT_RGB_332:
            surface->translate_color = &ARGB8888_to_RGB332;
            surface->copyrect = &copyrect8;
            surface->fillrect = &fillrect8;
            surface->putpixel = &putpixel8;
            surface->pixelsize = 1;
            surface->len = (surface->height * surface->stride * surface->pixelsize);
            break;
        case GFX_FORMAT_RGB_2220:
            surface->translate_color = &ARGB8888_to_RGB2220;
            surface->copyrect = &copyrect8;
            surface->fillrect = &fillrect8;
            surface->putpixel = &putpixel8;
            surface->pixelsize = 1;
            surface->len = (surface->height * surface->stride * surface->pixelsize);
            break;
        default:
            dprintf(INFO, "invalid graphics format\n");
            DEBUG_ASSERT(0);
            free(surface);
            return NULL;
    }

    if (ptr == NULL) {
        // allocate a buffer
        ptr = malloc(surface->len);
        DEBUG_ASSERT(ptr);
        surface->free_on_destroy = true;
    }
    surface->ptr = ptr;
    surface->flush = NULL;

    return surface;
}

/**
 * @brief  Create a new graphics surface object from a display
 */
gfx_surface *gfx_create_surface_from_display(struct display_framebuffer *fb) {
    DEBUG_ASSERT(fb);
    gfx_surface *surface;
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
            return NULL;
    }

    surface = gfx_create_surface(fb->image.pixels, fb->image.width, fb->image.height, fb->image.stride, format);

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

    uint x, y;
    for (y = 0; y < surface->height; y++) {
        for (x = 0; x < surface->width; x++) {
            uint scaledx;
            uint scaledy;

            scaledx = x * 256 / surface->width;
            scaledy = y * 256 / surface->height;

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

    uint x, y;
    for (y = 0; y < surface->height; y++) {
        for (x = 0; x < surface->width; x++) {
            gfx_putpixel(surface, x, y, 0xFFFFFFFF);
        }
    }

    gfx_flush(surface);

    gfx_surface_destroy(surface);
}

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
    printf("%-9s %9s %9s %9s %9s %9s %9s\n", "format", "clear us", "8x8 ns", "scroll us",
           "pixels us", "line us", "blit64 us");

    for (size_t i = 0; i < countof(formats); i++) {
        const gfx_format f = formats[i];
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

        const uint small = 1000;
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

        // a 64x64 sprite of the same format; mono1 and the 8 bit colour formats have no blend
        uint blit = 0;
        bool have_blit = (f == GFX_FORMAT_ARGB_8888 || f == GFX_FORMAT_RGB_x888 ||
                          f == GFX_FORMAT_RGB_565 || f == GFX_FORMAT_MONO);
        gfx_surface *sprite = have_blit ? gfx_create_surface(NULL, 64, 64, 64, f) : NULL;
        if (sprite && sprite->ptr) {
            memset(sprite->ptr, 0x80, sprite->len);
            const uint blits = 100;
            t = current_time_hires();
            for (uint n = 0; n < blits; n++) {
                gfx_surface_blend(s, sprite, (n * 37) % (w - 64), (n * 23) % (h - 64));
            }
            blit = (uint)((current_time_hires() - t) / blits);
        } else {
            have_blit = false;
        }
        if (sprite) {
            gfx_surface_destroy(sprite);
        }

        printf("%-9s %9u %9u %9u %9u %9u ", bench_format_name(f), clear, fill8, scroll, putpixel,
               line);
        if (have_blit) {
            printf("%9u\n", blit);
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
