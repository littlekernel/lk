/*
 * Copyright (c) 2009 Corey Tabaka
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <stdbool.h>
#include <lk/compiler.h>

// The VGA text mode console: a VT100 subset, see lib/term/emu.h.

__BEGIN_CDECLS

void vga_console_init(void);
bool vga_console_present(void);
void vga_console_putc(char c);

// While suspended, for a graphics mode, output only goes to the console's copy of the
// screen; resuming redraws the screen from it.
void vga_console_suspend(void);
void vga_console_resume(void);

// Move the hardware cursor to the output position. Cursor movements and newlines place it
// at once; printing alone does not.
void vga_console_sync_cursor(void);

// Back to a sane terminal state (no partial escape sequence, full scrolling region, default
// colours, cursor shown) without changing what is on the screen. For the panic shell.
void vga_console_reset(void);

// Columns and rows of text.
void vga_console_size(unsigned int *cols, unsigned int *rows);

__END_CDECLS
