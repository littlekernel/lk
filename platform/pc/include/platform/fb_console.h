/*
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <stdint.h>
#include <lk/compiler.h>

// A text console on a linear framebuffer, from multiboot or the UEFI GOP: a VT100 subset, see
// lib/term/emu.h.

__BEGIN_CDECLS

struct fb_console_boot_info {
	uint64_t framebuffer_addr;
	uint32_t framebuffer_pitch;
	uint32_t framebuffer_width;
	uint32_t framebuffer_height;
	uint8_t framebuffer_bpp;
};

void fb_console_init(const struct fb_console_boot_info *boot_info);
void fb_console_init_postvm(void);
bool fb_console_present(void);
// Not locked; platform_dputc serializes callers.
void fb_console_dputc(char c);

// Draw the cursor where output stands. Cursor movements place it at once; printing alone
// does not, and erases it from the cells it draws over.
void fb_console_sync_cursor(void);

// Back to a sane terminal state (no partial escape sequence, full scrolling region, default
// colours, cursor shown) without changing what is on the screen. For the panic shell.
void fb_console_reset(void);

// Columns and rows of text.
void fb_console_size(unsigned int *cols, unsigned int *rows);

__END_CDECLS
