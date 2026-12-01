/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

/*
 * lib/term: VT100/xterm terminal support for full-screen console programs and for consoles
 * that draw on a local screen. See docs/term.md.
 *
 *   lib/term/parser.h   escape sequence parser shared by input and output
 *   lib/term/keys.h     key decoder for input from a terminal
 *   lib/term/out.h      buffered output of cursor, erase, region and attribute sequences
 *   lib/term/attr.h     colours and attributes
 *   lib/term/lineedit.h single line editor with history
 *   lib/term/emu.h      terminal emulator core for local screen consoles
 */
#include <lib/term/attr.h>
#include <lib/term/emu.h>
#include <lib/term/keys.h>
#include <lib/term/lineedit.h>
#include <lib/term/out.h>
#include <lib/term/parser.h>
