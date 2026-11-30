/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/* Tests for the spinlock API. They run on every build, so the uniprocessor
 * arch_spin_trylock() stubs are exercised as well as the SMP versions. */

#include <kernel/spinlock.h>
#include <lib/unittest.h>

// trylock takes a free lock, fails on a held one (even one the caller holds),
// and works again once the lock is released.
static bool test_spin_trylock(void) {
    BEGIN_TEST;

    spin_lock_t lock = SPIN_LOCK_INITIAL_VALUE;
    arch_interrupt_saved_state_t state = arch_interrupt_save();

    const int first = spin_trylock(&lock);
    const bool held_after_first = spin_lock_held(&lock);
    const int second = first == 0 ? spin_trylock(&lock) : -1;
    if (first == 0) {
        spin_unlock(&lock);
    }
    const bool held_after_unlock = spin_lock_held(&lock);

    const int again = spin_trylock(&lock);
    if (again == 0) {
        spin_unlock(&lock);
    }

    arch_interrupt_restore(state);

    EXPECT_EQ(0, first, "trylock of a free lock failed");
    EXPECT_TRUE(held_after_first, "lock not held after trylock");
    EXPECT_NE(0, second, "second trylock of a held lock succeeded");
    EXPECT_FALSE(held_after_unlock, "lock still held after unlock");
    EXPECT_EQ(0, again, "trylock after unlock failed");

    END_TEST;
}

// trylock fails on a lock taken with spin_lock().
static bool test_spin_trylock_after_lock(void) {
    BEGIN_TEST;

    spin_lock_t lock = SPIN_LOCK_INITIAL_VALUE;
    arch_interrupt_saved_state_t state = spin_lock_irqsave(&lock);
    const int result = spin_trylock(&lock);
    spin_unlock_irqrestore(&lock, state);

    EXPECT_NE(0, result, "trylock of a lock taken with spin_lock succeeded");

    END_TEST;
}

BEGIN_TEST_CASE(spinlock_tests)
RUN_TEST(test_spin_trylock);
RUN_TEST(test_spin_trylock_after_lock);
END_TEST_CASE(spinlock_tests)
