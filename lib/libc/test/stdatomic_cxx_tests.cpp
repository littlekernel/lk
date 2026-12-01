//
// Copyright (c) 2026 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

// <stdatomic.h> from C++: the _Atomic(T) mapping onto std::atomic, checked
// against the C compiler's layout of the same struct, and updates crossing
// between the two languages.

#include <lib/unittest.h>
#include <stdatomic.h>
#include <stddef.h>

#include "stdatomic_shared.h"

namespace {

bool layout_matches_c() {
    BEGIN_TEST;

    size_t c[STDATOMIC_SHARED_LAYOUT_COUNT];
    stdatomic_shared_c_layout(c);

    EXPECT_EQ(c[0], sizeof(stdatomic_shared), "sizeof");
    EXPECT_EQ(c[1], alignof(stdatomic_shared), "alignof");
#if STDATOMIC_TEST_SUBWORD
    EXPECT_EQ(c[2], offsetof(stdatomic_shared, u8), "u8");
    EXPECT_EQ(c[3], offsetof(stdatomic_shared, u16), "u16");
#endif
    EXPECT_EQ(c[4], offsetof(stdatomic_shared, i), "i");
    EXPECT_EQ(c[5], offsetof(stdatomic_shared, l), "l");
    EXPECT_EQ(c[6], offsetof(stdatomic_shared, p), "p");

    END_TEST;
}

bool updates_cross_languages() {
    BEGIN_TEST;

    stdatomic_shared s;
#if STDATOMIC_TEST_SUBWORD
    atomic_init(&s.u8, 0xff);
    atomic_init(&s.u16, 0x1234);
#endif
    atomic_init(&s.i, -1);
    atomic_init(&s.l, 41);
    atomic_init(&s.p, nullptr);

    stdatomic_shared_c_update(&s);

#if STDATOMIC_TEST_SUBWORD
    EXPECT_EQ(0, atomic_load_explicit(&s.u8, memory_order_relaxed), "");
    EXPECT_EQ(0x1235, atomic_load_explicit(&s.u16, memory_order_relaxed), "");
#endif
    EXPECT_EQ(0, atomic_load_explicit(&s.i, memory_order_relaxed), "");
    EXPECT_EQ(42, atomic_load_explicit(&s.l, memory_order_relaxed), "");
    EXPECT_EQ(static_cast<void *>(&s.pad0), atomic_load_explicit(&s.p, memory_order_acquire), "");

#if STDATOMIC_TEST_SUBWORD
    // the free functions take a non-deduced value argument, so an int
    // literal works on any member type, as it does in C
    atomic_fetch_add_explicit(&s.u16, 1, memory_order_relaxed);
    atomic_fetch_or_explicit(&s.u8, 0x80, memory_order_relaxed);
    EXPECT_EQ(0x1236, atomic_load_explicit(&s.u16, memory_order_relaxed), "");
    EXPECT_EQ(0x80, atomic_load_explicit(&s.u8, memory_order_relaxed), "");
#endif
    int expected = 0;
    EXPECT_TRUE(atomic_compare_exchange_strong_explicit(&s.i, &expected, 7,
                                                        memory_order_acq_rel,
                                                        memory_order_acquire), "");
    EXPECT_EQ(7, s.i.load(), "_Atomic(T) is std::atomic<T> in C++");

    END_TEST;
}

} // namespace

BEGIN_TEST_CASE(stdatomic_cxx_tests)
RUN_TEST(layout_matches_c)
RUN_TEST(updates_cross_languages)
END_TEST_CASE(stdatomic_cxx_tests)
