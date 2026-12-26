// Copyright (c) 2008-2009 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT
#pragma once

#include <kernel/spinlock.h>
#include <lk/compiler.h>
#include <lk/list.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

// This file defines the timer API for the LK kernel.
// Timers are used to schedule callbacks to occur at a specific time in the future.

// Rules for Timers:
// - Timer callbacks occur from interrupt context, with no timer lock held.
// - Timers may be programmed or canceled from interrupt or thread context.
// - Timers may be canceled or reprogrammed from within their callback.
// - Setting and canceling one timer must not happen concurrently, except from its own callback.
// - The timer code still touches a timer after its callback returns, even a oneshot that fired,
//   so call timer_cancel() before freeing or reusing a timer's storage, and never free it
//   from its own callback.
// - timer_cancel() spins until a callback in flight on another cpu returns, so its caller must
//   not hold a lock the callback takes. A callback that needs such a lock takes it with
//   timer_trylock_or_cancel() instead (see wait_queue_timeout_handler()).
//

__BEGIN_CDECLS

struct timer;
typedef enum handler_return (*timer_callback)(struct timer *, lk_time_t now, void *arg);

#define TIMER_MAGIC (0x74696D72)  //'timr'

typedef struct timer {
    uint32_t magic;
    struct list_node node;

    // Deadline and period in microseconds (current_time_hires() timebase).
    lk_bigtime_t scheduled_time;
    lk_bigtime_t periodic_time;

    timer_callback callback;
    void *arg;

    // Read outside the timer lock, so accessed only through the TIMER_SYNC_* macros in
    // kernel/timer.c.
    // cpu running the callback, or TIMER_NO_CPU
    _Atomic(int) active_cpu;
    // set by timer_cancel() from outside the callback, cleared by timer_set_*(). While set,
    // the callback cannot re-arm the timer. An int because 1 byte atomics are not portable
    // (docs/atomics.md).
    _Atomic(int) cancel;
} timer_t;

#define TIMER_NO_CPU (-1)

// Initializes a timer to the default state. Can statically initialize a timer
// with the TIMER_INITIAL_VALUE macro or dynamically initialize it with timer_initialize().
#define TIMER_INITIAL_VALUE(t) \
{ \
    .magic = TIMER_MAGIC, \
    .node = LIST_INITIAL_CLEARED_VALUE, \
    .scheduled_time = 0, \
    .periodic_time = 0, \
    .callback = NULL, \
    .arg = NULL, \
    .active_cpu = TIMER_NO_CPU, \
    .cancel = false, \
}

void timer_initialize(timer_t *);

// Sets a timer to fire once after a delay.
void timer_set_oneshot(timer_t *, lk_time_t delay, timer_callback, void *arg);

// Sets a timer to fire periodically at the specified interval.
void timer_set_periodic(timer_t *, lk_time_t period, timer_callback, void *arg);

// Cancels a timer, removing it from the timer queue and preventing it from firing.
// If the callback is running on another cpu, waits for it to return, so the timer and
// whatever its callback uses may be freed once this returns. Called from the timer's own
// callback it does not wait.
// May be called from interrupt or thread context.
// The callback will not be called again after this.
// Returns true if the timer was dequeued before it fired.
bool timer_cancel(timer_t *);

// For use only inside the timer's own callback: spins on spin_trylock(lock) until it succeeds
// (returns true, lock held) or timer_cancel() has been called on the timer (returns false).
// Lets a callback take a lock that a concurrent canceler may be holding while it waits.
bool timer_trylock_or_cancel(timer_t *, spin_lock_t *lock);

__END_CDECLS
