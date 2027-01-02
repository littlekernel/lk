/*
 * Copyright (c) 2008-2010, 2015 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/**
 * @file
 * @brief  Manage graphics console
 *
 * This file contains functions to provide stdout to the graphics console.
 *
 * With GFXCONSOLE_DEFERRED=1 in GLOBAL_DEFINES the drawing is done by a thread, instead of by
 * whoever prints, with interrupts disabled. For slow framebuffers.
 *
 * @ingroup graphics
 */

#include <assert.h>
#include <dev/display.h>
#include <lib/font.h>
#include <lib/gfx.h>
#include <lib/gfxconsole.h>
#include <lib/io.h>
#include <lk/debug.h>
#include <lk/init.h>
#include <stdlib.h>

#if GFXCONSOLE_DEFERRED
#include <kernel/event.h>
#include <kernel/spinlock.h>
#include <kernel/thread.h>
#include <kernel/timer.h>
#include <lk/console_cmd.h>
#endif

/** @addtogroup graphics
 * @{
 */

/**
 * @brief  Represent state of graphics console
 */
static struct {
    gfx_surface *surface;
    uint rows, columns;
    uint extray; // extra pixels left over if the rows doesn't fit precisely

    uint x, y;

    uint32_t front_color;
    uint32_t back_color;

    // rows drawn on since the last flush, in pixels, inclusive
    bool dirty;
    uint dirty_start, dirty_end;
} gfxconsole;

static void gfxconsole_mark_dirty(uint start, uint end) {
    if (!gfxconsole.dirty) {
        gfxconsole.dirty = true;
        gfxconsole.dirty_start = start;
        gfxconsole.dirty_end = end;
        return;
    }
    if (start < gfxconsole.dirty_start) {
        gfxconsole.dirty_start = start;
    }
    if (end > gfxconsole.dirty_end) {
        gfxconsole.dirty_end = end;
    }
}

static void gfxconsole_draw_char(char c) {
    font_draw_char(gfxconsole.surface, c, gfxconsole.x * FONT_X, gfxconsole.y * FONT_Y,
                   gfxconsole.front_color);
    gfxconsole_mark_dirty(gfxconsole.y * FONT_Y, gfxconsole.y * FONT_Y + FONT_Y - 1);
    gfxconsole.x++;
}

// Scroll up by a number of text rows, at least one. Most of the cost is moving the rest of the
// screen, no matter how far.
static void gfxconsole_scroll(uint lines) {
    gfx_surface *surface = gfxconsole.surface;
    const uint text_height = gfxconsole.rows * FONT_Y;

    lines = MIN(lines, gfxconsole.rows);
    const uint height = lines * FONT_Y;
    if (height < text_height) {
        gfx_copyrect(surface, 0, height, surface->width, text_height - height, 0, 0);
    }
    gfx_fillrect(surface, 0, text_height - height, surface->width, height, gfxconsole.back_color);
    gfxconsole.y -= lines;
    gfxconsole_mark_dirty(0, surface->height - 1);
}

// lines is how many more are known to follow
static void gfxconsole_putc(char c, uint lines) {
    static enum { NORMAL,
                  ESCAPE } state = NORMAL;
    static uint32_t p_num = 0;

    switch (state) {
        case NORMAL: {
            if (c == '\n' || c == '\r') {
                gfxconsole.x = 0;
                gfxconsole.y++;
            } else if (c == '\b') {
                if (gfxconsole.x > 0) {
                    gfxconsole.x--;
                }

                gfx_fillrect(gfxconsole.surface, gfxconsole.x * FONT_X, gfxconsole.y * FONT_Y,
                             FONT_X, FONT_Y, gfxconsole.back_color);
                gfxconsole_mark_dirty(gfxconsole.y * FONT_Y, gfxconsole.y * FONT_Y + FONT_Y - 1);
            } else if (c == 0x1b) {
                p_num = 0;
                state = ESCAPE;
            } else {
                gfxconsole_draw_char(c);
            }
            break;
        }

        case ESCAPE: {
            if (c >= '0' && c <= '9') {
                p_num = (p_num * 10) + (c - '0');
            } else if (c == 'D') {
                if (p_num <= gfxconsole.x) {
                    gfxconsole.x -= p_num;
                }
                state = NORMAL;
            } else if (c == '[') {
                // eat this character
            } else {
                gfxconsole_draw_char(c);
                state = NORMAL;
            }
            break;
        }
    }

    if (gfxconsole.x >= gfxconsole.columns) {
        gfxconsole.x = 0;
        gfxconsole.y++;
    }
    if (gfxconsole.y >= gfxconsole.rows) {
        gfxconsole_scroll(1 + lines);
    }
}

// Draw a string, with one flush at the end of it.
static void gfxconsole_draw(const char *str, size_t len) {
    uint lines = 0;
    for (size_t i = 0; i < len; i++) {
        if (str[i] == '\n') lines++;
    }

    for (size_t i = 0; i < len; i++) {
        if (str[i] == '\n') lines--;
        gfxconsole_putc(str[i], lines);
    }

    if (gfxconsole.dirty) {
        gfx_flush_rows(gfxconsole.surface, gfxconsole.dirty_start, gfxconsole.dirty_end);
        gfxconsole.dirty = false;
    }
}

#if GFXCONSOLE_DEFERRED

// Printing runs with interrupts disabled, which is no place to move a whole screen around in slow
// memory. So it only leaves the text here for a thread to draw. If that does not keep up, the
// oldest text is lost.
//
// Whoever prints may hold the thread lock, like the threads command does, and cannot signal an
// event then. Setting a timer that does is fine, and lets some more text come in.

#define PENDING_SIZE 2048
#define DRAW_DELAY_MS 10

static struct {
    char buf[PENDING_SIZE];
    size_t head, count; // the next one out, and how many there are
    spin_lock_t lock;
    event_t event;
    timer_t timer;
    bool timer_armed; // under the lock
} pending = {
    .lock = SPIN_LOCK_INITIAL_VALUE,
    .timer = TIMER_INITIAL_VALUE(pending.timer),
    .event = EVENT_INITIAL_VALUE(pending.event, false, EVENT_FLAG_AUTOUNSIGNAL),
};

static size_t pending_get(char *buf, size_t len) {
    arch_interrupt_saved_state_t state = spin_lock_irqsave(&pending.lock);
    len = MIN(len, pending.count);
    for (size_t i = 0; i < len; i++) {
        buf[i] = pending.buf[pending.head];
        pending.head = (pending.head + 1) % PENDING_SIZE;
    }
    pending.count -= len;
    spin_unlock_irqrestore(&pending.lock, state);
    return len;
}

// Returns whether the timer is the caller's to set.
static bool pending_put(const char *str, size_t len) {
    arch_interrupt_saved_state_t state = spin_lock_irqsave(&pending.lock);
    for (size_t i = 0; i < len; i++) {
        pending.buf[(pending.head + pending.count) % PENDING_SIZE] = str[i];
        if (pending.count < PENDING_SIZE) {
            pending.count++;
        } else {
            pending.head = (pending.head + 1) % PENDING_SIZE;
        }
    }
    const bool arm = !pending.timer_armed;
    pending.timer_armed = true;
    spin_unlock_irqrestore(&pending.lock, state);
    return arm;
}

static enum handler_return draw_timer(timer_t *t, lk_time_t now, void *arg) {
    spin_lock(&pending.lock);
    pending.timer_armed = false;
    spin_unlock(&pending.lock);
    event_signal(&pending.event, false);
    return INT_RESCHEDULE;
}

static void draw_pending(void) {
    char buf[128];
    size_t len;
    while ((len = pending_get(buf, sizeof(buf))) > 0) {
        gfxconsole_draw(buf, len);
    }
}

static int gfxconsole_thread(void *arg) {
    for (;;) {
        event_wait(&pending.event);
        draw_pending();
    }
    return 0;
}

static void gfxconsole_print_callback(print_callback_t *cb, const char *str, size_t len) {
    const bool arm = pending_put(str, len);
    // There are no threads after a panic. The first print of the panic shell also gets out what was
    // printed on the way there.
    if (console_in_panic_shell()) {
        draw_pending();
        return;
    }
    if (arm) timer_set_oneshot(&pending.timer, DRAW_DELAY_MS, &draw_timer, NULL);
}

static bool gfxconsole_start_thread(void) {
    thread_t *t = thread_create("gfxconsole", &gfxconsole_thread, NULL, DEFAULT_PRIORITY,
                                DEFAULT_STACK_SIZE);
    if (!t) return false;
    thread_detach_and_resume(t);
    return true;
}

#else

static void gfxconsole_print_callback(print_callback_t *cb, const char *str, size_t len) {
    gfxconsole_draw(str, len);
}

static bool gfxconsole_start_thread(void) { return true; }

#endif

static print_callback_t cb = {
    .entry = {0},
    .print = gfxconsole_print_callback,
    .context = NULL};

/**
 * @brief  Initialize graphics console on given drawing surface.
 *
 * The graphics console subsystem is initialized, and registered as
 * an output device for debug output.
 */
void gfxconsole_start(gfx_surface *surface) {
    DEBUG_ASSERT(gfxconsole.surface == NULL);

    // set up the surface
    gfxconsole.surface = surface;

    // calculate how many rows/columns we have
    gfxconsole.rows = surface->height / FONT_Y;
    gfxconsole.columns = surface->width / FONT_X;
    gfxconsole.extray = surface->height - (gfxconsole.rows * FONT_Y);

    dprintf(SPEW, "gfxconsole: rows %d, columns %d, extray %d\n", gfxconsole.rows, gfxconsole.columns, gfxconsole.extray);

    // start in the upper left
    gfxconsole.x = 0;
    gfxconsole.y = 0;

    // colors are white and black for now
    gfxconsole.front_color = 0xffffffff;
    gfxconsole.back_color = 0;

    // register for debug callbacks
    if (gfxconsole_start_thread()) {
        register_print_callback(&cb);
    }
}

/**
 * @brief  Initialize graphics console on default display
 */
void gfxconsole_start_on_display(void) {
    static bool started = false;

    if (started) {
        return;
    }

    /* pop up the console */
    struct display_framebuffer fb;
    if (display_get_framebuffer(&fb) < 0) {
        return;
    }

    gfx_surface *s = gfx_create_surface_from_display(&fb);
    if (!s) {
        return;
    }
    gfxconsole_start(s);
    started = true;
}

static void gfxconsole_init_hook(uint level) {
    gfxconsole_start_on_display();
}

LK_INIT_HOOK(gfxconsole, &gfxconsole_init_hook, LK_INIT_LEVEL_PLATFORM);
