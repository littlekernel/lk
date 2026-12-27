/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * PS/2 keyboard scancodes (set 1, as the i8042 translates them) to the bytes a VT/xterm
 * terminal sends for the same keys, US layout: text, Ctrl-letter as a control, Alt as an ESC
 * prefix, and the cursor, editing and function keys as escape sequences with xterm modifier
 * parameters (Ctrl-Right is ESC [ 1 ; 5 C). Tracks Shift, Ctrl, Alt and Caps Lock itself and
 * touches no hardware, so it is the same code for the interrupt and the polled paths.
 *
 *   struct pc_kbd kbd = {};
 *   char seq[PC_KBD_MAX_SEQ];
 *   size_t n = pc_kbd_decode(&kbd, scancode, seq);    // 0 for key releases, modifiers ...
 */

__BEGIN_CDECLS

#define PC_KBD_MAX_SEQ 8

struct pc_kbd {
    uint8_t prefix; // 0xe0 when the previous byte was the extended prefix
    uint8_t skip;   // bytes of a Pause sequence still to drop
    uint8_t mods;   // which modifier keys are down
    bool caps;      // Caps Lock, toggled on each press
};

size_t pc_kbd_decode(struct pc_kbd *k, uint8_t scancode, char out[PC_KBD_MAX_SEQ]);

__END_CDECLS
