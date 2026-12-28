/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <arch/ops.h>
#include <arch/random.h>
#include <errno.h>
#include <kernel/mp.h>
#include <kernel/thread.h>
#include <lib/unittest.h>
#include <lk/err.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../rand_priv.h"

// RFC 8439 section 2.3.2
static bool chacha20_block_vector(void) {
    BEGIN_TEST;

    static const uint32_t key[8] = {
        0x03020100, 0x07060504, 0x0b0a0908, 0x0f0e0d0c,
        0x13121110, 0x17161514, 0x1b1a1918, 0x1f1e1d1c,
    };
    static const uint32_t counter_nonce[4] = { 1, 0x09000000, 0x4a000000, 0 };
    static const uint32_t expected[16] = {
        0xe4e7f110, 0x15593bd1, 0x1fdd0f50, 0xc47120a3, 0xc7f4d1c7, 0x0368c033,
        0x9aaa2204, 0x4e6cd4c3, 0x466482d2, 0x09aa9f07, 0x05d7c214, 0xa2028bd9,
        0xd19c12b5, 0xb94e16de, 0xe883d0cb, 0x4e3c50a2,
    };

    uint32_t out[16];
    rand_chacha20_block(key, counter_nonce, out);
    for (uint i = 0; i < countof(expected); i++) {
        EXPECT_EQ(expected[i], out[i], "keystream word");
    }

    END_TEST;
}

// The output of the authors' reference code for this state
static bool xoshiro128pp_vector(void) {
    BEGIN_TEST;

    static const uint32_t expected[] = {
        641, 1573767, 3222811527, 3517856514, 836907274,
        4247214768, 3867114732, 1355841295, 495546011, 621204420,
    };

    uint32_t state[4] = { 1, 2, 3, 4 };
    for (uint i = 0; i < countof(expected); i++) {
        EXPECT_EQ(expected[i], rand_xoshiro128pp(state), "output");
    }

    END_TEST;
}

static bool srand_repeats(void) {
    BEGIN_TEST;

    int first[16];
    srand(1);
    for (uint i = 0; i < countof(first); i++) {
        first[i] = rand();
    }

    // random() is the same sequence, and nothing but the seed goes into it
    srandom(1);
    const uint32_t noise = arc4random();
    rand_add_entropy(&noise, sizeof(noise));
    for (uint i = 0; i < countof(first); i++) {
        EXPECT_EQ((long)first[i], random(), "same seed");
    }

    uint same = 0;
    srand(2);
    for (uint i = 0; i < countof(first); i++) {
        same += rand() == first[i];
    }
    EXPECT_LT(same, countof(first), "different seed");

    // leave the sequence unpredictable for whatever runs next
    srand(arc4random());

    END_TEST;
}

static bool rand_range(void) {
    BEGIN_TEST;

    // every bit up to RAND_MAX has to be seen in both states, and none above it
    uint32_t ones = 0, zeros = 0;
    for (uint i = 0; i < 1000; i++) {
        const int val = rand();
        ASSERT_GE(val, 0, "negative");
        ones |= (uint32_t)val;
        zeros |= ~(uint32_t)val;
    }
    EXPECT_EQ((uint32_t)RAND_MAX, ones, "ones");
    EXPECT_EQ(UINT32_MAX, zeros, "zeros");

    END_TEST;
}

static bool rand_r_private_state(void) {
    BEGIN_TEST;

    uint a = 0, b = 0;
    uint32_t ones = 0, zeros = 0;
    for (uint i = 0; i < 1000; i++) {
        const int val = rand_r(&a);
        rand(); // must not disturb it
        ASSERT_EQ(val, rand_r(&b), "same seed");
        ones |= (uint32_t)val;
        zeros |= ~(uint32_t)val;
    }
    EXPECT_EQ((uint32_t)RAND_MAX, ones, "ones");
    EXPECT_EQ(UINT32_MAX, zeros, "zeros");

    END_TEST;
}

static bool arc4random_ignores_srand(void) {
    BEGIN_TEST;

    uint32_t a[4], b[4];
    srand(1);
    arc4random_buf(a, sizeof(a));
    srand(1);
    arc4random_buf(b, sizeof(b));
    EXPECT_NE(0, memcmp(a, b, sizeof(a)), "repeated output");
    srand(arc4random());

    END_TEST;
}

static bool arc4random_buf_lengths(void) {
    BEGIN_TEST;

    // lengths on either side of the block the generator works in, at every alignment
    uint8_t buf[80];
    for (size_t len = 0; len <= 70; len++) {
        const size_t offset = 1 + len % 8;
        uint8_t ones = 0;

        // a byte that is always 0 would mean the end was not written
        for (uint pass = 0; pass < 8; pass++) {
            memset(buf, 0, sizeof(buf));
            arc4random_buf(buf + offset, len);
            ASSERT_EQ(0, buf[offset - 1], "wrote before the buffer");
            ASSERT_EQ(0, buf[offset + len], "wrote past the buffer");
            if (len > 0) {
                ones |= buf[offset + len - 1];
            }
        }
        ASSERT_TRUE(len == 0 || ones != 0, "last byte not written");
    }

    END_TEST;
}

static bool arc4random_bit_balance(void) {
    BEGIN_TEST;

    uint count = 0;
    for (uint i = 0; i < 256; i++) {
        count += (uint)__builtin_popcount(arc4random());
    }
    // 8192 bits: a mean of 4096 with a standard deviation of 45
    EXPECT_GT(count, 4096U - 10 * 45, "too few ones");
    EXPECT_LT(count, 4096U + 10 * 45, "too many ones");

    END_TEST;
}

static bool arc4random_uniform_range(void) {
    BEGIN_TEST;

    EXPECT_EQ(0U, arc4random_uniform(0), "bound 0");
    EXPECT_EQ(0U, arc4random_uniform(1), "bound 1");

    for (uint32_t bound = 2; bound <= 9; bound++) {
        uint32_t seen = 0;
        for (uint i = 0; i < 300; i++) {
            const uint32_t val = arc4random_uniform(bound);
            ASSERT_LT(val, bound, "out of range");
            seen |= 1U << val;
        }
        EXPECT_EQ((1U << bound) - 1, seen, "value never returned");
    }

    // rejects almost half of the raw values
    for (uint i = 0; i < 50; i++) {
        ASSERT_LT(arc4random_uniform(0x80000001), 0x80000001, "out of range");
    }

    END_TEST;
}

static bool only_full_seed_counts(void) {
    BEGIN_TEST;

    // This can't try a full seed: it would leave a system without entropy claiming to have some.
    static const uint8_t data[RAND_SEED_SIZE * 2];
    const bool seeded = rand_is_seeded();
    rand_add_entropy(data, sizeof(data));
    EXPECT_EQ(seeded, rand_is_seeded(), "after rand_add_entropy");
    rand_add_seed(data, RAND_SEED_SIZE - 1);
    EXPECT_EQ(seeded, rand_is_seeded(), "after a short rand_add_seed");
    rand_add_seed(data, 0);
    EXPECT_EQ(seeded, rand_is_seeded(), "after an empty rand_add_seed");

    unittest_printf(" (%sseeded) ", seeded ? "" : "not ");

    END_TEST;
}

static bool getentropy_errors(void) {
    BEGIN_TEST;

    uint8_t buf[16] = { 0 };
    static const uint8_t zero[16];

    errno = 0;
    EXPECT_EQ(-1, getentropy(buf, GETENTROPY_MAX + 1), "too long");
    EXPECT_EQ(EINVAL, errno, "too long");

    errno = 0;
    if (rand_is_seeded()) {
        EXPECT_EQ(0, getentropy(buf, sizeof(buf)), "seeded");
        EXPECT_NE(0, memcmp(buf, zero, sizeof(buf)), "nothing returned");
    } else {
        EXPECT_EQ(-1, getentropy(buf, sizeof(buf)), "not seeded");
        EXPECT_EQ(ENOSYS, errno, "not seeded");
        EXPECT_EQ(0, memcmp(buf, zero, sizeof(buf)), "output without a seed");
    }

    END_TEST;
}

static bool cpu_random_seed_varies(void) {
    BEGIN_TEST;

    ulong vals[4];
    for (uint i = 0; i < countof(vals); i++) {
        const status_t err = arch_random_seed(&vals[i]);
        if (err < 0) {
            ASSERT_TRUE(err == ERR_NOT_SUPPORTED || err == ERR_NOT_READY, "error");
            unittest_printf(" (not available) ");
            return true;
        }
    }
    EXPECT_NE(0, memcmp(&vals[0], &vals[2], 2 * sizeof(ulong)), "stuck");

    END_TEST;
}

// Enough output for the generator to go back to the cpu's own instruction, if there is one.
static int read_random_thread(void *arg) {
    uint32_t buf[16] = { 0 };
    arc4random_buf(buf, sizeof(buf));
    uint32_t any = 0;
    for (uint i = 0; i < countof(buf); i++) {
        any |= buf[i];
    }
    return any != 0 ? (int)arch_curr_cpu_num() : -1;
}

// The cpus don't have to be the same, or be set up the same.
static bool arc4random_on_every_cpu(void) {
    BEGIN_TEST;

    for (uint cpu = 0; cpu < SMP_MAX_CPUS; cpu++) {
        if (!mp_is_cpu_active(cpu)) {
            continue;
        }
        thread_t *t = thread_create("random", &read_random_thread, NULL, DEFAULT_PRIORITY,
                                    DEFAULT_STACK_SIZE);
        ASSERT_NONNULL(t, "thread_create");
        thread_set_pinned_cpu(t, cpu);
        thread_resume(t);
        int ret = -1;
        ASSERT_EQ(NO_ERROR, thread_join(t, &ret, INFINITE_TIME), "join");
        EXPECT_EQ((int)cpu, ret, "cpu");
    }

    END_TEST;
}

BEGIN_TEST_CASE(rand_tests)
RUN_TEST(chacha20_block_vector)
RUN_TEST(xoshiro128pp_vector)
RUN_TEST(srand_repeats)
RUN_TEST(rand_range)
RUN_TEST(rand_r_private_state)
RUN_TEST(arc4random_ignores_srand)
RUN_TEST(arc4random_buf_lengths)
RUN_TEST(arc4random_bit_balance)
RUN_TEST(arc4random_uniform_range)
RUN_TEST(only_full_seed_counts)
RUN_TEST(getentropy_errors)
RUN_TEST(cpu_random_seed_varies)
RUN_TEST(arc4random_on_every_cpu)
END_TEST_CASE(rand_tests)
