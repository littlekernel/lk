//
// Copyright (c) 2026 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT

// Tests for the parts of lib/libcpp's <random> that need floating point. They are too
// much code for a small flash.

#if !WITH_NO_FP && !LK_EMBEDDED

#include <lib/unittest.h>
#include <random>
#include <stdint.h>

namespace {

// Always the same value, at either end of a generator's range
template <uint32_t VALUE>
struct Fixed {
    using result_type = uint32_t;
    static constexpr uint32_t min() { return 0; }
    static constexpr uint32_t max() { return UINT32_MAX; }
    uint32_t operator()() {
        calls++;
        return VALUE;
    }
    uint calls = 0;
};

bool canonical_limits() {
    BEGIN_TEST;

    Fixed<0> zero;
    EXPECT_TRUE((std::generate_canonical<double, 53>(zero)) == 0.0, "smallest");
    EXPECT_EQ(2U, zero.calls, "calls for 53 bits");
    EXPECT_TRUE((std::generate_canonical<float, 24>(zero)) == 0.0f, "smallest");
    EXPECT_EQ(3U, zero.calls, "calls for 24 bits");

    // rounds up to 1 unless something is done about it
    Fixed<UINT32_MAX> one;
    EXPECT_TRUE((std::generate_canonical<float, 24>(one)) < 1.0f, "largest float");
    EXPECT_TRUE((std::generate_canonical<double, 53>(one)) < 1.0, "largest double");

    END_TEST;
}

// The largest value a few times, and then the smallest
struct Falling {
    using result_type = uint32_t;
    static constexpr uint32_t min() { return 0; }
    static constexpr uint32_t max() { return UINT32_MAX; }
    uint32_t operator()() { return calls++ < 6 ? UINT32_MAX : 0; }
    uint calls = 0;
};

bool uniform_real_limits() {
    BEGIN_TEST;

    // The largest number below 1 plus 1 rounds to 2, which is outside of [1, 2).
    Falling gen;
    EXPECT_TRUE(std::uniform_real_distribution<double>(1.0, 2.0)(gen) == 1.0, "double");
    EXPECT_EQ(8U, gen.calls, "tries for a double");
    gen.calls = 0;
    EXPECT_TRUE(std::uniform_real_distribution<float>(1.0f, 2.0f)(gen) == 1.0f, "float");

    // nothing else to return
    EXPECT_TRUE(std::uniform_real_distribution<double>(3.0, 3.0)(gen) == 3.0, "a == b");

    END_TEST;
}

bool uniform_real_values() {
    BEGIN_TEST;

    std::minstd_rand gen(42);
    std::uniform_real_distribution<double> dist(-2.0, 6.0);
    double sum = 0;
    for (uint i = 0; i < 1000; i++) {
        const double val = dist(gen);
        ASSERT_TRUE(val >= -2.0 && val < 6.0, "out of range");
        sum += val;
    }
    // a mean of 2 with a standard deviation of 0.073
    EXPECT_TRUE(sum / 1000 > 1.5 && sum / 1000 < 2.5, "mean");

    END_TEST;
}

bool bernoulli_values() {
    BEGIN_TEST;

    std::minstd_rand gen(42);
    std::bernoulli_distribution never(0.0), always(1.0), quarter(0.25);
    uint count = 0;
    for (uint i = 0; i < 1000; i++) {
        ASSERT_FALSE(never(gen), "p = 0");
        ASSERT_TRUE(always(gen), "p = 1");
        count += quarter(gen);
    }
    // a mean of 250 with a standard deviation of 14
    EXPECT_TRUE(count > 150 && count < 350, "p = 0.25");

    END_TEST;
}

bool device_entropy() {
    BEGIN_TEST;

    EXPECT_TRUE(std::random_device{}.entropy() == (rand_is_seeded() ? 32.0 : 0.0), "");

    END_TEST;
}

BEGIN_TEST_CASE(libcpp_random_float_tests)
RUN_TEST(canonical_limits)
RUN_TEST(uniform_real_limits)
RUN_TEST(uniform_real_values)
RUN_TEST(bernoulli_values)
RUN_TEST(device_entropy)
END_TEST_CASE(libcpp_random_float_tests)

} // namespace

#endif // !WITH_NO_FP && !LK_EMBEDDED
