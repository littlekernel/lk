# IRC client (app/irc)

`irc` is a small full-screen IRC client in the style of irssi: a window per channel and per
private conversation, a status bar showing which windows have news, scrollback, and an input
line with editing and history. It is in every project that includes
`project/virtual/minip.mk`, and uses `lib/term` ([term.md](term.md)) for the terminal.

```text
] irc [server[:port]] [nick] [#channel[,#channel...]]
] irc 10.0.2.2:6667 lktest #test
```

With no arguments it connects to `irc.sortix.org` port 6667 as `geist-lk` and joins `#sortix`;
`irc -h` prints the defaults. The server can be a name or a dotted quad. Name resolution and
the connection happen before the screen is taken over, so failures are reported as plain
console lines.

Run it from a terminal on the serial console, or on a pc's screen (VGA text or framebuffer) and
PS/2 keyboard: it needs cursor addressing and colour. Started from a pc's keyboard it takes the
size of that screen; otherwise it asks the terminal, and a terminal that doesn't answer gets an
80x24 layout. Ctrl-L redraws and finds out the size again, for after a terminal has been
resized.

## Screen

```text
 Topic of the current window                              <- topic bar
<alice> hello                                             <- the window's text, scrolling
-!- bob [b@host] has joined #test
<lktest> hi there
 [lktest] [2:#test] [Act: 3,4]                            <- status bar
[#test] text being typed_                                 <- input line
```

Window 1 is the status window: server messages, the MOTD, and anything without a window of its
own. Joining a channel opens a window for it, and a private message opens one for the sender.
The status bar lists the other windows with unseen activity: plain for joins and similar
events, bright for messages, magenta for messages to you or mentioning your nick. `-- more --`
means the window is scrolled back.

## Keys

| Key | |
|---|---|
| Alt-1 .. Alt-9, Alt-0 | window 1-9, 10 |
| Ctrl-N, Ctrl-P, Alt-Right, Alt-Left | next, previous window |
| PgUp, PgDn | scroll half a screen |
| Ctrl-L | redraw, and read the terminal size again |
| Up, Down | input history |
| Left, Right, Home, End, Ctrl-A/E/B/F | move in the line; Ctrl-Left/Right or Alt-B/F by word |
| Backspace, Delete, Ctrl-D, Ctrl-U/K/W, Alt-Backspace | delete |

## Commands

| Command | |
|---|---|
| `/join #chan [key]` | join and switch to the channel |
| `/part [#chan] [message]` | leave the current (or named) channel; its window closes |
| `/close` | leave the channel, or close a private conversation |
| `/msg target text` | send a message without opening a window |
| `/query nick [text]` | open a window for a private conversation |
| `/me action` | an action in the current window |
| `/nick name`, `/topic [text]`, `/names [#chan]` | |
| `/win N` | switch to window N |
| `/raw line` | send a line to the server as is |
| `/quit [message]` | disconnect and return to the shell |
| `/help` | list commands and keys |

Any other `/command args` is sent to the server as `COMMAND args`, so `/whois nick` and
`/mode #chan +i` work. Text that does not start with `/` goes to the current window's channel
or nick; `//text` sends text that starts with a `/`.

## Behaviour worth knowing

- Text from the network is sanitized before it is drawn: mIRC formatting codes and control
  characters are removed, and anything that is not well formed UTF-8, or encodes a C1 control,
  becomes `?`. Nothing a server or another user sends can move the cursor or change the
  terminal.
- If the server closes the connection the client stays up, shows `[disconnected]`, and keeps
  its windows; `/quit` and run `irc` again to reconnect. A server that stops reading is given
  two seconds to take a line and is then treated the same way.
- The session ends only from the keyboard. The terminal read cannot be cancelled, so the client
  stops its reader at the key that ends the session, and the next key goes to the shell.
- Without nick lists the client doesn't know which channels a user was in, so their quits are
  shown in the status window (and in a private conversation with them).
- Other kernel threads printing to the console write over the screen; Ctrl-L repaints.
- `irc ... &` does not work: the shell would keep reading the same input.

## Implementation

`app/irc/client.h` describes the threads: a UI thread that owns all state and the screen, and
two reader threads, for the terminal and the socket, that hand over what they read one buffer
at a time and wait to be told to continue. `parse.cpp` (IRC lines, CTCP, sanitizing) and
`scrollback.cpp` (per-window line storage and word wrap) are free of I/O and have unit tests:
`ut irc_parse_tests` and `ut irc_scrollback_tests`.

To try it against a local server, run one on the host (ngircd, for one) and boot with QEMU's
user networking, which puts the host at 10.0.2.2:

```text
scripts/do-qemuarm -6 -n
] irc 10.0.2.2:6667 lktest #test
```
