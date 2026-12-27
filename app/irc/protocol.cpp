/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include "client.h"

#include <lib/version.h>
#include <lk/err.h>
#include <new>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace irc {

namespace {

using std::string_view;

char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

// case-insensitive substring
bool contains_nocase(string_view hay, string_view needle) {
    if (needle.empty() || needle.size() > hay.size()) {
        return false;
    }
    for (size_t i = 0; i + needle.size() <= hay.size(); i++) {
        if (equal_nocase(hay.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

// params [from, nparams) joined by spaces into out
string_view join_params(const message &m, size_t from, char *out, size_t cap) {
    size_t n = 0;
    for (size_t i = from; i < m.nparams && n + 1 < cap; i++) {
        if (i > from) {
            out[n++] = ' ';
        }
        for (char c : m.params[i]) {
            if (n + 1 >= cap) {
                break;
            }
            out[n++] = c;
        }
    }
    out[n] = 0;
    return string_view(out, n);
}

// the first word of s, and s advanced past it and the spaces after it
string_view take_word(const char **s) {
    const char *p = *s;
    while (*p == ' ') {
        p++;
    }
    const char *start = p;
    while (*p && *p != ' ') {
        p++;
    }
    string_view word(start, p - start);
    while (*p == ' ') {
        p++;
    }
    *s = p;
    return word;
}

bool command_is(string_view cmd, const char *name) {
    return equal_nocase(cmd, name);
}

// How long a send waits for a server that isn't reading. The whole client waits with it, so
// not long, but a line only waits at all once the socket's transmit buffer is full.
constexpr lk_time_t send_timeout = 2000;

// length of s without a UTF-8 sequence that its end cuts short
size_t whole_code_points(const char *s, size_t len) {
    size_t lead = len;
    while (lead > 0 && len - lead < 3 && ((uint8_t)s[lead - 1] & 0xc0) == 0x80) {
        lead--;
    }
    if (lead == 0 || (uint8_t)s[lead - 1] < 0xc0) {
        return len; // ends in ASCII, or was not UTF-8 to begin with
    }
    lead--;
    const uint8_t c = (uint8_t)s[lead];
    const size_t need = c >= 0xf0 ? 4 : (c >= 0xe0 ? 3 : 2);
    return len - lead < need ? lead : len;
}

} // namespace

bool client::is_me(string_view nick) const {
    return equal_nocase(nick, nick_);
}

void client::send(const char *fmt, ...) {
    if (!connected()) {
        print(current(), style::error, act_none, "Not connected");
        return;
    }
    // room for CR LF inside the 512 byte limit
    const size_t max = sizeof(send_buf_) - 2;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(send_buf_, max + 1, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    size_t len = (size_t)n > max ? whole_code_points(send_buf_, max) : (size_t)n;
    for (size_t i = 0; i < len; i++) {
        if (send_buf_[i] == '\r' || send_buf_[i] == '\n' || send_buf_[i] == 0) {
            send_buf_[i] = ' '; // never a second command smuggled into one line
        }
    }
    send_buf_[len++] = '\r';
    send_buf_[len++] = '\n';
    ssize_t sent = tcp_write_timeout(sock_, send_buf_, len, send_timeout);
    if (sent == ERR_TIMED_OUT || (sent >= 0 && (size_t)sent < len)) {
        // The server has stopped reading, and may have been left with half a line, so nothing
        // more can be sent. Any other error the socket reader sees too, and reports. It may be
        // in tcp_read now, so the socket stays open until it ends or the session does.
        print(status(), style::error, act_highlight, "%s has stopped reading: disconnected",
              server_name_);
        mark_disconnected();
        stalled_ = true;
    }
}

void client::register_nick() {
    send("NICK %s", nick_);
    send("USER %s 0 * :LK IRC client", nick_);
}

void client::disconnected(ssize_t err) {
    if (!stalled_) {
        print(status(), style::error, act_highlight, "Disconnected from %s (%d)", server_name_,
              (int)err);
    }
    // the socket reader is parked on its acknowledgement and exits after it, so the socket
    // can go now
    if (sock_) {
        tcp_close(sock_);
        sock_ = nullptr;
    }
    mark_disconnected();
}

void client::mark_disconnected() {
    registered_ = false;
    for (size_t i = 1; i < nwin_; i++) {
        win_[i]->joined = false;
    }
    need_status_ = true;
}

window *client::find_window(string_view name) {
    for (size_t i = 1; i < nwin_; i++) {
        if (equal_nocase(win_[i]->name, name)) {
            return win_[i];
        }
    }
    return nullptr;
}

window *client::open_window(string_view name, bool channel, bool focus) {
    if (nwin_ > 0) {
        window *w = find_window(name);
        if (w) {
            if (focus) {
                for (size_t i = 0; i < nwin_; i++) {
                    if (win_[i] == w) {
                        switch_window(i);
                    }
                }
            }
            return w;
        }
    }
    if (nwin_ == max_windows) {
        print(status(), style::error, act_event, "No room for a window for %.*s", (int)name.size(),
              name.data());
        return nullptr;
    }
    window *w = new (std::nothrow) window{};
    if (!w || !w->sb.init(scrollback_bytes)) {
        delete w;
        return nullptr;
    }
    size_t n = name.size() < name_len - 1 ? name.size() : name_len - 1;
    memcpy(w->name, name.data(), n);
    w->name[n] = 0;
    w->channel = channel;
    win_[nwin_++] = w;
    need_status_ = true;
    if (focus) {
        switch_window(nwin_ - 1);
    }
    return w;
}

window *client::query_window(string_view nick, bool focus) {
    window *w = find_window(nick);
    if (!w) {
        w = open_window(nick, false, focus);
    }
    return w ? w : status();
}

void client::close_window(size_t index) {
    if (index == 0 || index >= nwin_) {
        return;
    }
    delete win_[index];
    for (size_t i = index; i + 1 < nwin_; i++) {
        win_[i] = win_[i + 1];
    }
    nwin_--;
    win_[nwin_] = nullptr;
    switch_window(cur_ >= index ? cur_ - 1 : cur_);
    need_full_ = true;
}

void client::switch_window(size_t index) {
    if (index >= nwin_) {
        return;
    }
    cur_ = index;
    current()->activity = act_none;
    need_text_ = need_topic_ = need_status_ = need_input_ = true;
}

void client::add_line(window *w, style s, activity a, size_t prefix_len, string_view text) {
    w->sb.append(s, prefix_len, text);
    const scrollback::line l = w->sb.get(w->sb.newest());
    if (w->scroll > 0) {
        // a window scrolled back stays where the user put it, on screen or not
        w->scroll += line_rows(l);
        if (w == current()) {
            need_status_ = true;
        }
    } else if (w == current() && sized_) {
        live_append(w, l);
    }
    if (w != current() && a > w->activity) {
        w->activity = a;
        need_status_ = true;
    }
}

void client::print(window *w, style s, activity a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(fmt_buf_, sizeof(fmt_buf_), fmt, ap);
    va_end(ap);
    size_t n = sanitize(fmt_buf_, text_buf_, sizeof(text_buf_));
    add_line(w, s, a, 0, string_view(text_buf_, n));
}

void client::print_msg(window *w, style s, activity a, string_view prefix, string_view text) {
    size_t p = sanitize(prefix, text_buf_, sizeof(text_buf_));
    size_t n = sanitize(text, text_buf_ + p, sizeof(text_buf_) - p);
    add_line(w, s, a, p, string_view(text_buf_, p + n));
}

void client::handle_line(string_view line) {
    message m;
    if (!parse(line, &m)) {
        return;
    }
    const string_view cmd = m.command;
    const string_view p0 = m.nparams > 0 ? m.params[0] : string_view();
    const string_view p1 = m.nparams > 1 ? m.params[1] : string_view();
    const int num = numeric(m);

    if (num >= 0) {
        on_numeric(m, num);
    } else if (cmd == "PING") {
        send("PONG :%.*s", (int)p0.size(), p0.data());
    } else if (cmd == "PRIVMSG" || cmd == "NOTICE") {
        on_privmsg(m, cmd == "NOTICE");
    } else if (cmd == "JOIN") {
        if (is_me(m.nick)) {
            window *w = open_window(p0, true, join_focus_);
            join_focus_ = false;
            if (w) {
                w->joined = true;
                print(w, style::event, act_event, "-!- You have joined %.*s", (int)p0.size(),
                      p0.data());
            }
        } else if (window *w = find_window(p0)) {
            print(w, style::event, act_event, "-!- %.*s [%.*s@%.*s] has joined %.*s",
                  (int)m.nick.size(), m.nick.data(), (int)m.user.size(), m.user.data(),
                  (int)m.host.size(), m.host.data(), (int)p0.size(), p0.data());
        }
    } else if (cmd == "PART") {
        window *w = find_window(p0);
        if (is_me(m.nick)) {
            print(status(), style::event, act_none, "-!- You have left %.*s", (int)p0.size(),
                  p0.data());
            for (size_t i = 1; i < nwin_; i++) {
                if (win_[i] == w) {
                    close_window(i);
                }
            }
        } else if (w) {
            print(w, style::event, act_event, "-!- %.*s has left %.*s [%.*s]", (int)m.nick.size(),
                  m.nick.data(), (int)p0.size(), p0.data(), (int)p1.size(), p1.data());
        }
    } else if (cmd == "KICK") {
        const string_view reason = m.nparams > 2 ? m.params[2] : string_view();
        window *w = find_window(p0);
        if (!w) {
            w = status();
        }
        const bool me = is_me(p1);
        if (me) {
            w->joined = false;
        }
        print(w, me ? style::highlight : style::event, me ? act_highlight : act_event,
              "-!- %.*s was kicked from %.*s by %.*s [%.*s]", (int)p1.size(), p1.data(),
              (int)p0.size(), p0.data(), (int)m.nick.size(), m.nick.data(), (int)reason.size(),
              reason.data());
    } else if (cmd == "QUIT") {
        // without nick lists the channels a user was in are unknown: their query and status
        if (window *w = find_window(m.nick)) {
            print(w, style::event, act_event, "-!- %.*s has quit [%.*s]", (int)m.nick.size(),
                  m.nick.data(), (int)p0.size(), p0.data());
        }
        print(status(), style::event, act_none, "-!- %.*s has quit [%.*s]", (int)m.nick.size(),
              m.nick.data(), (int)p0.size(), p0.data());
    } else if (cmd == "NICK") {
        if (is_me(m.nick)) {
            size_t n = p0.size() < nick_len - 1 ? p0.size() : nick_len - 1;
            memcpy(nick_, p0.data(), n);
            nick_[n] = 0;
            print(status(), style::event, act_none, "-!- You are now known as %s", nick_);
            need_status_ = true;
        } else {
            if (window *w = find_window(m.nick)) {
                size_t n = p0.size() < name_len - 1 ? p0.size() : name_len - 1;
                memcpy(w->name, p0.data(), n);
                w->name[n] = 0;
                print(w, style::event, act_event, "-!- %.*s is now known as %.*s",
                      (int)m.nick.size(), m.nick.data(), (int)p0.size(), p0.data());
                need_topic_ = need_status_ = need_input_ = true;
            }
            print(status(), style::event, act_none, "-!- %.*s is now known as %.*s",
                  (int)m.nick.size(), m.nick.data(), (int)p0.size(), p0.data());
        }
    } else if (cmd == "MODE") {
        window *w = find_window(p0);
        join_params(m, 1, join_buf_, sizeof(join_buf_));
        print(w ? w : status(), style::event, act_event, "-!- mode/%.*s [%s] by %.*s",
              (int)p0.size(), p0.data(), join_buf_, (int)m.nick.size(), m.nick.data());
    } else if (cmd == "TOPIC") {
        if (window *w = find_window(p0)) {
            sanitize(p1, w->topic, sizeof(w->topic));
            print(w, style::event, act_event, "-!- %.*s changed the topic of %.*s to: %.*s",
                  (int)m.nick.size(), m.nick.data(), (int)p0.size(), p0.data(), (int)p1.size(),
                  p1.data());
            if (w == current()) {
                need_topic_ = true;
            }
        }
    } else if (cmd == "INVITE") {
        print(status(), style::highlight, act_highlight, "-!- %.*s invites you to %.*s",
              (int)m.nick.size(), m.nick.data(), (int)p1.size(), p1.data());
    } else if (cmd == "ERROR") {
        print(status(), style::error, act_highlight, "-!- %.*s", (int)p0.size(), p0.data());
    } else {
        print(status(), style::normal, act_none, "%.*s", (int)line.size(), line.data());
    }
}

void client::on_privmsg(const message &m, bool notice) {
    if (m.nparams < 2) {
        return;
    }
    const string_view target = m.params[0];
    string_view text = m.params[1];
    const bool from_server = m.user.empty() && m.host.empty();

    string_view ctcp_cmd, ctcp_args;
    bool action = false;
    if (ctcp(text, &ctcp_cmd, &ctcp_args)) {
        if (ctcp_cmd == "ACTION" && !notice) {
            text = ctcp_args;
            action = true;
        } else {
            on_ctcp(m, ctcp_cmd, ctcp_args, notice);
            return;
        }
    }

    window *w;
    if (is_channel(target)) {
        w = find_window(target);
        if (!w) {
            w = status();
        }
    } else if (notice || from_server) {
        w = find_window(m.nick);
        if (!w) {
            w = status();
        }
    } else {
        w = query_window(m.nick, false);
    }

    const bool to_me = !is_channel(target) && !from_server;
    const bool mention = contains_nocase(text, nick_);
    style s = style::message;
    activity a = act_message;
    if (to_me || mention) {
        s = style::highlight;
        a = act_highlight;
    }

    char prefix[nick_len + 8];
    if (notice) {
        snprintf(prefix, sizeof(prefix), "-%.*s- ", (int)m.nick.size(), m.nick.data());
        s = (to_me || mention) ? style::highlight : style::notice;
        a = from_server ? act_event : a;
    } else if (action) {
        snprintf(prefix, sizeof(prefix), " * %.*s ", (int)m.nick.size(), m.nick.data());
        if (s == style::message) {
            s = style::action;
        }
    } else {
        snprintf(prefix, sizeof(prefix), "<%.*s> ", (int)m.nick.size(), m.nick.data());
    }
    if (w == status() && is_channel(target)) {
        // no window for the channel: say which one
        char both[nick_len + name_len + 8];
        snprintf(both, sizeof(both), "%.*s/%s", (int)target.size(), target.data(), prefix);
        print_msg(w, s, a, both, text);
        return;
    }
    print_msg(w, s, a, prefix, text);
}

void client::on_ctcp(const message &m, string_view cmd, string_view args, bool notice) {
    if (notice) {
        print(status(), style::notice, act_event, "CTCP %.*s reply from %.*s: %.*s",
              (int)cmd.size(), cmd.data(), (int)m.nick.size(), m.nick.data(), (int)args.size(),
              args.data());
        return;
    }
    if (cmd == "VERSION") {
        send("NOTICE %.*s :\x01VERSION LK %s (%s) littlekernel\x01", (int)m.nick.size(),
             m.nick.data(), lk_version.buildid, lk_version.arch);
    } else if (cmd == "PING") {
        send("NOTICE %.*s :\x01PING %.*s\x01", (int)m.nick.size(), m.nick.data(), (int)args.size(),
             args.data());
    }
    print(status(), style::notice, act_event, "CTCP %.*s from %.*s", (int)cmd.size(), cmd.data(),
          (int)m.nick.size(), m.nick.data());
}

void client::on_numeric(const message &m, int num) {
    const string_view me = m.nparams > 0 ? m.params[0] : string_view();
    const string_view last = m.nparams > 0 ? m.params[m.nparams - 1] : string_view();

    switch (num) {
        case 1: { // welcome
            registered_ = true;
            size_t n = me.size() < nick_len - 1 ? me.size() : nick_len - 1;
            memcpy(nick_, me.data(), n);
            nick_[n] = 0;
            need_status_ = true;
            print(status(), style::normal, act_none, "%.*s", (int)last.size(), last.data());
            if (cfg_.channels && cfg_.channels[0]) {
                join_focus_ = true;
                send("JOIN %s", cfg_.channels);
            }
            return;
        }
        case 433: // nick in use
            if (!registered_) {
                size_t n = strlen(nick_);
                if (n + 1 >= nick_len) {
                    break; // out of variations: show the error, /nick picks another
                }
                nick_[n] = '_';
                nick_[n + 1] = 0;
                need_status_ = true;
                print(status(), style::error, act_none, "Nick in use, trying %s", nick_);
                send("NICK %s", nick_);
                return;
            }
            break;
        case 332: // topic: me channel :topic
            if (m.nparams >= 3) {
                if (window *w = find_window(m.params[1])) {
                    sanitize(m.params[2], w->topic, sizeof(w->topic));
                    if (w == current()) {
                        need_topic_ = true;
                    }
                    print(w, style::event, act_none, "-!- Topic for %.*s: %.*s",
                          (int)m.params[1].size(), m.params[1].data(), (int)m.params[2].size(),
                          m.params[2].data());
                    return;
                }
            }
            break;
        case 333: // topic setter and time
        case 366: // end of names
            return;
        case 353: // names: me type channel :nicks
            if (m.nparams >= 4) {
                if (window *w = find_window(m.params[2])) {
                    print_msg(w, style::event, act_none, "[Users] ", m.params[3]);
                    return;
                }
            }
            break;
    }

    // errors to the window the user is looking at, the rest to the status window
    string_view text = join_params(m, 1, join_buf_, sizeof(join_buf_));
    if (num >= 400 && num < 600) {
        print(current(), style::error, act_none, "%.*s", (int)text.size(), text.data());
    } else {
        print(status(), style::normal, act_none, "%.*s", (int)text.size(), text.data());
    }
}

void client::submit(const char *text) {
    if (text[0] == '/' && text[1] != '/') {
        command(text + 1);
    } else {
        say(current(), text[0] == '/' ? text + 1 : text, false);
    }
}

void client::say(window *w, const char *text, bool action) {
    if (w == status()) {
        print(w, style::error, act_none,
              "This is the status window: /join a channel or /query a nick");
        return;
    }
    if (!connected()) {
        print(w, style::error, act_none, "Not connected");
        return;
    }
    char prefix[nick_len + 8];
    if (action) {
        send("PRIVMSG %s :\x01"
             "ACTION %s\x01",
             w->name, text);
        snprintf(prefix, sizeof(prefix), " * %s ", nick_);
        print_msg(w, style::action, act_none, prefix, text);
    } else {
        send("PRIVMSG %s :%s", w->name, text);
        snprintf(prefix, sizeof(prefix), "<%s> ", nick_);
        print_msg(w, style::own, act_none, prefix, text);
    }
}

void client::command(const char *line) {
    const char *rest = line;
    const string_view cmd = take_word(&rest);
    window *w = current();

    if (command_is(cmd, "quit")) {
        if (connected()) {
            send("QUIT :%s", rest[0] ? rest : "LK");
        }
        set_flag(&quit_);
    } else if (command_is(cmd, "join") || command_is(cmd, "j")) {
        const string_view chan = take_word(&rest);
        if (chan.empty()) {
            print(w, style::error, act_none, "usage: /join #channel [key]");
            return;
        }
        const char *hash = is_channel(chan) ? "" : "#";
        char name[name_len];
        snprintf(name, sizeof(name), "%s%.*s", hash, (int)chan.size(), chan.data());
        if (nwin_ == max_windows && !find_window(name)) {
            // joining anyway would leave the channel's traffic in the status window
            print(w, style::error, act_none, "No room for another window: /close one first");
            return;
        }
        join_focus_ = true;
        if (rest[0]) {
            send("JOIN %s%.*s %s", hash, (int)chan.size(), chan.data(), rest);
        } else {
            send("JOIN %s%.*s", hash, (int)chan.size(), chan.data());
        }
    } else if (command_is(cmd, "part") || command_is(cmd, "leave")) {
        string_view chan;
        const char *save = rest;
        string_view first = take_word(&rest);
        if (is_channel(first)) {
            chan = first;
        } else {
            rest = save;
            if (w->channel) {
                chan = w->name;
            }
        }
        if (chan.empty()) {
            print(w, style::error, act_none, "usage: /part [#channel] [message]");
            return;
        }
        send("PART %.*s :%s", (int)chan.size(), chan.data(), rest[0] ? rest : "LK");
    } else if (command_is(cmd, "msg")) {
        const string_view target = take_word(&rest);
        if (target.empty() || !rest[0]) {
            print(w, style::error, act_none, "usage: /msg target text");
            return;
        }
        send("PRIVMSG %.*s :%s", (int)target.size(), target.data(), rest);
        window *tw = find_window(target);
        char prefix[nick_len + name_len + 8];
        if (tw) {
            snprintf(prefix, sizeof(prefix), "<%s> ", nick_);
            print_msg(tw, style::own, act_none, prefix, rest);
        } else {
            snprintf(prefix, sizeof(prefix), "-> *%.*s* ", (int)target.size(), target.data());
            print_msg(w, style::own, act_none, prefix, rest);
        }
    } else if (command_is(cmd, "query") || command_is(cmd, "q")) {
        const string_view nick = take_word(&rest);
        if (nick.empty() || is_channel(nick)) {
            print(w, style::error, act_none, "usage: /query nick [text]");
            return;
        }
        window *qw = open_window(nick, false, true);
        if (qw && rest[0]) {
            say(qw, rest, false);
        }
    } else if (command_is(cmd, "me")) {
        say(w, rest, true);
    } else if (command_is(cmd, "nick")) {
        const string_view nick = take_word(&rest);
        if (nick.empty()) {
            print(w, style::error, act_none, "usage: /nick newnick");
            return;
        }
        send("NICK %.*s", (int)nick.size(), nick.data());
    } else if (command_is(cmd, "topic")) {
        if (!w->channel) {
            print(w, style::error, act_none, "/topic works in a channel window");
        } else if (rest[0]) {
            send("TOPIC %s :%s", w->name, rest);
        } else {
            send("TOPIC %s", w->name);
        }
    } else if (command_is(cmd, "names")) {
        const string_view chan = take_word(&rest);
        if (!chan.empty()) {
            send("NAMES %.*s", (int)chan.size(), chan.data());
        } else if (w->channel) {
            send("NAMES %s", w->name);
        } else {
            print(w, style::error, act_none, "usage: /names [#channel]");
        }
    } else if (command_is(cmd, "win") || command_is(cmd, "window")) {
        int n = 0;
        for (const char *p = rest; *p >= '0' && *p <= '9' && n <= (int)max_windows; p++) {
            n = n * 10 + (*p - '0');
        }
        if (n < 1 || (size_t)n > nwin_) {
            print(w, style::error, act_none, "usage: /win 1..%zu", nwin_);
            return;
        }
        switch_window((size_t)n - 1);
    } else if (command_is(cmd, "close")) {
        if (cur_ == 0) {
            print(w, style::error, act_none, "The status window stays open; /quit to leave");
        } else if (w->channel && w->joined && connected()) {
            send("PART %s :LK", w->name); // the window goes when the server confirms
        } else {
            close_window(cur_);
        }
    } else if (command_is(cmd, "raw") || command_is(cmd, "quote")) {
        send("%s", rest);
    } else if (command_is(cmd, "help")) {
        static const char *const help[] = {
            "Commands:",
            "  /join #chan [key]   /part [#chan] [msg]   /close",
            "  /msg target text    /query nick [text]    /me action",
            "  /nick name          /topic [text]         /names [#chan]",
            "  /win N              /raw line             /quit [msg]",
            "  any other /command is sent to the server as is (/whois nick, /mode ...)",
            "  //text sends text starting with a /",
            "Keys:",
            "  Alt-1..9, Alt-0, Ctrl-N/P, Alt-Left/Right   switch windows",
            "  PgUp/PgDn   scroll        Ctrl-L   redraw and re-read the terminal size",
            "  Up/Down     input history, and the usual line editing keys",
        };
        for (const char *h : help) {
            print(w, style::normal, act_none, "%s", h);
        }
    } else {
        // send it as is: /whois nick, /mode #chan +i, /list ...
        char upper[32];
        size_t n = cmd.size() < sizeof(upper) - 1 ? cmd.size() : sizeof(upper) - 1;
        for (size_t i = 0; i < n; i++) {
            char c = cmd[i];
            upper[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
        }
        upper[n] = 0;
        if (rest[0]) {
            send("%s %s", upper, rest);
        } else {
            send("%s", upper);
        }
    }
}

} // namespace irc
