/*
 * Copyright (c) 2010 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lib/gfx.h>
#include <lk/compiler.h>

#define FONT_X  6
#define FONT_Y  12

__BEGIN_CDECLS

// draw the set pixels of character c with its top left at x,y (which may be off the surface);
// doesn't flush, so the caller flushes the rows once it is done drawing
void font_draw_char(gfx_surface *surface, unsigned char c, int x, int y, uint32_t color);

__END_CDECLS

