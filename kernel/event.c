/*
 * Copyright (c) 2008-2014 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/**
 * @file
 * @brief  Event wait and signal functions for threads.
 * @defgroup event Events
 *
 * An event is a subclass of a wait queue.
 *
 * Threads wait for events, with optional timeouts.
 *
 * Events are "signaled", releasing waiting threads to continue.
 * Signals may be one-shot signals (EVENT_FLAG_AUTOUNSIGNAL), in which
 * case one signal releases only one thread, at which point it is
 * automatically cleared. Otherwise, signals release all waiting threads
 * to continue immediately until the signal is manually cleared with
 * event_unsignal().
 *
 * @{
 */

#include <assert.h>
#include <kernel/event.h>
#include <kernel/thread.h>
#include <lk/debug.h>
#include <lk/err.h>

/**
 * @brief  Initialize an event object
 *
 * @param e        Event object to initialize
 * @param initial  Initial value for "signaled" state
 * @param flags    0 or EVENT_FLAG_AUTOUNSIGNAL
 */
void event_init(event_t *e, bool initial, uint flags) {
    *e = (event_t)EVENT_INITIAL_VALUE(*e, initial, flags);
}

/**
 * @brief  Destroy an event object.
 *
 * Event's resources are freed and it may no longer be
 * used until event_init() is called again.  Any threads
 * still waiting on the event will be resumed.
 *
 * @param e        Event object to initialize
 */
void event_destroy(event_t *e) {
    DEBUG_ASSERT(e->magic == EVENT_MAGIC);

    THREAD_LOCK(state);

    e->magic = 0;
    atomic_store_explicit(&e->signaled, 0, memory_order_relaxed);
    e->flags = 0;
    wait_queue_destroy(&e->wait, true);

    THREAD_UNLOCK(state);
}

/**
 * @brief  Wait for event to be signaled
 *
 * If the event has already been signaled, this function
 * returns immediately.  Otherwise, the current thread
 * goes to sleep until the event object is signaled,
 * the timeout is reached, or the event object is destroyed
 * by another thread.
 *
 * @param e        Event object
 * @param timeout  Timeout value, in ms
 *
 * @return  0 on success, ERR_TIMED_OUT on timeout,
 *         other values on other errors.
 */
status_t event_wait_timeout(event_t *e, lk_time_t timeout) {
    return event_wait_etc(e, timeout, 0);
}

/**
 * @brief  Wait for event to be signaled, with flags
 *
 * As event_wait_timeout(), with WAIT_QUEUE_* flags for the wait: under
 * WAIT_QUEUE_INTERRUPTIBLE a kill signal ends it with ERR_INTERRUPTED. An
 * event that is already signaled is taken whatever the flags.
 *
 * @param e        Event object
 * @param timeout  Timeout value, in ms
 * @param flags    WAIT_QUEUE_* flags
 */
status_t event_wait_etc(event_t *e, lk_time_t timeout, uint flags) {
    status_t ret = NO_ERROR;

    DEBUG_ASSERT(e->magic == EVENT_MAGIC);

    THREAD_LOCK(state);

    if (atomic_load_explicit(&e->signaled, memory_order_acquire)) {
        /* signaled, we're going to fall through */
        if (e->flags & EVENT_FLAG_AUTOUNSIGNAL) {
            /* autounsignal flag lets one thread fall through before unsignaling */
            atomic_store_explicit(&e->signaled, 0, memory_order_relaxed);
        }
    } else {
        /* unsignaled, block here */
        ret = wait_queue_block_etc(&e->wait, timeout, flags);
    }

    THREAD_UNLOCK(state);

    return ret;
}

/**
 * @brief  Signal an event
 *
 * Signals an event.  If EVENT_FLAG_AUTOUNSIGNAL is set in the event
 * object's flags, only one waiting thread is allowed to proceed.  Otherwise,
 * all waiting threads are allowed to proceed until such time as
 * event_unsignal() is called.
 *
 * @param e           Event object
 * @param reschedule  If true, waiting thread(s) are executed immediately,
 *                    and the current thread resumes only after the
 *                    waiting threads have been satisfied. If false,
 *                    waiting threads are placed at the end of the run
 *                    queue.
 *
 * @return  Returns the number of threads woken up. Zero if no threads
 *          were waiting or the event was already signaled. Negative values
 *          indicate errors (though none currently possible).
 */
int event_signal(event_t *e, bool reschedule) {
    int ret = 0;
    DEBUG_ASSERT(e->magic == EVENT_MAGIC);

    THREAD_LOCK(state);

    if (!atomic_load_explicit(&e->signaled, memory_order_relaxed)) {
        if (e->flags & EVENT_FLAG_AUTOUNSIGNAL) {
            /* try to release one thread and leave unsignaled if successful */
            ret = wait_queue_wake_one(&e->wait, reschedule, NO_ERROR);
            if (ret <= 0) {
                /*
                 * if we didn't actually find a thread to wake up, go to
                 * signaled state and let the next call to event_wait
                 * unsignal the event.
                 */
                atomic_store_explicit(&e->signaled, 1, memory_order_release);
            }
        } else {
            /* release all threads and remain signaled */
            atomic_store_explicit(&e->signaled, 1, memory_order_release);
            ret = wait_queue_wake_all(&e->wait, reschedule, NO_ERROR);
        }
    }

    THREAD_UNLOCK(state);

    return ret;
}

/**
 * @brief  Clear the "signaled" property of an event
 *
 * Used mainly for event objects without the EVENT_FLAG_AUTOUNSIGNAL
 * flag.  Once this function is called, threads that call event_wait()
 * functions will once again need to wait until the event object
 * is signaled.
 *
 * Clear the event first and then look for work. A signaler that adds work and
 * finds the event still signaled does nothing more, so its work must be visible
 * to a look that follows the clear. The thread lock provides that: both sides
 * take it, so either the signaler sees the event cleared, or the caller sees
 * everything the signaler wrote before event_signal().
 *
 * May be called from interrupt context.
 *
 * @param e  Event object
 *
 * @return  Returns NO_ERROR on success.
 */
status_t event_unsignal(event_t *e) {
    DEBUG_ASSERT(e->magic == EVENT_MAGIC);

    THREAD_LOCK(state);

    atomic_store_explicit(&e->signaled, 0, memory_order_relaxed);

    THREAD_UNLOCK(state);

    return NO_ERROR;
}

