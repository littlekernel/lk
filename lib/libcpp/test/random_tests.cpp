//
// Copyright (c) 2026 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

// Tests for lib/libcpp's <random>, and the parts of <algorithm> and <cstdlib> that go with it.

#include <algorithm>
#include <cstdlib>
#include <lib/unittest.h>
#include <limits>
#include <memory>
#include <new>
#include <random>
#include <stdint.h>

namespace {

// Hands out a fixed list of values, to see exactly what is done with them.
template <typename T, T MIN, T MAX>
struct Scripted {
    using result_type = T;
    static constexpr T min() { return MIN; }
    static constexpr T max() { return MAX; }
    constexpr T operator()() { return vals[pos++]; }

    T vals[8];
    size_t pos = 0;
};

using Bits32 = Scripted<uint32_t, 0, UINT32_MAX>;
using Bits64 = Scripted<uint64_t, 0, UINT64_MAX>;
using Digit = Scripted<uint32_t, 1, 10>; // ten values, not starting at 0

template <typename T, typename Gen>
constexpr T draw(Gen gen, T a, T b) {
    return std::uniform_int_distribution<T>(a, b)(gen);
}

// the same range as the generator: passed through
static_assert(draw<uint32_t>(Bits32{{0x12345678}}, 0, UINT32_MAX) == 0x12345678);
static_assert(draw<int32_t>(Bits32{{0}}, INT32_MIN, INT32_MAX) == INT32_MIN);
static_assert(draw<int32_t>(Bits32{{UINT32_MAX}}, INT32_MIN, INT32_MAX) == INT32_MAX);

// a smaller range: slices of the generator's, and another try past the last whole one
static_assert(draw<int>(Bits32{{0}}, -1, 1) == -1);
static_assert(draw<int>(Bits32{{0x80000000}}, -1, 1) == 0);
static_assert(draw<int>(Bits32{{UINT32_MAX, UINT32_MAX - 1}}, -1, 1) == 1);
static_assert(draw<int>(Bits64{{UINT64_MAX / 4}}, 0, 9) == 2, "generator wider than the result");
static_assert(draw<short>(Bits32{{0}}, -32768, 32767) == -32768);

// a larger range: several calls make up the digits of one value
static_assert(draw<uint64_t>(Bits32{{0x11111111, 0x22222222}}, 0, UINT64_MAX) ==
              0x1111111122222222);
static_assert(draw<uint32_t>(Digit{{5, 3}}, 0, 99) == 42);
static_assert(draw<uint32_t>(Digit{{10, 10, 1, 8}}, 0, 98) == 7, "99 is out of range");

// one bit at a time
struct Bits1 {
    using result_type = uint8_t;
    static constexpr uint8_t min() { return 0; }
    static constexpr uint8_t max() { return 1; }
    constexpr uint8_t operator()() {
        const uint8_t bit = vals >> 63;
        vals = (vals << 1) | bit;
        calls++;
        return bit;
    }

    uint64_t vals;
    uint calls = 0;
};
static_assert(draw<uint64_t>(Bits1{0xfedcba9876543210}, 0, UINT64_MAX) == 0xfedcba9876543210);
static_assert(draw<int>(Bits1{0xb600000000000000}, 0, 9) == 6, "11 is out of range, 6 is next");

// a range of one value
static_assert(draw<int>(Bits32{{77}}, 5, 5) == 5);

static_assert(std::minstd_rand::min() == 1 && std::minstd_rand::max() == 2147483646);
static_assert(std::mt19937::min() == 0 && std::mt19937::max() == UINT32_MAX);
static_assert(std::mt19937_64::max() == UINT64_MAX);
static_assert(std::minstd_rand(0) == std::minstd_rand(1), "0 is not a usable state");
static_assert(std::minstd_rand(1) != std::minstd_rand(2));

// An engine of a type narrower than int, with constants that take the seeding past the range of an
// int. Being a constant expression rules out undefined behavior.
using Mt16 = std::mersenne_twister_engine<uint16_t, 16, 4, 2, 8, 0x9908, 5, 0xffff, 3, 0x9d2c, 7,
                                          0xefc6, 9, 65535>;
// Tempering shifts of the whole word, for one step and for all of them
using MtShift1 = std::mersenne_twister_engine<uint32_t, 32, 4, 2, 3, 9, 32, 15, 3, 1, 3, 3, 1, 15>;
using MtShift4 = std::mersenne_twister_engine<uint32_t, 32, 4, 2, 8, 0x9908b0df, 32, 0xffffffff, 32,
                                              0xffffffff, 32, 0xffffffff, 32, 1812433253>;
template <typename Engine>
constexpr typename Engine::result_type mt_output(typename Engine::result_type seed, uint skip) {
    Engine engine(seed);
    engine.discard(skip);
    return engine();
}
static_assert(mt_output<Mt16>(65535, 0) == 0xdaf1);
static_assert(mt_output<Mt16>(65535, 1) == 0x5c96);
static_assert(mt_output<Mt16>(65535, 7) == 0x443e);
static_assert(mt_output<MtShift1>(5489, 0) == 0x1bbbb7);
static_assert(mt_output<MtShift1>(5489, 7) == 0x13908c2);
static_assert(mt_output<MtShift4>(5489, 0) == 0xaf25fa5e);
static_assert(mt_output<MtShift4>(5489, 7) == 0x6c07cec3);

// The rest runs on the target, and is too much code for a small flash.
#if !LK_EMBEDDED

// The standard specifies the 10000th output of a default constructed engine.
template <typename Engine>
typename Engine::result_type output_10000() {
    std::unique_ptr<Engine> engine(new (std::nothrow) Engine);
    if (!engine) {
        return 0;
    }
    engine->discard(9999);
    return (*engine)();
}

bool engine_vectors() {
    BEGIN_TEST;

    EXPECT_EQ(1043618065U, output_10000<std::minstd_rand0>(), "minstd_rand0");
    EXPECT_EQ(399268537U, output_10000<std::minstd_rand>(), "minstd_rand");
    EXPECT_EQ(4123659995U, output_10000<std::mt19937>(), "mt19937");
    EXPECT_EQ(9981545732273789042ULL, output_10000<std::mt19937_64>(), "mt19937_64");

    END_TEST;
}

bool mersenne_equality() {
    BEGIN_TEST;

    std::unique_ptr<std::mt19937> a(new (std::nothrow) std::mt19937(1));
    std::unique_ptr<std::mt19937> b(new (std::nothrow) std::mt19937(1));
    ASSERT_TRUE(a && b, "alloc");
    EXPECT_TRUE(*a == *b, "same seed");
    (*a)();
    EXPECT_TRUE(*a != *b, "one step apart");
    (*b)();
    EXPECT_TRUE(*a == *b, "caught up");
    a->seed(2);
    b->seed(3);
    EXPECT_TRUE(*a != *b, "different seeds");

    END_TEST;
}

bool uniform_int_values() {
    BEGIN_TEST;

    std::minstd_rand gen(1234);

    uint seen = 0;
    std::uniform_int_distribution<int> small(-3, 3);
    for (uint i = 0; i < 300; i++) {
        const int val = small(gen);
        ASSERT_TRUE(val >= -3 && val <= 3, "out of range");
        seen |= 1U << (val + 3);
    }
    EXPECT_EQ(0x7fU, seen, "value never returned");

    // wider than the generator: the top and bottom of the range have to be reached
    uint64_t ones = 0, zeros = 0;
    std::uniform_int_distribution<uint64_t> wide;
    EXPECT_EQ(UINT64_MAX >> 1, (std::uniform_int_distribution<int64_t>().max() + uint64_t(0)), "");
    for (uint i = 0; i < 200; i++) {
        const uint64_t val = wide(gen);
        ones |= val;
        zeros |= ~val;
    }
    EXPECT_EQ(UINT64_MAX, ones, "ones");
    EXPECT_EQ(UINT64_MAX, zeros, "zeros");

    END_TEST;
}

// The most calls a value can take, on what may be a very small stack
bool uniform_int_one_bit() {
    BEGIN_TEST;

    Bits1 gen{0xfedcba9876543210};
    std::uniform_int_distribution<uint64_t> wide;
    EXPECT_EQ(0xfedcba9876543210, wide(gen), "value");
    EXPECT_EQ(64U, gen.calls, "calls");

    END_TEST;
}

bool random_device_varies() {
    BEGIN_TEST;

    std::random_device dev;
    const uint32_t a[4] = {dev(), dev(), dev(), dev()};
    const uint32_t b[4] = {dev(), dev(), dev(), dev()};
    EXPECT_FALSE(std::equal(a, a + 4, b), "repeated output");

    END_TEST;
}

bool shuffle_permutes() {
    BEGIN_TEST;

    // A scripted generator picks elements 0, 1 and 0 of the 4, 3 and 2 that are left.
    int fixed[4] = {1, 2, 3, 4};
    std::shuffle(fixed, fixed + 4, Bits32{{0, 0x60000000, 0}});
    EXPECT_EQ(3, fixed[0], "");
    EXPECT_EQ(4, fixed[1], "");
    EXPECT_EQ(2, fixed[2], "");
    EXPECT_EQ(1, fixed[3], "");

    // every order of three, and nothing lost
    std::minstd_rand gen(99);
    uint seen = 0;
    for (uint i = 0; i < 200; i++) {
        int vals[3] = {0, 1, 2};
        std::shuffle(vals, vals + 3, gen);
        ASSERT_EQ(3, vals[0] + vals[1] + vals[2], "element lost");
        ASSERT_TRUE(vals[0] != vals[1] && vals[1] != vals[2], "element repeated");
        seen |= 1U << (vals[0] * 3 + vals[1]);
    }
    EXPECT_EQ(6, __builtin_popcount(seen), "order never returned");

    int one[1] = {7};
    std::shuffle(one, one, gen);
    std::shuffle(one, one + 1, gen);
    EXPECT_EQ(7, one[0], "nothing to do");

    END_TEST;
}

bool cstdlib_rand() {
    BEGIN_TEST;

    std::srand(5);
    const int val = std::rand();
    EXPECT_TRUE(val >= 0 && val <= RAND_MAX, "range");
    std::srand(5);
    EXPECT_EQ(val, std::rand(), "same seed");
    std::srand(std::random_device{}());

    END_TEST;
}

BEGIN_TEST_CASE(libcpp_random_tests)
RUN_TEST(engine_vectors)
RUN_TEST(mersenne_equality)
RUN_TEST(uniform_int_values)
RUN_TEST(uniform_int_one_bit)
RUN_TEST(random_device_varies)
RUN_TEST(shuffle_permutes)
RUN_TEST(cstdlib_rand)
END_TEST_CASE(libcpp_random_tests)

#endif // !LK_EMBEDDED

} // namespace
