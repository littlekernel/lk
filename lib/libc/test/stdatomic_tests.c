/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// Single-threaded semantic checks of C11 <stdatomic.h> as LK builds it, at
// every size the fallback routines cover. The C++ half is
// stdatomic_cxx_tests.cpp.

#include <lib/unittest.h>
#include <stdatomic.h>
#include <stdint.h>

#include "stdatomic_shared.h"

void stdatomic_shared_c_layout(size_t out[STDATOMIC_SHARED_LAYOUT_COUNT]) {
    out[0] = sizeof(struct stdatomic_shared);
    out[1] = _Alignof(struct stdatomic_shared);
#if STDATOMIC_TEST_SUBWORD
    out[2] = offsetof(struct stdatomic_shared, u8);
    out[3] = offsetof(struct stdatomic_shared, u16);
#else
    out[2] = out[3] = 0;
#endif
    out[4] = offsetof(struct stdatomic_shared, i);
    out[5] = offsetof(struct stdatomic_shared, l);
    out[6] = offsetof(struct stdatomic_shared, p);
}

void stdatomic_shared_c_update(struct stdatomic_shared *s) {
#if STDATOMIC_TEST_SUBWORD
    atomic_fetch_add_explicit(&s->u8, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->u16, 1, memory_order_relaxed);
#endif
    atomic_fetch_add_explicit(&s->i, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->l, 1, memory_order_relaxed);
    atomic_store_explicit(&s->p, &s->pad0, memory_order_release);
}

static bool load_store(void) {
    BEGIN_TEST;

    _Atomic(int) val;
    atomic_init(&val, 0);
    EXPECT_EQ(0, atomic_load_explicit(&val, memory_order_relaxed), "");

    atomic_store_explicit(&val, 42, memory_order_relaxed);
    EXPECT_EQ(42, atomic_load_explicit(&val, memory_order_relaxed), "");

    atomic_store_explicit(&val, -1, memory_order_release);
    EXPECT_EQ(-1, atomic_load_explicit(&val, memory_order_acquire), "");

    atomic_store(&val, 3);
    EXPECT_EQ(3, atomic_load(&val), "");

    END_TEST;
}

static bool fetch_ops(void) {
    BEGIN_TEST;

    _Atomic(int) val = 0;
    EXPECT_EQ(0, atomic_fetch_add_explicit(&val, 5, memory_order_relaxed), "");
    EXPECT_EQ(5, atomic_fetch_add_explicit(&val, -3, memory_order_relaxed), "");
    EXPECT_EQ(2, atomic_fetch_sub_explicit(&val, 2, memory_order_relaxed), "");
    EXPECT_EQ(0, atomic_load_explicit(&val, memory_order_relaxed), "");

    atomic_store_explicit(&val, 0x0f, memory_order_relaxed);
    EXPECT_EQ(0x0f, atomic_fetch_or_explicit(&val, 0xf0, memory_order_relaxed), "");
    EXPECT_EQ(0xff, atomic_fetch_and_explicit(&val, 0x3c, memory_order_relaxed), "");
    EXPECT_EQ(0x3c, atomic_fetch_xor_explicit(&val, 0x0f, memory_order_relaxed), "");
    EXPECT_EQ(0x33, atomic_load_explicit(&val, memory_order_relaxed), "");

    END_TEST;
}

static bool exchange(void) {
    BEGIN_TEST;

    _Atomic(int) val = 7;
    EXPECT_EQ(7, atomic_exchange_explicit(&val, 99, memory_order_acq_rel), "");
    EXPECT_EQ(99, atomic_load_explicit(&val, memory_order_relaxed), "");

    int expected = 99;
    EXPECT_TRUE(atomic_compare_exchange_strong_explicit(&val, &expected, 20,
                                                        memory_order_acq_rel,
                                                        memory_order_acquire), "");
    EXPECT_EQ(99, expected, "expected is untouched on success");
    EXPECT_EQ(20, atomic_load_explicit(&val, memory_order_relaxed), "");

    expected = 5;
    EXPECT_FALSE(atomic_compare_exchange_strong_explicit(&val, &expected, 30,
                                                         memory_order_acq_rel,
                                                         memory_order_acquire), "");
    EXPECT_EQ(20, expected, "expected receives the current value on failure");
    EXPECT_EQ(20, atomic_load_explicit(&val, memory_order_relaxed), "");

    // weak may fail spuriously, so loop until it lands
    expected = 20;
    while (!atomic_compare_exchange_weak_explicit(&val, &expected, 21, memory_order_relaxed,
                                                  memory_order_relaxed)) {
        EXPECT_EQ(20, expected, "");
    }
    EXPECT_EQ(21, atomic_load_explicit(&val, memory_order_relaxed), "");

    END_TEST;
}

// the sizes lib/atomic_fallback implements on cores without atomics
static bool small_sizes(void) {
    BEGIN_TEST;

#if STDATOMIC_TEST_SUBWORD
    _Atomic(uint8_t) a8 = 0xff;
    EXPECT_EQ(0xff, atomic_fetch_add_explicit(&a8, 1, memory_order_relaxed), "");
    EXPECT_EQ(0, atomic_load_explicit(&a8, memory_order_relaxed), "wraps at 8 bits");
    uint8_t e8 = 0;
    EXPECT_TRUE(atomic_compare_exchange_strong_explicit(&a8, &e8, 0x80, memory_order_relaxed,
                                                        memory_order_relaxed), "");
    EXPECT_EQ(0x80, atomic_exchange_explicit(&a8, 1, memory_order_relaxed), "");

    _Atomic(uint16_t) a16 = 0xffff;
    EXPECT_EQ(0xffff, atomic_fetch_add_explicit(&a16, 1, memory_order_relaxed), "");
    EXPECT_EQ(0, atomic_load_explicit(&a16, memory_order_relaxed), "wraps at 16 bits");
    EXPECT_EQ(0, atomic_fetch_or_explicit(&a16, 0x8001, memory_order_relaxed), "");
    EXPECT_EQ(0x8001, atomic_load_explicit(&a16, memory_order_relaxed), "");
#endif

    _Atomic(uint32_t) a32 = 0xffffffffu;
    EXPECT_EQ(0xffffffffu, atomic_fetch_add_explicit(&a32, 1, memory_order_relaxed), "");
    EXPECT_EQ(0u, atomic_load_explicit(&a32, memory_order_relaxed), "wraps at 32 bits");

#if STDATOMIC_TEST_SUBWORD
    _Atomic(bool) b = false;
    EXPECT_FALSE(atomic_exchange_explicit(&b, true, memory_order_relaxed), "");
    EXPECT_TRUE(atomic_load_explicit(&b, memory_order_relaxed), "");
#endif

    END_TEST;
}

static bool pointers(void) {
    BEGIN_TEST;

    // no fetch_add/fetch_sub: gcc's <stdatomic.h> adds bytes to an _Atomic
    // pointer where C11 and clang add elements (see docs/atomics.md)
    uint32_t array[4];
    _Atomic(uint32_t *) p = &array[0];
    EXPECT_EQ(&array[0], atomic_exchange_explicit(&p, &array[2], memory_order_acq_rel), "");
    EXPECT_EQ(&array[2], atomic_load_explicit(&p, memory_order_acquire), "");

    uint32_t *expected = &array[2];
    EXPECT_TRUE(atomic_compare_exchange_strong_explicit(&p, &expected, &array[3],
                                                        memory_order_acq_rel,
                                                        memory_order_acquire), "");
    EXPECT_EQ(&array[3], atomic_load_explicit(&p, memory_order_relaxed), "");

    END_TEST;
}

static bool flag(void) {
    BEGIN_TEST;

    atomic_flag f = ATOMIC_FLAG_INIT;
    EXPECT_FALSE(atomic_flag_test_and_set_explicit(&f, memory_order_acquire), "");
    EXPECT_TRUE(atomic_flag_test_and_set_explicit(&f, memory_order_acquire), "");
    atomic_flag_clear_explicit(&f, memory_order_release);
    EXPECT_FALSE(atomic_flag_test_and_set(&f), "");

    atomic_thread_fence(memory_order_seq_cst);
    atomic_signal_fence(memory_order_seq_cst);

    END_TEST;
}

BEGIN_TEST_CASE(stdatomic_tests)
RUN_TEST(load_store)
RUN_TEST(fetch_ops)
RUN_TEST(exchange)
RUN_TEST(small_sizes)
RUN_TEST(pointers)
RUN_TEST(flag)
END_TEST_CASE(stdatomic_tests)
