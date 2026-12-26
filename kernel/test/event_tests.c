/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/* Cross cpu test for kernel/event.c. thread_tests.c has the single cpu event tests. */

#include <arch/ops.h>
#include <kernel/event.h>
#include <kernel/mp.h>
#include <kernel/thread.h>
#include <lib/unittest.h>
#include <lk/compiler.h>
#include <platform.h>
#include <stdatomic.h>
#include <stdlib.h>

#if WITH_SMP
#define UNSIGNAL_RACE_MS 100
#define UNSIGNAL_RACE_STOP (-1)

// The fields sit on their own cache lines so that the two cpus really do race on them.
struct unsignal_race {
    event_t ev __CPU_ALIGN;
    _Atomic(int) work __CPU_ALIGN;
    _Atomic(int) go __CPU_ALIGN;   // round the producer may start, or UNSIGNAL_RACE_STOP
    _Atomic(int) done __CPU_ALIGN; // last round the producer finished
};

static struct unsignal_race race;

static void race_delay(int loops) {
    for (volatile int i = loops; i > 0; i--) {
    }
}

static int race_jitter(uint32_t *rng) {
    *rng = *rng * 1103515245 + 12345;
    return (*rng >> 16) % 16;
}

static int race_producer(void *arg) {
    uint32_t rng = 1;
    for (int round = 1;; round++) {
        int go;
        while ((go = atomic_load_explicit(&race.go, memory_order_acquire)) != round) {
            if (go == UNSIGNAL_RACE_STOP) {
                return 0;
            }
            arch_spinloop_pause();
        }
        race_delay(race_jitter(&rng));
        atomic_store_explicit(&race.work, 1, memory_order_relaxed);
        event_signal(&race.ev, false);
        atomic_store_explicit(&race.done, round, memory_order_release);
    }
}
#endif

// One cpu clears a signaled event and looks for work while another adds work and signals.
// Either the look finds the work or the event ends up signaled; otherwise a wakeup is lost.
// The window is a store buffer wide: it takes KVM or real hardware to hit it, and a pass
// under TCG says little.
static bool test_event_unsignal_race(void) {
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
    thread_set_pinned_cpu(self, home);

    event_init(&race.ev, false, 0);
    atomic_store_explicit(&race.go, 0, memory_order_relaxed);
    atomic_store_explicit(&race.done, 0, memory_order_relaxed);

    thread_t *producer = thread_create("event producer", race_producer, NULL,
                                       DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    if (producer) {
        thread_set_pinned_cpu(producer, __builtin_ctz(others));
        thread_resume(producer);

        // Look later after a miss and earlier after a hit, which holds the look right where
        // the work arrives, whatever the speed of the cpus.
        int delay = 0;
        int lost = 0;
        uint32_t rng = 77;
        const lk_time_t start = current_time();
        for (int round = 1; current_time() - start < UNSIGNAL_RACE_MS; round++) {
            event_signal(&race.ev, false);
            atomic_store_explicit(&race.work, 0, memory_order_relaxed);
            atomic_store_explicit(&race.go, round, memory_order_release);
            race_delay(delay + race_jitter(&rng));

            event_unsignal(&race.ev);
            const int found = atomic_load_explicit(&race.work, memory_order_relaxed);

            while (atomic_load_explicit(&race.done, memory_order_acquire) != round) {
                arch_spinloop_pause();
            }
            if (!found && !event_is_signaled(&race.ev)) {
                lost++;
            }
            delay = found ? MAX(delay - 1, 0) : MIN(delay + 1, 1000);
        }
        atomic_store_explicit(&race.go, UNSIGNAL_RACE_STOP, memory_order_release);
        thread_join(producer, NULL, INFINITE_TIME);

        EXPECT_EQ(0, lost, "work left behind with the event unsignaled");
    }

    event_destroy(&race.ev);
    thread_set_pinned_cpu(self, old_pin);
    EXPECT_NONNULL(producer, "could not create the producer");
#endif

    END_TEST;
}

BEGIN_TEST_CASE(event_tests)
RUN_TEST(test_event_unsignal_race);
END_TEST_CASE(event_tests)
