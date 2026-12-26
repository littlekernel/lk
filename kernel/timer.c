/*
 * Copyright (c) 2008-2014 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/**
 * @file
 * @brief  Kernel timer subsystem
 * @defgroup timer Timers
 *
 * The timer subsystem allows functions to be scheduled for later
 * execution.  Each timer object is used to cause one function to
 * be executed at a later time.
 *
 * Timer callback functions are called in interrupt context.
 *
 * While a callback runs, timer->active_cpu names its cpu. timer_cancel() waits
 * for it to go back to TIMER_NO_CPU, which timer_tick() stores after its last
 * access to the timer, so a canceled timer may be freed as soon as
 * timer_cancel() returns. A timer that fired is touched after its callback
 * too, so it also needs a timer_cancel() before its storage is reused.
 *
 * @{
 */
#include <kernel/timer.h>

#include <assert.h>
#include <kernel/debug.h>
#include <kernel/init.h>
#include <kernel/spinlock.h>
#include <kernel/thread.h>
#include <lk/debug.h>
#include <lk/list.h>
#include <lk/trace.h>
#include <platform.h>
#include <platform/time.h>
#include <platform/timer.h>

#define LOCAL_TRACE 0

spin_lock_t timer_lock;

struct timer_state {
    struct list_node timer_queue;
} __CPU_ALIGN;

static struct timer_state timers[SMP_MAX_CPUS];

/*
 * active_cpu and cancel are read outside timer_lock, so they follow one rule
 * (Zircon's TimerSyncVar): written only under the lock, with release; read under
 * it relaxed, the lock ordering it; read outside it with acquire, pairing with
 * the write so the reader also sees everything done before it.
 */
#define TIMER_SYNC_STORE(field, val)                                      \
    do {                                                                  \
        DEBUG_ASSERT(spin_lock_held(&timer_lock));                        \
        atomic_store_explicit(&(field), (val), memory_order_release);     \
    } while (0)

#define TIMER_SYNC_LOAD_LOCKED(field)                                     \
    ({                                                                    \
        DEBUG_ASSERT(spin_lock_held(&timer_lock));                        \
        atomic_load_explicit(&(field), memory_order_relaxed);             \
    })

#define TIMER_SYNC_LOAD_UNLOCKED(field) atomic_load_explicit(&(field), memory_order_acquire)

static enum handler_return timer_tick(void *arg, lk_time_t now);

#if PLATFORM_HAS_DYNAMIC_TIMER
/* Round a microsecond delay up to milliseconds so the hardware oneshot never
 * intentionally fires early or disarms/storms with a 0 interval for a future timer. */
static lk_time_t us_to_ms_ceil(lk_bigtime_t us) {
    if (us == 0) {
        return 0;
    }
    const lk_bigtime_t ms = (us - 1) / 1000ULL + 1;
    if (ms > UINT32_MAX) {
        return UINT32_MAX;
    }
    return (lk_time_t)ms;
}
#endif

/**
 * @brief  Initialize a timer object
 */
void timer_initialize(timer_t *timer) {
    *timer = (timer_t)TIMER_INITIAL_VALUE(*timer);
}

static void insert_timer_in_queue(uint cpu, timer_t *timer) {
    timer_t *entry;

    DEBUG_ASSERT(arch_ints_disabled());

    LTRACEF("timer %p, cpu %u, scheduled %llu, periodic %llu\n", timer, cpu, timer->scheduled_time, timer->periodic_time);

    list_for_every_entry(&timers[cpu].timer_queue, entry, timer_t, node) {
        if (entry->scheduled_time > timer->scheduled_time) {
            list_add_before(&entry->node, &timer->node);
            return;
        }
    }

    /* walked off the end of the list */
    list_add_tail(&timers[cpu].timer_queue, &timer->node);
}

static void timer_set(timer_t *timer, lk_time_t delay, lk_time_t period, timer_callback callback, void *arg) {
    LTRACEF("timer %p, delay %u, period %u, callback %p, arg %p\n", timer, delay, period, callback, arg);

    DEBUG_ASSERT(timer->magic == TIMER_MAGIC);
    DEBUG_ASSERT(callback);

    arch_interrupt_saved_state_t state = spin_lock_irqsave(&timer_lock);

    if (list_in_list(&timer->node)) {
        panic("timer %p already in list\n", timer);
    }

    uint cpu = arch_curr_cpu_num();

    /* re-armed from its own callback while another cpu waits in timer_cancel(): stay canceled */
    if (TIMER_SYNC_LOAD_LOCKED(timer->active_cpu) == (int)cpu &&
        TIMER_SYNC_LOAD_LOCKED(timer->cancel)) {
        spin_unlock_irqrestore(&timer_lock, state);
        return;
    }

    const lk_bigtime_t now = current_time_hires();
    timer->scheduled_time = now + (lk_bigtime_t)delay * 1000ULL;
    timer->periodic_time = (lk_bigtime_t)period * 1000ULL;
    timer->callback = callback;
    timer->arg = arg;
    TIMER_SYNC_STORE(timer->cancel, false);

    LTRACEF("scheduled time %llu\n", timer->scheduled_time);

    insert_timer_in_queue(cpu, timer);

#if PLATFORM_HAS_DYNAMIC_TIMER
    if (list_peek_head_type(&timers[cpu].timer_queue, timer_t, node) == timer) {
        /* we just modified the head of the timer queue */
        LTRACEF("setting new timer for %u msecs\n", delay);
        platform_set_oneshot_timer(timer_tick, NULL, delay);
    }
#endif

    spin_unlock_irqrestore(&timer_lock, state);
}

/**
 * @brief  Set up a timer that executes once
 *
 * This function specifies a callback function to be called after a specified
 * delay.  The function will be called one time.
 *
 * @param  timer The timer to use
 * @param  delay The delay, in ms, before the timer is executed
 * @param  callback  The function to call when the timer expires
 * @param  arg  The argument to pass to the callback
 *
 * The timer function is declared as:
 *   enum handler_return callback(struct timer *, lk_time_t now, void *arg) { ... }
 */
void timer_set_oneshot(timer_t *timer, lk_time_t delay, timer_callback callback, void *arg) {
    if (delay == 0)
        delay = 1;
    timer_set(timer, delay, 0, callback, arg);
}

/**
 * @brief  Set up a timer that executes repeatedly
 *
 * This function specifies a callback function to be called after a specified
 * delay.  The function will be called repeatedly.
 *
 * @param  timer The timer to use
 * @param  period The delay, in ms, between timer executions (first execution occurs one period after timer set)
 * @param  callback  The function to call when the timer expires
 * @param  arg  The argument to pass to the callback
 *
 * The timer function is declared as:
 *   enum handler_return callback(struct timer *, lk_time_t now, void *arg) { ... }
 */
void timer_set_periodic(timer_t *timer, lk_time_t period, timer_callback callback, void *arg) {
    if (period == 0)
        period = 1;
    timer_set(timer, period, period, callback, arg);
}

/**
 * @brief  Cancel a pending timer
 *
 * If the callback is running on another cpu, spin until it returns. The caller
 * must not hold a lock the callback takes, unless the callback takes it with
 * timer_trylock_or_cancel().
 *
 * @return true if the timer was dequeued before it fired
 */
bool timer_cancel(timer_t *timer) {
    DEBUG_ASSERT(timer->magic == TIMER_MAGIC);

    arch_interrupt_saved_state_t state = spin_lock_irqsave(&timer_lock);

    uint cpu = arch_curr_cpu_num();

#if PLATFORM_HAS_DYNAMIC_TIMER
    timer_t *oldhead = list_peek_head_type(&timers[cpu].timer_queue, timer_t, node);
#endif

    /* callbacks run with interrupts off, so active here means we are inside it */
    const bool in_own_callback =
        TIMER_SYNC_LOAD_LOCKED(timer->active_cpu) == (int)cpu;

    /* seen by a callback in flight elsewhere, in timer_trylock_or_cancel() or timer_set().
     * Not set from the callback itself, which may cancel and then re-arm its timer. */
    if (!in_own_callback)
        TIMER_SYNC_STORE(timer->cancel, true);

    const bool dequeued = list_in_list(&timer->node);
    if (dequeued)
        list_delete(&timer->node);

    /* to keep it from being reinserted into the queue if called from
     * periodic timer callback.
     */
    timer->periodic_time = 0;
    timer->callback = NULL;
    timer->arg = NULL;

#if PLATFORM_HAS_DYNAMIC_TIMER
    /* see if we've just modified the head of the timer queue */
    timer_t *newhead = list_peek_head_type(&timers[cpu].timer_queue, timer_t, node);
    if (newhead == NULL) {
        LTRACEF("clearing old hw timer, nothing in the queue\n");
        platform_stop_timer();
    } else if (newhead != oldhead) {
        lk_time_t delay;
        const lk_bigtime_t now = current_time_hires();

        if (newhead->scheduled_time <= now)
            delay = 0;
        else
            delay = us_to_ms_ceil(newhead->scheduled_time - now);

        LTRACEF("setting new timer to %u\n", (uint) delay);
        platform_set_oneshot_timer(timer_tick, NULL, delay);
    }
#endif

    spin_unlock_irqrestore(&timer_lock, state);

    // Wait for any in-flight callback on another CPU to complete before returning.
    if (!in_own_callback) {
        while (TIMER_SYNC_LOAD_UNLOCKED(timer->active_cpu) != TIMER_NO_CPU) {
            arch_spinloop_pause();
        }
    }

    return dequeued;
}

/**
 * @brief  Take a lock from inside a timer callback unless the timer is canceled
 *
 * For a callback that needs a lock its canceler may hold while waiting in
 * timer_cancel(). Must be called from the timer's own callback.
 *
 * @return true with the lock held, or false once timer_cancel() has been called
 */
bool timer_trylock_or_cancel(timer_t *timer, spin_lock_t *lock) {
    DEBUG_ASSERT(timer->magic == TIMER_MAGIC);
    DEBUG_ASSERT(arch_ints_disabled());
    DEBUG_ASSERT(TIMER_SYNC_LOAD_UNLOCKED(timer->active_cpu) == (int)arch_curr_cpu_num());

    while (spin_trylock(lock) != 0) {
        if (TIMER_SYNC_LOAD_UNLOCKED(timer->cancel))
            return false;
        arch_spinloop_pause();
    }
    return true;
}

/* called at interrupt time to process any pending timers */
static enum handler_return timer_tick(void *arg, lk_time_t now) {
    timer_t *timer;
    enum handler_return ret = INT_NO_RESCHEDULE;

    DEBUG_ASSERT(arch_ints_disabled());

    THREAD_STATS_INC(timer_ints);
//  KEVLOG_TIMER_TICK(); // enable only if necessary

    uint cpu = arch_curr_cpu_num();
    const lk_bigtime_t now_us = current_time_hires();

    LTRACEF("cpu %u now %u (%llu us), sp %p\n", cpu, now, now_us, __GET_FRAME());

    spin_lock(&timer_lock);

    for (;;) {
        /* see if there's an event to process */
        timer = list_peek_head_type(&timers[cpu].timer_queue, timer_t, node);
        if (likely(timer == 0))
            break;
        LTRACEF("next item on timer queue %p at %llu now %llu (%p, arg %p)\n",
                timer, timer->scheduled_time, now_us, timer->callback, timer->arg);
        if (likely(now_us < timer->scheduled_time))
            break;

        /* process it */
        LTRACEF("timer %p\n", timer);
        DEBUG_ASSERT(timer && timer->magic == TIMER_MAGIC);
        list_delete(&timer->node);

        /* read under the lock: a cancel from another cpu clears them */
        const timer_callback callback = timer->callback;
        void *const callback_arg = timer->arg;
        const bool periodic = timer->periodic_time > 0;
        DEBUG_ASSERT(callback);

        /* a canceler now waits for this to go back to TIMER_NO_CPU */
        TIMER_SYNC_STORE(timer->active_cpu, (int)cpu);

        /* we pulled it off the list, release the list lock to handle it */
        spin_unlock(&timer_lock);

        LTRACEF("dequeued timer %p, scheduled %llu periodic %llu\n", timer, timer->scheduled_time, timer->periodic_time);

        THREAD_STATS_INC(timers);

        LTRACEF("timer %p firing callback %p, arg %p\n", timer, callback, callback_arg);
        KEVLOG_TIMER_CALL(callback, callback_arg);
        if (callback(timer, now, callback_arg) == INT_RESCHEDULE)
            ret = INT_RESCHEDULE;

        /* it may have been requeued or periodic, grab the lock so we can safely inspect it */
        spin_lock(&timer_lock);

        /* if it was a periodic timer and it hasn't been requeued
         * by the callback put it back in the list
         */
        if (periodic && !list_in_list(&timer->node) && timer->periodic_time > 0) {
            LTRACEF("periodic timer, period %llu\n", timer->periodic_time);
            timer->scheduled_time += timer->periodic_time;
            if (unlikely(timer->scheduled_time < now_us)) {
                timer->scheduled_time = now_us + timer->periodic_time;
            }
            insert_timer_in_queue(cpu, timer);
        }

        /* last access to the timer: a canceler may free it once it sees this */
        TIMER_SYNC_STORE(timer->active_cpu, TIMER_NO_CPU);
    }

#if PLATFORM_HAS_DYNAMIC_TIMER
    /* reset the timer to the next event */
    timer = list_peek_head_type(&timers[cpu].timer_queue, timer_t, node);
    if (timer) {
        /* has to be the case or it would have fired already */
        DEBUG_ASSERT(timer->scheduled_time > now_us);

        const lk_time_t delay = us_to_ms_ceil(timer->scheduled_time - now_us);

        LTRACEF("setting new timer for %u msecs for event %p\n", (uint)delay, timer);
        platform_set_oneshot_timer(timer_tick, NULL, delay);
    }

    /* we're done manipulating the timer queue */
    spin_unlock(&timer_lock);
#else
    /* release the timer lock before calling the tick handler */
    spin_unlock(&timer_lock);

    /* let the scheduler have a shot to do quantum expiration, etc */
    /* in case of dynamic timer, the scheduler will set up a periodic timer */
    if (thread_timer_tick(NULL, now, NULL) == INT_RESCHEDULE)
        ret = INT_RESCHEDULE;
#endif

    return ret;
}

void timer_init(void) {
    timer_lock = SPIN_LOCK_INITIAL_VALUE;
    for (uint i = 0; i < SMP_MAX_CPUS; i++) {
        list_initialize(&timers[i].timer_queue);
    }
#if !PLATFORM_HAS_DYNAMIC_TIMER
    /* register for a periodic timer tick */
    platform_set_periodic_timer(timer_tick, NULL, 10); /* 10ms */
#endif
}
