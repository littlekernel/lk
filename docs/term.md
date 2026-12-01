# Terminal support (lib/term)

`lib/term` is what a full-screen console program needs to drive a VT100/xterm style terminal:
decode the keys the terminal sends, draw with cursor addressing, scrolling regions and colours,
find out how big the screen is, and edit an input line; and, on the other side of the wire,
what a console drawing on a local screen needs to interpret the same output. It is C,
allocates nothing and takes no locks; every piece is a small struct the caller owns.
`app/irc` ([irc.md](irc.md)) is its first user.

| Header | Piece |
|---|---|
| `lib/term/parser.h` | byte stream to tokens: printable bytes, controls, ESC, CSI and SS3 sequences |
| `lib/term/keys.h` | tokens to key events, and cursor position reports |
| `lib/term/out.h` | buffered output of escape sequences to an `io_handle_t`, the size query |
| `lib/term/attr.h` | colours and attributes as one 16 bit value |
| `lib/term/lineedit.h` | a single line editor with history, and its renderer |
| `lib/term/emu.h` | a VT100 subset terminal emulator for consoles that draw on a local screen |

`lib/term.h` includes them all. Each header opens with a usage pattern to copy.

## Input

`term_keys_feed()` takes one byte at a time and returns a key once one is complete. It knows
the cursor and editing keys in their CSI, SS3 and VT220 `n ~` forms with xterm modifier
parameters (`ESC [ 1 ; 5 C` is Ctrl-Right), F1-F12 as xterm, VTE, PuTTY and screen send them,
Ctrl-letter as a C0 control, Alt as an ESC prefix, and the keypad in application mode.
Sequences that are not keys (bracketed paste markers, focus events, device attribute replies)
are dropped whole.

A lone Escape key and the start of a sequence look the same until more input arrives or does
not. A program that wants the Escape key calls `term_keys_timeout()` after input has been quiet
for a while (`app/irc` uses 50ms); one that doesn't can ignore it, and the ESC is taken as the
start of whatever comes next.

Bytes from 0x80 up are always text, never C1 controls, so UTF-8 arrives intact, one byte per
key event.

## Output

`term_out_t` collects output in a caller-supplied buffer and writes it to an io handle in one
piece when the program calls `term_out_flush()`, once per frame. Writing through `printf` in
small pieces is much slower on a polled UART and gives other threads more chances to print in
the middle of a sequence. The console itself still goes out a byte at a time, so output from
another thread or cpu can land inside a frame; a redraw repairs it.

- Rows and columns are 0 based in the API and converted on output.
- Never write a bare LF: consoles turn every LF into CR LF on the way out. Place the cursor
  with `term_out_move()`, and scroll a region with `term_out_index()` on its bottom row.
- `term_out_attr()` skips a change the terminal already has. After anything else may have
  written to the terminal, `term_out_invalidate()` makes the next one go out in full.
- `term_out_alt_screen()` and `term_out_teardown()` bracket a session: the alternate screen
  gives the shell's screen back on the way out, and the teardown resets the scrolling region,
  attributes and cursor for terminals without one.

### Screen size

A serial line carries no screen size, so `term_query_size()` asks the terminal: it saves the
cursor, moves it to row 999 column 999, which every terminal clamps to its last cell, requests
a cursor position report (`ESC [ 6 n`) and restores the cursor. The reply comes back as input,
and the key decoder delivers it as `TERM_KEY_CPR` with the size in `row` and `col`. The program
keeps feeding keys meanwhile, and gives up after about half a second
(`term_keys_cancel_cpr()`) with 80x24 when nothing answers, such as a pipe or a terminal that
doesn't implement the report. There is no notification of a resize; ask again when the user
asks for a redraw.

A local screen can't answer (the emulator never replies, see below), so a program asks
`platform_console_size()` first: on a pc it gives the VGA or framebuffer console's size when the
last input came from the PS/2 keyboard, and declines when it came from the serial port, whose
terminal is then asked as above.

A report that arrives with nothing waiting for it is dropped, except for `ESC [ 1 ; m R`, which
is also how xterm sends a modified F3.

## Line editor

`term_lineedit_key()` applies a key to the line and says whether it changed it, finished it
(Enter) or left it to the program. Text is UTF-8 and the cursor moves by code point; every code
point is taken to be one column wide, which is wrong for double width characters.
`term_lineedit_render()` draws the line into part of a row, leaving the rest of the row alone,
scrolled sideways to keep the cursor in view. History lines are packed into a buffer the caller supplies and the oldest are
dropped as it fills.

## Emulator

`term_emu_t` is the receiving end: a console that draws text on a screen of its own feeds it
every byte printed and supplies four operations, put a character, blank a block, scroll a range
of rows and move the cursor. The emulator keeps the cursor, the scrolling region, the attribute
and the parser state; the screen's contents belong to the driver. The subset is what a
full-screen program built on `term_out` uses, plus the common cursor, erase, line insert/delete
and SGR sequences; the header lists it.

It runs in the console output path, panics included, so it takes no locks, never allocates or
asserts, and clamps every coordinate before it reaches the driver. It never answers a query (a
size request, device attributes), so nothing printed can inject input; a program learns the
size of a local screen some other way. `term_emu_reset()` puts the parser, the scrolling region,
the attribute and the cursor's visibility back without touching the screen. The pc consoles do
that in `platform_halt()`, for the panic shell. The panic message itself comes before that and is
drawn with whatever a program left behind: the line feed rule below and strings that end with
their line are what keep it on the screen.

One behaviour differs from a VT100 on purpose: a line feed on the last row below the scrolling
region scrolls the whole screen, where a VT100 does nothing. A full-screen program usually
leaves its cursor on a status or input line under its region, and anything printed with plain
line feeds after that, a panic report above all, would otherwise overwrite that one row.

Drivers get attributes resolved to concrete colours: bold is the bright foreground, reverse has
swapped foreground and background, and the defaults are white on black. Text from 0x80 up is
UTF-8, drawn as one `?` per code point.

## Limits

- Of the local screen consoles only the pc ones (VGA text and the framebuffer) interpret output
  through the emulator so far. `lib/gfxconsole` still shows escape sequences as text.
- No double width or combining character handling.

## Tests

`ut term_parser_tests`, `ut term_keys_tests`, `ut term_out_tests`, `ut term_lineedit_tests` and
`ut term_emu_tests`. They run under `ut all` in every project that uses `lib/term`: those with
`app/irc` (`project/virtual/minip.mk`) and the pc ones. It is not in `project/virtual/test.mk`
because the small flash cortex-m boards that include that have no room for the tests.
