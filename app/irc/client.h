/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <app/irc/parse.h>
#include <app/irc/scrollback.h>
#include <kernel/event.h>
#include <kernel/semaphore.h>
#include <kernel/spinlock.h>
#include <kernel/thread.h>
#include <lib/io.h>
#include <lib/minip.h>
#include <lib/term.h>
#include <lk/compiler.h>
#include <lk/cpp.h>
#include <stdint.h>
#include <string_view>

/*
 * The full-screen IRC client. One thread, the UI thread, owns all of the state and the screen.
 * Two reader threads block on the terminal and on the socket; each hands what it read to the
 * UI thread through a one slot mailbox (a ready flag and the shared wake event) and waits for
 * the UI to acknowledge it before reading again. That waiting is what lets the session end
 * cleanly: a terminal read cannot be cancelled, so the session only ends on a key, while the
 * terminal reader is parked waiting for that key's acknowledgement, and the socket reader
 * gives TCP its backpressure the same way.
 *
 * Screen layout, rows from the top:
 *
 *   0             topic of the current window
 *   1 .. rows-3   scrolling text of the current window (the terminal's scroll region)
 *   rows-2        status bar: nick, window, activity, "more"
 *   rows-1        input line
 */

namespace irc {

#if LK_EMBEDDED
constexpr size_t max_windows = 4;
constexpr size_t scrollback_bytes = 2048;
constexpr size_t ui_stack_size = 4096;
constexpr size_t reader_stack_size = 2048;
#else
constexpr size_t max_windows = 10; // Alt-1 .. Alt-0
constexpr size_t scrollback_bytes = 16384;
constexpr size_t ui_stack_size = 8192;
constexpr size_t reader_stack_size = 4096;
#endif

constexpr size_t name_len = 64;
constexpr size_t topic_len = 256;
constexpr size_t nick_len = 32;
constexpr size_t input_len = 400;
constexpr size_t text_len = 600; // one formatted line of scrollback

enum activity : uint8_t {
    act_none,
    act_event,
    act_message,
    act_highlight,
};

struct window {
    char name[name_len]; // empty for the status window
    char topic[topic_len];
    scrollback sb;
    uint8_t activity;
    bool channel;
    bool joined;
    size_t scroll; // display rows scrolled back from the newest
};

struct config {
    const char *server;
    uint16_t port;
    const char *nick;
    const char *channels; // comma separated, may be null
};

class client {
  public:
    explicit client(const config &cfg);
    ~client();

    // Allocate the status window. Before anything else.
    status_t init();

    // Resolve and connect, printing progress on the console as it goes.
    status_t connect();

    // The full-screen session, on the calling thread; returns once the user quits.
    void run();

    // False if a reader thread could not be stopped, in which case the client must be leaked.
    bool can_free() const { return threads_stopped_; }

  private:
    DISALLOW_COPY_ASSIGN_AND_MOVE(client);

    // display row of a wrapped line
    struct rowpos {
        size_t line;
        size_t row;
    };

    // threads and the event loop (irc.cpp)
    static int tty_reader_entry(void *arg);
    static int sock_reader_entry(void *arg);
    void tty_reader();
    void sock_reader();
    status_t start_threads();
    void stop_threads();
    void loop();
    void handle_byte(uint8_t c);
    void handle_key(const term_key_t &k);
    void handle_socket(ssize_t len);
    void ask_size();
    void set_size(unsigned int rows, unsigned int cols);
    void set_flag(bool *flag);
    bool take_flag(bool *flag);
    bool quitting();

    // protocol, commands and windows (protocol.cpp)
    void send(const char *fmt, ...) __PRINTFLIKE(2, 3);
    void register_nick();
    void handle_line(std::string_view line);
    void on_privmsg(const message &m, bool notice);
    void on_ctcp(const message &m, std::string_view cmd, std::string_view args, bool notice);
    void on_numeric(const message &m, int num);
    void submit(const char *text);
    void command(const char *line);
    void say(window *w, const char *text, bool action);
    void disconnected(ssize_t err);
    void mark_disconnected();
    bool connected() const { return sock_ && !stalled_; }
    bool is_me(std::string_view nick) const;

    window *find_window(std::string_view name);
    window *query_window(std::string_view nick, bool focus);
    window *open_window(std::string_view name, bool channel, bool focus);
    void close_window(size_t index);
    void switch_window(size_t index);
    window *current() const { return win_[cur_]; }
    window *status() const { return win_[0]; }
    void print(window *w, style s, activity a, const char *fmt, ...) __PRINTFLIKE(5, 6);
    void print_msg(window *w, style s, activity a, std::string_view prefix, std::string_view text);
    void add_line(window *w, style s, activity a, size_t prefix_len, std::string_view text);

    // screen (screen.cpp)
    void redraw_all();
    void draw_topic();
    void draw_status();
    void draw_text();
    void draw_input();
    void draw_row(unsigned int y, const scrollback::line &l, size_t row);
    void live_append(window *w, const scrollback::line &l);
    size_t line_rows(const scrollback::line &l) const;
    size_t step_back(window *w, rowpos *p, size_t n) const;
    void scroll_page(int dir);
    void render_frame();
    unsigned int text_rows() const { return rows_ - 3; }

    const config cfg_;
    char server_name_[name_len] = {};
    ipv4_addr_t server_ip_ = 0;
    tcp_socket_t *sock_ = nullptr;
    tcp_socket_t *reader_sock_ = nullptr; // the same socket, on the reader's own reference
    char nick_[nick_len] = {};
    bool stalled_ = false; // the server stopped reading; sock_ is open but of no more use
    bool registered_ = false;
    bool join_focus_ = false; // switch to the next channel we join

    window *win_[max_windows] = {};
    size_t nwin_ = 0;
    size_t cur_ = 0;

    // terminal
    io_handle_t *in_ = nullptr;
    io_handle_t *out_io_ = nullptr;
    term_out_t out_ = {};
    char out_buf_[2048];
    term_keys_t keys_ = {};
    term_lineedit_t edit_ = {};
    char edit_buf_[input_len];
    char edit_hist_[2048];
    lk_time_t esc_deadline_ = 0;
    lk_time_t cpr_deadline_ = 0;
    bool sized_ = false;
    unsigned int rows_ = 24;
    unsigned int cols_ = 80;

    // what the next frame redraws
    bool need_full_ = false;
    bool need_text_ = false;
    bool need_topic_ = false;
    bool need_status_ = false;
    bool need_input_ = false;
    size_t frame_rows_ = 0; // rows scrolled in by live appends this frame

    // reader threads and their mailboxes
    thread_t *tty_thread_ = nullptr;
    thread_t *sock_thread_ = nullptr;
    event_t wake_;
    semaphore_t tty_ack_;
    semaphore_t sock_ack_;
    // the mailbox flags, under flag_lock_ (std::atomic<bool> is not lock-free everywhere)
    spin_lock_t flag_lock_ = SPIN_LOCK_INITIAL_VALUE;
    bool tty_ready_ = false;
    bool sock_ready_ = false;
    bool quit_ = false;
    uint8_t tty_byte_ = 0;
    ssize_t tty_err_ = 0;
    ssize_t sock_len_ = 0;
    char sock_buf_[512];
    bool threads_stopped_ = true;

    // scratch for assembling and formatting lines
    char in_line_[1024];
    size_t in_len_ = 0;
    bool in_overflow_ = false;
    char fmt_buf_[text_len];
    char text_buf_[text_len];
    char send_buf_[512];
    char join_buf_[text_len];
    char submit_buf_[input_len];
};

} // namespace irc
