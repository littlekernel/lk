/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/* Tests for kernel/timer.c. The cross-cpu and stress tests need a second cpu and skip
 * without one; the minimum-duration tests run on all targets.
 *
 * The stress tests run briefly under ut all. For longer runs on real hardware with more
 * cores, use the console command: timer_stress [seconds per test] [wait|sleep|poison|periodic]
 * The windows they aim at are narrow, so a run under KVM or on bare metal is worth far
 * more than one under TCG, which serializes the cpus. */

#include <arch/ops.h>
#include <kernel/event.h>
#include <kernel/mp.h>
#include <kernel/mutex.h>
#include <kernel/spinlock.h>
#include <kernel/thread.h>
#include <kernel/timer.h>
#include <lib/unittest.h>
#include <lk/compiler.h>
#include <lk/console_cmd.h>
#include <lk/err.h>
#include <platform.h>
#include <platform/time.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if WITH_SMP
// A callback held in flight on one cpu while another cpu cancels it.
struct inflight_timer {
    timer_t timer;
    timer_t release_timer;
    spin_lock_t lock;
    _Atomic(int) started;
    _Atomic(int) release;
    _Atomic(int) finished;
    _Atomic(int) lock_result; // 0 not tried, 1 took lock, 2 backed off on cancel
};

static bool inflight_wait_flag(const _Atomic(int) *flag, lk_bigtime_t limit_us) {
    const lk_bigtime_t start = current_time_hires();
    while (!atomic_load_explicit(flag, memory_order_acquire)) {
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
    atomic_store_explicit(&s->started, 1, memory_order_release);
    inflight_wait_flag(&s->release, 500 * 1000);
    timer_set_oneshot(t, 1000, inflight_spin_cb, s);
    atomic_store_explicit(&s->finished, 1, memory_order_release);
    return INT_NO_RESCHEDULE;
}

static enum handler_return inflight_release_cb(timer_t *t, lk_time_t now, void *arg) {
    struct inflight_timer *s = arg;
    atomic_store_explicit(&s->release, 1, memory_order_release);
    return INT_NO_RESCHEDULE;
}

static enum handler_return inflight_trylock_cb(timer_t *t, lk_time_t now, void *arg) {
    struct inflight_timer *s = arg;
    atomic_store_explicit(&s->started, 1, memory_order_release);
    const bool got = timer_trylock_or_cancel(t, &s->lock);
    if (got)
        spin_unlock(&s->lock);
    atomic_store_explicit(&s->lock_result, got ? 1 : 2, memory_order_release);
    atomic_store_explicit(&s->finished, 1, memory_order_release);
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
    EXPECT_EQ(1, atomic_load_explicit(&s.finished, memory_order_acquire),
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
    EXPECT_EQ(1, atomic_load_explicit(&s.finished, memory_order_acquire),
              "timer_cancel returned while the callback was still running");
    EXPECT_EQ(2, atomic_load_explicit(&s.lock_result, memory_order_acquire),
              "callback did not back off on cancel");

    thread_set_pinned_cpu(self, old_pin);
#endif

    END_TEST;
}

#if WITH_SMP
/* Stress tests. Each runs a set of worker threads for a while and reports what it saw. */

#define STRESS_UT_MS 100
#define STRESS_STACK_SIZE 8192

struct stress_report {
    int threads;
    int iterations;
    int failures;
};

struct stress_cpus {
    uint count;
    uint cpu[SMP_MAX_CPUS];
};

static void stress_get_cpus(struct stress_cpus *c) {
    const mp_cpu_mask_t mask = mp_get_active_mask();
    c->count = 0;
    for (uint i = 0; i < SMP_MAX_CPUS; i++) {
        if (mask & (1U << i)) {
            c->cpu[c->count++] = i;
        }
    }
}

static uint32_t stress_rand(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static uint32_t stress_seed(const void *p) {
    const uint32_t s = (uint32_t)(uintptr_t)p ^ ((uint32_t)current_time_hires() * 2654435761u);
    return s ? s : 1;
}

/* safe in a timer callback */
static void stress_spin_us(uint32_t us) {
    const lk_bigtime_t start = current_time_hires();
    while (current_time_hires() - start < us) {
        arch_spinloop_pause();
    }
}

static int stress_load(const _Atomic(int) *p) {
    return atomic_load_explicit(p, memory_order_acquire);
}

/* for counters, read once their threads are joined */
static int stress_count(const _Atomic(int) *p) {
    return atomic_load_explicit(p, memory_order_relaxed);
}

static void stress_add(_Atomic(int) *p, int val) {
    atomic_fetch_add_explicit(p, val, memory_order_relaxed);
}

/* Creates and starts a thread per stride-sized arg; returns how many started. */
static int stress_start(thread_t **threads, int n, const char *name, thread_start_routine entry,
                        void *args, size_t stride) {
    int started = 0;
    for (int i = 0; i < n; i++) {
        threads[i] = thread_create(name, entry, (char *)args + i * stride, DEFAULT_PRIORITY,
                                   STRESS_STACK_SIZE);
        if (!threads[i]) {
            break;
        }
        thread_resume(threads[i]);
        started++;
    }
    return started;
}

static void stress_join(thread_t **threads, int n) {
    for (int i = 0; i < n; i++) {
        thread_join(threads[i], NULL, INFINITE_TIME);
    }
}

/*
 * Timed waits. Waiters block on events and a mutex with 0-2ms timeouts while wakers
 * signal them at random. After each, a waiter blocks again on an ack event a waker always
 * signals: a timeout left over from the first wait would end that one with ERR_TIMED_OUT.
 */
struct tw_state;

struct tw_waiter {
    event_t ev;
    event_t ack;
    _Atomic(int) want_ack;
    struct tw_state *st;
};

struct tw_state {
    mutex_t lock;
    struct tw_waiter *w;
    int nwaiters;
    _Atomic(int) stop;
    _Atomic(int) waiters_left;
    _Atomic(int) iterations;
    _Atomic(int) timeouts;
    _Atomic(int) bad_wait;
    _Atomic(int) bad_ack;
};

static int tw_waiter_thread(void *arg) {
    struct tw_waiter *w = arg;
    struct tw_state *st = w->st;
    uint32_t rng = stress_seed(w);

    while (!stress_load(&st->stop)) {
        const lk_time_t timeout = stress_rand(&rng) % 3;
        status_t err;
        if (stress_rand(&rng) & 1) {
            err = event_wait_timeout(&w->ev, timeout);
        } else {
            err = mutex_acquire_timeout(&st->lock, timeout);
            if (err == NO_ERROR) {
                stress_spin_us(stress_rand(&rng) % 200);
                mutex_release(&st->lock);
            }
        }
        if (err == ERR_TIMED_OUT) {
            stress_add(&st->timeouts, 1);
        } else if (err != NO_ERROR) {
            stress_add(&st->bad_wait, 1);
        }

        atomic_store_explicit(&w->want_ack, 1, memory_order_release);
        if (event_wait_timeout(&w->ack, 5000) != NO_ERROR) {
            stress_add(&st->bad_ack, 1);
        }
        stress_add(&st->iterations, 1);
    }

    stress_add(&st->waiters_left, -1);
    return 0;
}

static int tw_waker_thread(void *arg) {
    struct tw_state *st = arg;
    uint32_t rng = stress_seed(get_current_thread());

    while (stress_load(&st->waiters_left) > 0) {
        for (int i = 0; i < st->nwaiters; i++) {
            struct tw_waiter *w = &st->w[i];
            if (atomic_exchange_explicit(&w->want_ack, 0, memory_order_acq_rel)) {
                event_signal(&w->ack, false);
            } else if ((stress_rand(&rng) & 3) == 0) {
                event_signal(&w->ev, false);
            }
        }
        stress_spin_us(stress_rand(&rng) % 300);
        thread_yield();
    }
    return 0;
}

static struct stress_report stress_timed_waits(lk_time_t duration, bool verbose) {
    struct stress_report r = {};
    struct stress_cpus cpus;
    stress_get_cpus(&cpus);

    const int nwaiters = 2 * cpus.count;
    const int nwakers = cpus.count > 2 ? cpus.count / 2 : 1;

    struct tw_state *st = calloc(1, sizeof(*st));
    struct tw_waiter *w = calloc(nwaiters, sizeof(*w));
    thread_t **threads = calloc(nwaiters + nwakers, sizeof(*threads));
    if (!st || !w || !threads) {
        r.failures = 1;
        goto out;
    }

    mutex_init(&st->lock);
    st->w = w;
    st->nwaiters = nwaiters;
    atomic_init(&st->waiters_left, nwaiters);
    for (int i = 0; i < nwaiters; i++) {
        event_init(&w[i].ev, false, EVENT_FLAG_AUTOUNSIGNAL);
        event_init(&w[i].ack, false, EVENT_FLAG_AUTOUNSIGNAL);
        w[i].st = st;
    }

    const int waiters = stress_start(threads, nwaiters, "tw waiter", tw_waiter_thread, w,
                                     sizeof(*w));
    /* the ones that never started will not count themselves out */
    stress_add(&st->waiters_left, waiters - nwaiters);
    const int wakers = stress_start(threads + waiters, nwakers, "tw waker", tw_waker_thread, st, 0);

    thread_sleep(duration);
    atomic_store_explicit(&st->stop, 1, memory_order_release);
    stress_join(threads, waiters + wakers);

    r.threads = waiters + wakers;
    r.iterations = stress_count(&st->iterations);
    r.failures = stress_count(&st->bad_wait) + stress_count(&st->bad_ack) +
                 (waiters < nwaiters) + (wakers < nwakers);
    if (verbose) {
        printf("timer_stress wait: %d waiters %d wakers, %d iterations, %d timeouts, "
               "%d bad waits, %d bad acks\n",
               waiters, wakers, stress_count(&st->iterations), stress_count(&st->timeouts),
               stress_count(&st->bad_wait), stress_count(&st->bad_ack));
    }

    for (int i = 0; i < nwaiters; i++) {
        event_destroy(&w[i].ev);
        event_destroy(&w[i].ack);
    }
    mutex_destroy(&st->lock);

out:
    free(threads);
    free(w);
    free(st);
    return r;
}

/*
 * thread_sleep. The sleep timer lives in thread_sleep's frame; once the thread is back,
 * it fills the same stack with a pattern and checks that no late write from the cpu that
 * fired the timer lands in it. Yielders keep every cpu rescheduling, so a woken sleeper
 * often runs on a cpu other than the one finishing its timer.
 */
#define STOMP_BYTES 512

struct sleep_state {
    _Atomic(int) stop;
    _Atomic(int) iterations;
    _Atomic(int) stomped;
};

static __NO_INLINE void sleep_once(lk_time_t ms) {
    thread_sleep(ms);
}

static __NO_INLINE bool stomp_check(uint32_t seed) {
    volatile uint8_t buf[STOMP_BYTES];
    for (int i = 0; i < STOMP_BYTES; i++) {
        buf[i] = (uint8_t)(seed + i * 7);
    }
    stress_spin_us(50);
    for (int i = 0; i < STOMP_BYTES; i++) {
        if (buf[i] != (uint8_t)(seed + i * 7)) {
            return false;
        }
    }
    return true;
}

static int sleeper_thread(void *arg) {
    struct sleep_state *st = arg;
    uint32_t rng = stress_seed(get_current_thread());

    while (!stress_load(&st->stop)) {
        sleep_once(1 + stress_rand(&rng) % 2);
        if (!stomp_check(stress_rand(&rng))) {
            stress_add(&st->stomped, 1);
        }
        stress_add(&st->iterations, 1);
    }
    return 0;
}

static int yielder_thread(void *arg) {
    struct sleep_state *st = arg;
    while (!stress_load(&st->stop)) {
        thread_yield();
    }
    return 0;
}

static struct stress_report stress_sleep(lk_time_t duration, bool verbose) {
    struct stress_report r = {};
    struct stress_cpus cpus;
    stress_get_cpus(&cpus);

    const int nsleepers = 2 * cpus.count;
    const int nyielders = cpus.count;

    struct sleep_state *st = calloc(1, sizeof(*st));
    thread_t **threads = calloc(nsleepers + nyielders, sizeof(*threads));
    if (!st || !threads) {
        r.failures = 1;
        goto out;
    }

    const int sleepers = stress_start(threads, nsleepers, "sleeper", sleeper_thread, st, 0);
    const int yielders = stress_start(threads + sleepers, nyielders, "yielder", yielder_thread,
                                      st, 0);

    thread_sleep(duration);
    atomic_store_explicit(&st->stop, 1, memory_order_release);
    stress_join(threads, sleepers + yielders);

    r.threads = sleepers + yielders;
    r.iterations = stress_count(&st->iterations);
    r.failures = stress_count(&st->stomped) + (sleepers < nsleepers) + (yielders < nyielders);
    if (verbose) {
        printf("timer_stress sleep: %d sleepers %d yielders, %d iterations, %d stomped\n",
               sleepers, yielders, stress_count(&st->iterations), stress_count(&st->stomped));
    }

out:
    free(threads);
    free(st);
    return r;
}

/*
 * Heap timers. Each worker arms a heap timer on one cpu, moves to another (usually), lets
 * it get close to firing, cancels it, then poisons and frees it. timer_cancel()'s result
 * must agree with whether the callback ran, and a callback must never see poison.
 */
#define POISON_MAGIC 0x706f6973 // 'pois'
#define POISON_BYTE 0xa5

struct poison_timer {
    timer_t timer;
    uint32_t magic;
    uint32_t spin_us;
    _Atomic(int) fired;
};

struct poison_state {
    const struct stress_cpus *cpus;
    _Atomic(int) stop;
    _Atomic(int) iterations;
    _Atomic(int) dequeued;
    _Atomic(int) fired;
    _Atomic(int) mismatched;
    _Atomic(int) no_memory;
};

/* callbacks reach it without trusting the (maybe poisoned) timer */
static _Atomic(int) poison_bad_callbacks;

static enum handler_return poison_cb(timer_t *t, lk_time_t now, void *arg) {
    struct poison_timer *p = arg;
    if (p->magic != POISON_MAGIC) {
        stress_add(&poison_bad_callbacks, 1);
        return INT_NO_RESCHEDULE;
    }
    stress_spin_us(p->spin_us);
    atomic_store_explicit(&p->fired, 1, memory_order_release);
    return INT_NO_RESCHEDULE;
}

static uint stress_pick_cpu(const struct stress_cpus *cpus, uint32_t *rng) {
    return cpus->cpu[stress_rand(rng) % cpus->count];
}

/* another cpu three times out of four */
static uint stress_pick_other_cpu(const struct stress_cpus *cpus, uint32_t *rng, uint cpu) {
    uint other = stress_pick_cpu(cpus, rng);
    if (other == cpu && (stress_rand(rng) & 3) != 0) {
        for (uint i = 0; i < cpus->count; i++) {
            if (cpus->cpu[i] == cpu) {
                other = cpus->cpu[(i + 1) % cpus->count];
                break;
            }
        }
    }
    return other;
}

static int poison_thread(void *arg) {
    struct poison_state *st = arg;
    thread_t *self = get_current_thread();
    uint32_t rng = stress_seed(get_current_thread());

    while (!stress_load(&st->stop)) {
        struct poison_timer *p = malloc(sizeof(*p));
        if (!p) {
            stress_add(&st->no_memory, 1);
            break;
        }
        memset(p, 0, sizeof(*p));
        timer_initialize(&p->timer);
        p->magic = POISON_MAGIC;
        p->spin_us = stress_rand(&rng) % 40;

        const uint arm_cpu = stress_pick_cpu(st->cpus, &rng);
        thread_set_pinned_cpu(self, arm_cpu);
        timer_set_oneshot(&p->timer, stress_rand(&rng) % 3, poison_cb, p);
        thread_set_pinned_cpu(self, stress_pick_other_cpu(st->cpus, &rng, arm_cpu));
        stress_spin_us(stress_rand(&rng) % 1500);

        const bool dequeued = timer_cancel(&p->timer);
        const bool fired = stress_load(&p->fired);
        if (dequeued == fired) {
            stress_add(&st->mismatched, 1);
        }
        stress_add(dequeued ? &st->dequeued : &st->fired, 1);

        memset(p, POISON_BYTE, sizeof(*p));
        free(p);
        stress_add(&st->iterations, 1);
    }

    thread_set_pinned_cpu(self, -1);
    return 0;
}

static struct stress_report stress_poison(lk_time_t duration, bool verbose) {
    struct stress_report r = {};
    struct stress_cpus cpus;
    stress_get_cpus(&cpus);

    const int nworkers = cpus.count;

    struct poison_state *st = calloc(1, sizeof(*st));
    thread_t **threads = calloc(nworkers, sizeof(*threads));
    if (!st || !threads) {
        r.failures = 1;
        goto out;
    }
    st->cpus = &cpus;
    atomic_store_explicit(&poison_bad_callbacks, 0, memory_order_release);

    const int workers = stress_start(threads, nworkers, "poison", poison_thread, st, 0);

    thread_sleep(duration);
    atomic_store_explicit(&st->stop, 1, memory_order_release);
    stress_join(threads, workers);

    const int bad_callbacks = stress_load(&poison_bad_callbacks);
    r.threads = workers;
    r.iterations = stress_count(&st->iterations);
    r.failures = stress_count(&st->mismatched) + bad_callbacks + stress_count(&st->no_memory) +
                 (workers < nworkers);
    if (verbose) {
        printf("timer_stress poison: %d workers, %d iterations, %d dequeued, %d fired, "
               "%d mismatched, %d callbacks on poison\n",
               workers, stress_count(&st->iterations), stress_count(&st->dequeued),
               stress_count(&st->fired), stress_count(&st->mismatched), bad_callbacks);
    }

out:
    free(threads);
    free(st);
    return r;
}

/*
 * Periodic and self re-arming timers, cancelled from another cpu (usually) while firing
 * every millisecond. Once timer_cancel() returns, the callback count must stay put and
 * the timer must be off every queue.
 */
struct periodic_timer {
    timer_t timer;
    uint32_t magic;
    uint32_t spin_us;
    bool rearm;
    _Atomic(int) count;
};

struct periodic_state {
    const struct stress_cpus *cpus;
    _Atomic(int) stop;
    _Atomic(int) iterations;
    _Atomic(int) callbacks;
    _Atomic(int) late;
    _Atomic(int) requeued;
    _Atomic(int) no_memory;
};

static _Atomic(int) periodic_bad_callbacks;

static enum handler_return periodic_cb(timer_t *t, lk_time_t now, void *arg) {
    struct periodic_timer *p = arg;
    if (p->magic != POISON_MAGIC) {
        stress_add(&periodic_bad_callbacks, 1);
        return INT_NO_RESCHEDULE;
    }
    /* hold the callback in flight so a cancel from another cpu can land in it */
    stress_spin_us(p->spin_us);
    const int count = atomic_load_explicit(&p->count, memory_order_relaxed);
    atomic_store_explicit(&p->count, count + 1, memory_order_release);
    if (p->rearm) {
        timer_set_oneshot(t, 1, periodic_cb, p);
    }
    return INT_NO_RESCHEDULE;
}

static int periodic_thread(void *arg) {
    struct periodic_state *st = arg;
    thread_t *self = get_current_thread();
    uint32_t rng = stress_seed(get_current_thread());

    while (!stress_load(&st->stop)) {
        struct periodic_timer *p = malloc(sizeof(*p));
        if (!p) {
            stress_add(&st->no_memory, 1);
            break;
        }
        memset(p, 0, sizeof(*p));
        timer_initialize(&p->timer);
        p->magic = POISON_MAGIC;
        p->rearm = stress_rand(&rng) & 1;
        p->spin_us = stress_rand(&rng) % 50;

        const uint arm_cpu = stress_pick_cpu(st->cpus, &rng);
        thread_set_pinned_cpu(self, arm_cpu);
        if (p->rearm) {
            timer_set_oneshot(&p->timer, 1, periodic_cb, p);
        } else {
            timer_set_periodic(&p->timer, 1, periodic_cb, p);
        }
        thread_set_pinned_cpu(self, stress_pick_other_cpu(st->cpus, &rng, arm_cpu));
        thread_sleep(stress_rand(&rng) % 4);
        stress_spin_us(stress_rand(&rng) % 1000);

        timer_cancel(&p->timer);
        const int count = stress_load(&p->count);
        thread_sleep(3);
        if (stress_load(&p->count) != count) {
            stress_add(&st->late, 1);
        }
        if (list_in_list(&p->timer.node)) {
            stress_add(&st->requeued, 1);
            timer_cancel(&p->timer);
        }
        stress_add(&st->callbacks, count);

        memset(p, POISON_BYTE, sizeof(*p));
        free(p);
        stress_add(&st->iterations, 1);
    }

    thread_set_pinned_cpu(self, -1);
    return 0;
}

static struct stress_report stress_periodic(lk_time_t duration, bool verbose) {
    struct stress_report r = {};
    struct stress_cpus cpus;
    stress_get_cpus(&cpus);

    const int nworkers = cpus.count;

    struct periodic_state *st = calloc(1, sizeof(*st));
    thread_t **threads = calloc(nworkers, sizeof(*threads));
    if (!st || !threads) {
        r.failures = 1;
        goto out;
    }
    st->cpus = &cpus;
    atomic_store_explicit(&periodic_bad_callbacks, 0, memory_order_release);

    const int workers = stress_start(threads, nworkers, "periodic", periodic_thread, st, 0);

    thread_sleep(duration);
    atomic_store_explicit(&st->stop, 1, memory_order_release);
    stress_join(threads, workers);

    const int bad_callbacks = stress_load(&periodic_bad_callbacks);
    r.threads = workers;
    r.iterations = stress_count(&st->iterations);
    r.failures = stress_count(&st->late) + stress_count(&st->requeued) + bad_callbacks +
                 stress_count(&st->no_memory) + (workers < nworkers);
    if (verbose) {
        printf("timer_stress periodic: %d workers, %d iterations, %d callbacks, %d fired after "
               "cancel, %d requeued, %d callbacks on poison\n",
               workers, stress_count(&st->iterations), stress_count(&st->callbacks),
               stress_count(&st->late), stress_count(&st->requeued), bad_callbacks);
    }

out:
    free(threads);
    free(st);
    return r;
}

struct stress_test {
    const char *name;
    struct stress_report (*run)(lk_time_t duration, bool verbose);
};

static const struct stress_test stress_tests[] = {
    { "wait", stress_timed_waits },
    { "sleep", stress_sleep },
    { "poison", stress_poison },
    { "periodic", stress_periodic },
};

static bool stress_have_two_cpus(void) {
    struct stress_cpus cpus;
    stress_get_cpus(&cpus);
    return cpus.count >= 2;
}

static bool stress_ut(const char *name) {
    BEGIN_TEST;

    if (!stress_have_two_cpus()) {
        unittest_printf("only one CPU is active; skipping\n");
        END_TEST;
    }
    for (size_t i = 0; i < countof(stress_tests); i++) {
        if (strcmp(stress_tests[i].name, name) == 0) {
            const struct stress_report r = stress_tests[i].run(STRESS_UT_MS, false);
            EXPECT_TRUE(r.iterations > 0, "no iterations completed");
            EXPECT_EQ(0, r.failures, "failures");
        }
    }

    END_TEST;
}

static int cmd_timer_stress(int argc, const console_cmd_args *argv) {
    const lk_time_t seconds = argc > 1 ? argv[1].u : 10;
    const char *only = argc > 2 ? argv[2].str : NULL;

    if (!stress_have_two_cpus()) {
        printf("timer_stress needs at least two active cpus\n");
        return ERR_NOT_SUPPORTED;
    }

    int failures = 0;
    for (size_t i = 0; i < countof(stress_tests); i++) {
        if (only && strcmp(stress_tests[i].name, only) != 0) {
            continue;
        }
        struct stress_cpus cpus;
        stress_get_cpus(&cpus);
        printf("timer_stress %s: running for %u seconds on %u cpus\n", stress_tests[i].name,
               (uint)seconds, cpus.count);
        const struct stress_report r = stress_tests[i].run(seconds * 1000, true);
        if (r.iterations == 0) {
            printf("timer_stress %s: no iterations completed\n", stress_tests[i].name);
            failures++;
        }
        failures += r.failures;
    }

    printf("timer_stress: %s (%d failures)\n", failures ? "FAILED" : "PASSED", failures);
    return failures ? ERR_GENERIC : NO_ERROR;
}

STATIC_COMMAND_START
STATIC_COMMAND("timer_stress",
               "cross cpu timer stress: timer_stress [seconds per test] [wait|sleep|poison|periodic]",
               &cmd_timer_stress)
STATIC_COMMAND_END(timer_stress);
#endif // WITH_SMP

static bool test_timer_stress_timed_waits(void) {
#if WITH_SMP
    return stress_ut("wait");
#else
    return true;
#endif
}

static bool test_timer_stress_sleep(void) {
#if WITH_SMP
    return stress_ut("sleep");
#else
    return true;
#endif
}

static bool test_timer_stress_heap_poison(void) {
#if WITH_SMP
    return stress_ut("poison");
#else
    return true;
#endif
}

static bool test_timer_stress_periodic_cancel(void) {
#if WITH_SMP
    return stress_ut("periodic");
#else
    return true;
#endif
}

static void align_into_ms(uint32_t offset_us) {
    const lk_time_t ms0 = current_time();
    while (current_time() == ms0) {
        arch_spinloop_pause();
    }
    if (offset_us == 0) {
        return;
    }
    const lk_bigtime_t edge = current_time_hires();
    while (current_time_hires() - edge < offset_us) {
        arch_spinloop_pause();
    }
}

struct oneshot_record {
    event_t done;
    lk_bigtime_t fired_us;
};

static enum handler_return oneshot_record_cb(timer_t *t, lk_time_t now, void *arg) {
    struct oneshot_record *r = arg;
    r->fired_us = current_time_hires();
    event_signal(&r->done, false);
    return INT_RESCHEDULE;
}

static enum handler_return distractor_cb(timer_t *t, lk_time_t now, void *arg) {
    return INT_NO_RESCHEDULE;
}

/* thread_sleep(delay) must never return earlier than delay milliseconds,
 * regardless of the sub-millisecond phase at which it is called. */
static bool test_thread_sleep_min_duration(void) {
    BEGIN_TEST;

    static const uint32_t offsets_us[] = { 0, 250, 500, 750, 900 };
    static const lk_time_t delays_ms[] = { 1, 2, 5 };

    for (size_t i = 0; i < countof(offsets_us); i++) {
        for (size_t j = 0; j < countof(delays_ms); j++) {
            align_into_ms(offsets_us[i]);
            const lk_bigtime_t start_us = current_time_hires();
            thread_sleep(delays_ms[j]);
            const lk_bigtime_t elapsed_us = current_time_hires() - start_us;
            const lk_bigtime_t min_us = (lk_bigtime_t)delays_ms[j] * 1000ULL;
            ASSERT_GE(elapsed_us, min_us, "thread_sleep returned early");
        }
    }

    END_TEST;
}

/* An unrelated 1ms periodic timer waking timer_tick() on the same CPU must not
 * fire a queued oneshot timer or thread_sleep() before its microsecond deadline. */
static bool test_timer_no_early_fire_with_distractor(void) {
    BEGIN_TEST;

    thread_t *self = get_current_thread();
    const int old_pin = thread_pinned_cpu(self);
    thread_set_pinned_cpu(self, 0);

    timer_t distractor = TIMER_INITIAL_VALUE(distractor);
    timer_set_periodic(&distractor, 1, distractor_cb, NULL);

    static const uint32_t offsets_us[] = { 300, 600, 850 };
    const lk_time_t delay_ms = 5;
    const lk_bigtime_t min_us = (lk_bigtime_t)delay_ms * 1000ULL;

    for (size_t i = 0; i < countof(offsets_us); i++) {
        align_into_ms(offsets_us[i]);
        const lk_bigtime_t sleep_start = current_time_hires();
        thread_sleep(delay_ms);
        const lk_bigtime_t sleep_elapsed = current_time_hires() - sleep_start;
        EXPECT_GE(sleep_elapsed, min_us, "thread_sleep woke early under distractor");

        align_into_ms(offsets_us[i]);
        struct oneshot_record rec = {};
        event_init(&rec.done, false, 0);
        timer_t target = TIMER_INITIAL_VALUE(target);

        const lk_bigtime_t start_us = current_time_hires();
        timer_set_oneshot(&target, delay_ms, oneshot_record_cb, &rec);
        const status_t err = event_wait_timeout(&rec.done, 1000);
        timer_cancel(&target);
        event_destroy(&rec.done);

        EXPECT_EQ(NO_ERROR, err, "oneshot timer did not fire");
        if (err == NO_ERROR) {
            EXPECT_GE(rec.fired_us, start_us, "fired_us earlier than start_us");
            EXPECT_GE(rec.fired_us - start_us, min_us,
                      "oneshot timer fired early under distractor");
        }
    }

    timer_cancel(&distractor);
    thread_set_pinned_cpu(self, old_pin);

    END_TEST;
}

BEGIN_TEST_CASE(timer_tests)
RUN_TEST(test_thread_sleep_min_duration);
RUN_TEST(test_timer_no_early_fire_with_distractor);
RUN_TEST(test_timer_cancel_waits_for_callback);
RUN_TEST(test_timer_trylock_or_cancel);
RUN_TEST(test_timer_stress_timed_waits);
RUN_TEST(test_timer_stress_sleep);
RUN_TEST(test_timer_stress_heap_poison);
RUN_TEST(test_timer_stress_periodic_cancel);
END_TEST_CASE(timer_tests)
