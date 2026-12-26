/*
 * Copyright (c) 2026 Kelvin Zhang
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

#if ARCH_ARM64

#include <arch/arm64.h>
#include <arch/interrupts.h>
#include <lib/unittest.h>
#include <stdint.h>

static bool test_arm64_local_cache_all(void) {
    BEGIN_TEST;

    volatile uint64_t canary = 0x1122334455667788ULL;

    arch_interrupt_saved_state_t state = arch_interrupt_save();
    arm64_local_clean_cache_all();
    arch_interrupt_restore(state);

    ASSERT_EQ(0x1122334455667788ULL, canary, "canary after clean");

    canary = 0x8877665544332211ULL;
    state = arch_interrupt_save();
    arm64_local_clean_invalidate_cache_all();
    arch_interrupt_restore(state);

    ASSERT_EQ(0x8877665544332211ULL, canary, "canary after clean+invalidate");

    END_TEST;
}

BEGIN_TEST_CASE(arm64_cache_tests)
RUN_TEST(test_arm64_local_cache_all);
END_TEST_CASE(arm64_cache_tests)

#endif /* ARCH_ARM64 */
