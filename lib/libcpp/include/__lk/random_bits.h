//
// Copyright (c) 2026 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT
#pragma once

#include <limits>
#include <type_traits>

// Internal support header for LK's freestanding C++ standard library subset.
//
// Uniform integers out of any uniform random bit generator, shared by <random>
// (std::uniform_int_distribution) and <algorithm> (std::shuffle).

namespace std {

namespace internal {

// A value in [0, range], all equally likely. U is unsigned and at least as wide as unsigned int.
template <typename U, typename Gen>
constexpr U random_upto(Gen &gen, U range) {
    using G = typename Gen::result_type;
    static_assert(is_unsigned<G>::value && is_unsigned<U>::value, "needs an unsigned type");
    using C = conditional_t<(sizeof(G) > sizeof(U)), G, U>;

    constexpr C gen_min = Gen::min();
    constexpr C gen_range = C(Gen::max()) - gen_min;

    if (range == gen_range) {
        return U(C(gen()) - gen_min);
    }

    if (range < gen_range) {
        // Cut the output of the generator into range + 1 slices of the same size, and try again
        // when it lands in what is left over at the end.
        const C slices = C(range) + 1;
        const C slice_size = gen_range / slices;
        const C end = slices * slice_size;
        C val = 0;
        do {
            val = C(gen()) - gen_min;
        } while (val >= end);
        return U(val / slice_size);
    }

    // One call is not enough. Take the output as the lowest digit of a number in base
    // gen_range + 1, and get the digits above it the same way.
    if constexpr (gen_range < numeric_limits<C>::max()) {
        constexpr C base = gen_range + 1;
        for (;;) {
            const C high = base * random_upto<U>(gen, U(C(range) / base));
            const C val = high + (C(gen()) - gen_min);
            if (val >= high && val <= range) { // the first test catches a wrap
                return U(val);
            }
        }
    }
    return 0; // unreachable
}

} // namespace internal

} // namespace std

// vim: syntax=cpp
