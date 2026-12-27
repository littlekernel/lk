/*
 * Copyright (c) 2021 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include "client.h"

#include <lk/console_cmd.h>
#include <lk/err.h>
#include <new>
#include <platform/debug.h>
#include <platform/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * irc [server[:port]] [nick] [#channel[,#channel...]]
 *
 * See client.h for how the session is put together, and docs/irc.md for using it.
 */

namespace irc {

namespace {

constexpr const char *default_server = "irc.sortix.org";
constexpr uint16_t default_port = 6667;
constexpr const char *default_nick = "geist-lk";
constexpr const char *default_channels = "#sortix";

// how long a lone ESC waits for the rest of a sequence, and a size query for its reply
constexpr lk_time_t esc_timeout = 50;
constexpr lk_time_t cpr_timeout = 500;

} // namespace

client::client(const config &cfg) : cfg_(cfg) {
    strlcpy(nick_, cfg.nick, sizeof(nick_));
    event_init(&wake_, false, EVENT_FLAG_AUTOUNSIGNAL);
    sem_init(&tty_ack_, 0);
    sem_init(&sock_ack_, 0);
}

client::~client() {
    if (sock_) {
        tcp_close(sock_);
    }
    for (size_t i = 0; i < nwin_; i++) {
        delete win_[i];
    }
    event_destroy(&wake_);
    sem_destroy(&tty_ack_);
    sem_destroy(&sock_ack_);
}

status_t client::init() {
    return open_window("", false, true) ? NO_ERROR : ERR_NO_MEMORY;
}

status_t client::connect() {
    printf("irc: connecting to %s port %u\n", cfg_.server, cfg_.port);
    status_t err = minip_resolve(cfg_.server, &server_ip_);
    if (err < 0) {
        printf("irc: cannot resolve '%s': %d\n", cfg_.server, err);
        return err;
    }
    err = tcp_connect(&sock_, server_ip_, cfg_.port);
    if (err < 0) {
        printf("irc: cannot connect to %u.%u.%u.%u port %u: %d\n", IPV4_SPLIT(server_ip_),
               cfg_.port, err);
        if (sock_) {
            tcp_close(sock_); // a failed handshake still hands out the socket
            sock_ = nullptr;
        }
        return err;
    }
    strlcpy(server_name_, cfg_.server, sizeof(server_name_));
    return NO_ERROR;
}

void client::set_flag(bool *flag) {
    arch_interrupt_saved_state_t state = spin_lock_irqsave(&flag_lock_);
    *flag = true;
    spin_unlock_irqrestore(&flag_lock_, state);
}

bool client::take_flag(bool *flag) {
    arch_interrupt_saved_state_t state = spin_lock_irqsave(&flag_lock_);
    const bool was = *flag;
    *flag = false;
    spin_unlock_irqrestore(&flag_lock_, state);
    return was;
}

bool client::quitting() {
    arch_interrupt_saved_state_t state = spin_lock_irqsave(&flag_lock_);
    const bool q = quit_;
    spin_unlock_irqrestore(&flag_lock_, state);
    return q;
}

int client::tty_reader_entry(void *arg) {
    static_cast<client *>(arg)->tty_reader();
    return 0;
}

int client::sock_reader_entry(void *arg) {
    static_cast<client *>(arg)->sock_reader();
    return 0;
}

void client::tty_reader() {
    for (;;) {
        // one byte at a time: consoles with an input buffer would otherwise hand over keys
        // typed after the one that ends the session
        char c;
        ssize_t r = io_read(in_, &c, 1);
        if (r == 0) {
            continue;
        }
        tty_byte_ = (uint8_t)c;
        tty_err_ = r < 0 ? r : 0;
        set_flag(&tty_ready_);
        event_signal(&wake_, true);
        sem_wait(&tty_ack_);
        if (r < 0 || quitting()) {
            return;
        }
    }
}

void client::sock_reader() {
    for (;;) {
        ssize_t n = tcp_read(reader_sock_, sock_buf_, sizeof(sock_buf_));
        sock_len_ = n;
        set_flag(&sock_ready_);
        event_signal(&wake_, true);
        sem_wait(&sock_ack_);
        if (n <= 0 || quitting()) {
            break;
        }
    }
    tcp_socket_unref(reader_sock_);
}

status_t client::start_threads() {
    tty_thread_ =
        thread_create("irc tty", &tty_reader_entry, this, DEFAULT_PRIORITY, reader_stack_size);
    sock_thread_ =
        thread_create("irc socket", &sock_reader_entry, this, DEFAULT_PRIORITY, reader_stack_size);
    if (!tty_thread_ || !sock_thread_) {
        // Neither has run. One that was created stays suspended for good: a terminal reader
        // let loose would take the shell's input.
        tty_thread_ = sock_thread_ = nullptr;
        return ERR_NO_MEMORY;
    }
    threads_stopped_ = false;
    // the reader's own reference, so the socket can be closed at any point of its loop
    reader_sock_ = sock_;
    tcp_socket_ref(reader_sock_);
    thread_resume(tty_thread_);
    thread_resume(sock_thread_);
    return NO_ERROR;
}

void client::stop_threads() {
    // The terminal reader is parked on its acknowledgement, which the loop gives after the
    // key that set quit_. The socket reader is parked likewise, or in tcp_read, which closing
    // the socket wakes.
    set_flag(&quit_);
    if (sock_) {
        tcp_close(sock_);
        sock_ = nullptr;
    }
    sem_post(&sock_ack_, false);

    bool ok = true;
    int ret;
    if (thread_join(sock_thread_, &ret, 5000) < 0) {
        ok = false;
    }
    if (thread_join(tty_thread_, &ret, 5000) < 0) {
        ok = false;
    }
    threads_stopped_ = ok;
}

void client::run() {
    in_ = stdin->io;
    out_io_ = stdout->io;
    term_out_init(&out_, out_io_, out_buf_, sizeof(out_buf_));
    term_keys_init(&keys_);
    term_lineedit_init(&edit_, edit_buf_, sizeof(edit_buf_), edit_hist_, sizeof(edit_hist_));

    if (start_threads() < 0) {
        printf("irc: cannot start the reader threads\n");
        return;
    }

    print(status(), style::normal, act_none, "LK IRC client, connected to %s (%u.%u.%u.%u) port %u",
          server_name_, IPV4_SPLIT(server_ip_), cfg_.port);
    print(status(), style::normal, act_none,
          "/help lists the commands; Alt-1..9 or Ctrl-N/P switch windows, PgUp/PgDn scroll");

    term_out_alt_screen(&out_, true);
    term_out_clear_screen(&out_);
    ask_size();

    register_nick();
    loop();

    term_out_teardown(&out_, rows_);
    term_out_alt_screen(&out_, false);
    term_out_flush(&out_);

    stop_threads();
}

void client::ask_size() {
    // a pc's own screen knows its size; a serial terminal has to be asked, and answers as input
    unsigned int cols, rows;
    if (platform_console_size(&cols, &rows) == NO_ERROR) {
        term_keys_cancel_cpr(&keys_);
        set_size(rows, cols);
        return;
    }
    term_query_size(&out_, &keys_);
    cpr_deadline_ = current_time() + cpr_timeout;
}

void client::set_size(unsigned int rows, unsigned int cols) {
    rows_ = rows < 6 ? 6 : (rows > 255 ? 255 : rows);
    cols_ = cols < 20 ? 20 : (cols > 512 ? 512 : cols);
    sized_ = true;
    need_full_ = true;
}

void client::loop() {
    while (!quitting()) {
        lk_time_t timeout = INFINITE_TIME;
        const lk_time_t now = current_time();
        if (term_keys_pending(&keys_)) {
            timeout = esc_deadline_ > now ? esc_deadline_ - now : 0;
        } else if (term_keys_cpr_awaited(&keys_)) {
            timeout = cpr_deadline_ > now ? cpr_deadline_ - now : 0;
        }
        event_wait_timeout(&wake_, timeout);

        bool typed = false;
        if (take_flag(&tty_ready_)) {
            typed = true;
            if (tty_err_ < 0) {
                // the terminal went away (a closed remote session); nobody to show anything to
                set_flag(&quit_);
            } else {
                handle_byte(tty_byte_);
            }
            // after the key is acted on, so a key that ends the session ends the reader too
            sem_post(&tty_ack_, false);
        }
        if (take_flag(&sock_ready_)) {
            handle_socket(sock_len_);
            sem_post(&sock_ack_, false);
        }

        // A sequence times out only on a pass that brought no key byte: one that arrived late,
        // because a slow terminal was being drawn to, still counts. The size reply waits for an
        // open sequence, which may be its beginning. Traffic from the server delays neither.
        const lk_time_t before = current_time();
        if (!typed && term_keys_pending(&keys_) && before >= esc_deadline_) {
            term_key_t k;
            if (term_keys_timeout(&keys_, &k)) {
                handle_key(k);
            }
        }
        if (term_keys_cpr_awaited(&keys_) && !term_keys_pending(&keys_) &&
            before >= cpr_deadline_) {
            // no reply: a terminal that doesn't answer, or nothing at the other end
            term_keys_cancel_cpr(&keys_);
            if (!sized_) {
                set_size(24, 80);
            } else {
                need_full_ = true;
            }
        }

        render_frame();

        // from after drawing, which blocks at the speed of the terminal: on a slow serial line
        // that alone is longer than the timeout
        if (typed) {
            esc_deadline_ = current_time() + esc_timeout;
        }
    }
}

void client::handle_byte(uint8_t c) {
    term_key_t k;
    if (term_keys_feed(&keys_, c, &k)) {
        handle_key(k);
    }
}

void client::handle_key(const term_key_t &k) {
    if (k.code == TERM_KEY_CPR) {
        set_size(k.row, k.col);
        return;
    }

    // window and screen keys come before the line editor's
    if (k.code == TERM_KEY_CHAR && k.mods == TERM_MOD_ALT && k.ch >= '0' && k.ch <= '9') {
        switch_window(k.ch == '0' ? 9 : k.ch - '1');
        return;
    }
    if ((k.code == TERM_KEY_CHAR && k.mods == TERM_MOD_CTRL && k.ch == 'n') ||
        (k.code == TERM_KEY_RIGHT && k.mods == TERM_MOD_ALT)) {
        switch_window((cur_ + 1) % nwin_);
        return;
    }
    if ((k.code == TERM_KEY_CHAR && k.mods == TERM_MOD_CTRL && k.ch == 'p') ||
        (k.code == TERM_KEY_LEFT && k.mods == TERM_MOD_ALT)) {
        switch_window((cur_ + nwin_ - 1) % nwin_);
        return;
    }
    if (k.code == TERM_KEY_CHAR && k.mods == TERM_MOD_CTRL && k.ch == 'l') {
        // redraw, and find out the size again in case it changed
        term_out_invalidate(&out_);
        need_full_ = true;
        ask_size();
        return;
    }
    if (k.code == TERM_KEY_PGUP || k.code == TERM_KEY_PGDN) {
        scroll_page(k.code == TERM_KEY_PGUP ? 1 : -1);
        return;
    }

    switch (term_lineedit_key(&edit_, &k)) {
        case TERM_LINEEDIT_ENTER:
            strlcpy(submit_buf_, term_lineedit_text(&edit_), sizeof(submit_buf_));
            term_lineedit_commit(&edit_);
            need_input_ = true;
            if (submit_buf_[0]) {
                submit(submit_buf_);
            }
            break;
        case TERM_LINEEDIT_CHANGED:
            need_input_ = true;
            break;
        default:
            break;
    }
}

void client::handle_socket(ssize_t len) {
    if (len <= 0) {
        disconnected(len);
        return;
    }
    // a stalled connection is over as far as the user is concerned; the reader only keeps going
    // to notice its end
    for (ssize_t i = 0; i < len && !stalled_; i++) {
        const char c = sock_buf_[i];
        if (c == '\n') {
            if (!in_overflow_) {
                size_t n = in_len_;
                if (n > 0 && in_line_[n - 1] == '\r') {
                    n--;
                }
                handle_line(std::string_view(in_line_, n));
            }
            in_len_ = 0;
            in_overflow_ = false;
        } else if (in_len_ < sizeof(in_line_)) {
            in_line_[in_len_++] = c;
        } else {
            in_overflow_ = true; // longer than any legal line: drop it whole
        }
    }
}

namespace {

int cmd_irc(int argc, const console_cmd_args *argv) {
    if (argc > 1 && (strcmp(argv[1].str, "-h") == 0 || strcmp(argv[1].str, "help") == 0)) {
        printf("usage: %s [server[:port]] [nick] [#channel[,#channel...]]\n", argv[0].str);
        printf("defaults: %s:%u %s %s\n", default_server, default_port, default_nick,
               default_channels);
        return 0;
    }

    char server[name_len];
    config cfg = { default_server, default_port, default_nick, default_channels };
    if (argc > 1) {
        strlcpy(server, argv[1].str, sizeof(server));
        char *colon = strchr(server, ':');
        if (colon) {
            *colon = 0;
            int port = atoi(colon + 1);
            if (port <= 0 || port > 65535) {
                printf("irc: bad port '%s'\n", colon + 1);
                return ERR_INVALID_ARGS;
            }
            cfg.port = (uint16_t)port;
        }
        cfg.server = server;
    }
    if (argc > 2) {
        cfg.nick = argv[2].str;
    }
    if (argc > 3) {
        cfg.channels = argv[3].str;
    }

    client *c = new (std::nothrow) client(cfg);
    if (!c) {
        return ERR_NO_MEMORY;
    }
    status_t err = c->init();
    if (err == NO_ERROR) {
        err = c->connect();
    }
    if (err < 0) {
        delete c;
        return err;
    }

    // the session gets a thread of its own: the shell's stack is too small for it on some
    // targets
    thread_t *t = thread_create(
        "irc",
        [](void *arg) -> int {
            static_cast<client *>(arg)->run();
            return 0;
        },
        c, DEFAULT_PRIORITY, ui_stack_size);
    if (!t) {
        delete c;
        return ERR_NO_MEMORY;
    }
    thread_resume(t);
    int ret;
    thread_join(t, &ret, INFINITE_TIME);

    if (c->can_free()) {
        delete c;
    } else {
        printf("irc: a reader thread did not stop; leaving the session allocated\n");
    }
    return 0;
}

} // namespace

} // namespace irc

STATIC_COMMAND_START
STATIC_COMMAND("irc", "IRC client: irc [server[:port]] [nick] [#channel,...]", &irc::cmd_irc)
STATIC_COMMAND_END(irc);
