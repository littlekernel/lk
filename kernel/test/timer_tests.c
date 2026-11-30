/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/* Cross cpu tests for kernel/timer.c. They need a second cpu and skip without one. */

#include <arch/ops.h>
#include <kernel/mp.h>
#include <kernel/spinlock.h>
#include <kernel/thread.h>
#include <kernel/timer.h>
#include <lib/unittest.h>
#include <lk/err.h>
#include <platform.h>
#include <platform/time.h>

#if WITH_SMP
// A callback held in flight on one cpu while another cpu cancels it.
struct inflight_timer {
    timer_t timer;
    timer_t release_timer;
    spin_lock_t lock;
    int started;
    int release;
    int finished;
    int lock_result; // 0 not tried, 1 took lock, 2 backed off on cancel
};

static bool inflight_wait_flag(const int *flag, lk_bigtime_t limit_us) {
    const lk_bigtime_t start = current_time_hires();
    while (!__atomic_load_n(flag, __ATOMIC_ACQUIRE)) {
        if (current_time_hires() - start > limit_us)
            return false;
        arch_spinloop_pause();
    }
    return true;
}

// Spins until released (bounded, so a broken cancel cannot wedge the cpu), then
// tries to re-arm itself, which a pending cancel must refuse.
static enum handler_return inflight_spin_cb(timer_t *t, lk_time_t now, void *arg) {
    struct inflight_timer *s = arg;
    __atomic_store_n(&s->started, 1, __ATOMIC_RELEASE);
    inflight_wait_flag(&s->release, 500 * 1000);
    timer_set_oneshot(t, 1000, inflight_spin_cb, s);
    __atomic_store_n(&s->finished, 1, __ATOMIC_RELEASE);
    return INT_NO_RESCHEDULE;
}

static enum handler_return inflight_release_cb(timer_t *t, lk_time_t now, void *arg) {
    struct inflight_timer *s = arg;
    __atomic_store_n(&s->release, 1, __ATOMIC_RELEASE);
    return INT_NO_RESCHEDULE;
}

static enum handler_return inflight_trylock_cb(timer_t *t, lk_time_t now, void *arg) {
    struct inflight_timer *s = arg;
    __atomic_store_n(&s->started, 1, __ATOMIC_RELEASE);
    const bool got = timer_trylock_or_cancel(t, &s->lock);
    if (got)
        spin_unlock(&s->lock);
    __atomic_store_n(&s->lock_result, got ? 1 : 2, __ATOMIC_RELEASE);
    __atomic_store_n(&s->finished, 1, __ATOMIC_RELEASE);
    return INT_NO_RESCHEDULE;
}

// Queue s->timer on fire_cpu, then come back to home.
static bool inflight_arm(struct inflight_timer *s, uint fire_cpu, uint home, lk_time_t delay,
                         timer_callback cb) {
    thread_t *self = get_current_thread();
    thread_set_pinned_cpu(self, fire_cpu);
    if (arch_curr_cpu_num() != fire_cpu)
        return false;
    timer_set_oneshot(&s->timer, delay, cb, s);
    thread_set_pinned_cpu(self, home);
    return arch_curr_cpu_num() == home;
}
#endif

// timer_cancel() from another cpu waits for a callback already in flight, and
// the callback cannot re-arm the timer meanwhile.
static bool test_timer_cancel_waits_for_callback(void) {
    BEGIN_TEST;

#if WITH_SMP
    thread_t *self = get_current_thread();
    const int old_pin = thread_pinned_cpu(self);
    const uint home = arch_curr_cpu_num();
    const mp_cpu_mask_t others = mp_get_active_mask() & ~(1U << home);
    if (!others) {
        unittest_printf("only one CPU is active; skipping\n");
        END_TEST;
    }
    const uint fire_cpu = __builtin_ctz(others);

    struct inflight_timer s = {};
    timer_initialize(&s.timer);
    timer_initialize(&s.release_timer);

    const bool armed = inflight_arm(&s, fire_cpu, home, 1, inflight_spin_cb);
    EXPECT_TRUE(armed, "could not move between cpus");
    if (!armed) {
        timer_cancel(&s.timer);
        thread_set_pinned_cpu(self, old_pin);
        END_TEST;
    }
    EXPECT_TRUE(inflight_wait_flag(&s.started, 1000 * 1000), "callback never started");

    // Released from an interrupt on this cpu while timer_cancel() spins below.
    timer_set_oneshot(&s.release_timer, 5, inflight_release_cb, &s);
    const bool dequeued = timer_cancel(&s.timer);

    EXPECT_FALSE(dequeued, "cancel claims to have caught a timer that already fired");
    EXPECT_EQ(1, __atomic_load_n(&s.finished, __ATOMIC_ACQUIRE),
              "timer_cancel returned while the callback was still running");
    EXPECT_FALSE(list_in_list(&s.timer.node), "callback re-armed a canceled timer");

    timer_cancel(&s.timer);
    timer_cancel(&s.release_timer);
    thread_set_pinned_cpu(self, old_pin);
#endif

    END_TEST;
}

// A callback spinning in timer_trylock_or_cancel() on a lock the canceler holds
// backs off, rather than deadlocking against timer_cancel().
static bool test_timer_trylock_or_cancel(void) {
    BEGIN_TEST;

#if WITH_SMP
    thread_t *self = get_current_thread();
    const int old_pin = thread_pinned_cpu(self);
    const uint home = arch_curr_cpu_num();
    const mp_cpu_mask_t others = mp_get_active_mask() & ~(1U << home);
    if (!others) {
        unittest_printf("only one CPU is active; skipping\n");
        END_TEST;
    }
    const uint fire_cpu = __builtin_ctz(others);

    struct inflight_timer s = {};
    timer_initialize(&s.timer);
    s.lock = SPIN_LOCK_INITIAL_VALUE;

    // Long enough to be back on home with the lock held before it fires.
    const bool armed = inflight_arm(&s, fire_cpu, home, 20, inflight_trylock_cb);
    EXPECT_TRUE(armed, "could not move between cpus");
    if (!armed) {
        timer_cancel(&s.timer);
        thread_set_pinned_cpu(self, old_pin);
        END_TEST;
    }

    arch_interrupt_saved_state_t state = spin_lock_irqsave(&s.lock);
    const bool started = inflight_wait_flag(&s.started, 1000 * 1000);
    if (started) {
        // let it reach the trylock loop
        const lk_bigtime_t t0 = current_time_hires();
        while (current_time_hires() - t0 < 200) {
            arch_spinloop_pause();
        }
    }
    const bool dequeued = timer_cancel(&s.timer);
    spin_unlock_irqrestore(&s.lock, state);

    EXPECT_TRUE(started, "callback never started");
    EXPECT_FALSE(dequeued, "cancel claims to have caught a timer that already fired");
    EXPECT_EQ(1, __atomic_load_n(&s.finished, __ATOMIC_ACQUIRE),
              "timer_cancel returned while the callback was still running");
    EXPECT_EQ(2, __atomic_load_n(&s.lock_result, __ATOMIC_ACQUIRE),
              "callback did not back off on cancel");

    thread_set_pinned_cpu(self, old_pin);
#endif

    END_TEST;
}

BEGIN_TEST_CASE(timer_tests)
RUN_TEST(test_timer_cancel_waits_for_callback);
RUN_TEST(test_timer_trylock_or_cancel);
END_TEST_CASE(timer_tests)
