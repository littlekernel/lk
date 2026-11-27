/*
 * Copyright (c) 2008-2010 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/**
 * @file
 * @brief  Font display
 *
 * This file contains functions to render fonts onto the graphics drawing
 * surface.
 *
 * @ingroup graphics
 */

#include <lib/font.h>
#include <lib/gfx.h>
#include <lk/debug.h>

#include "font.h"

/**
 * @brief Draw one character from the built-in font
 *
 * Only the set pixels are drawn. The surface is not flushed; the caller flushes once it
 * has drawn what it is going to.
 *
 * @ingroup graphics
 */
void font_draw_char(gfx_surface *surface, unsigned char c, int x, int y, uint32_t color) {
    // the font has the 7 bit characters
    if (c >= sizeof(FONT) / FONT_Y) {
        return;
    }
    gfx_draw_mono_bitmap(surface, x, y, FONT_X, FONT_Y, &FONT[c * FONT_Y], 1, color, 0, true);
}
