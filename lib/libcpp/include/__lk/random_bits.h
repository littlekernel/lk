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

// A value in [0, range], all equally likely, where range is no more than that of the generator.
template <typename C, typename Gen>
constexpr C random_from_range(Gen &gen, C range) {
    constexpr C gen_min = Gen::min();
    constexpr C gen_range = C(Gen::max()) - gen_min;

    if (range == gen_range) {
        return C(gen()) - gen_min;
    }

    // Cut the output of the generator into range + 1 slices of the same size, and try again when
    // it lands in what is left over at the end.
    const C slices = range + 1;
    const C slice_size = gen_range / slices;
    const C end = slices * slice_size;
    C val = 0;
    do {
        val = C(gen()) - gen_min;
    } while (val >= end);
    return val / slice_size;
}

// The same for any range. U is unsigned and at least as wide as unsigned int.
template <typename U, typename Gen>
constexpr U random_upto(Gen &gen, U range) {
    using G = typename Gen::result_type;
    static_assert(is_unsigned<G>::value && is_unsigned<U>::value, "needs an unsigned type");
    static_assert(Gen::min() < Gen::max(), "needs a generator with more than one value");
    using C = conditional_t<(sizeof(G) > sizeof(U)), G, U>;

    constexpr C gen_min = Gen::min();
    constexpr C gen_range = C(Gen::max()) - gen_min;

    if (C(range) <= gen_range) {
        return U(random_from_range<C>(gen, range));
    }

    // One call is not enough. Make up a number in base gen_range + 1 with a digit from each call,
    // as many as range has. The first one goes no higher than that of range, so at least half of
    // these numbers are in range.
    if constexpr (gen_range < numeric_limits<C>::max()) {
        constexpr C base = gen_range + 1;
        C place = base; // what the first digit counts for
        while (C(range) / place >= base) {
            place *= base;
        }
        for (;;) {
            const C high = random_from_range<C>(gen, C(range) / place) * place;
            C low = 0;
            for (C left = place; left > 1; left /= base) {
                low = low * base + (C(gen()) - gen_min);
            }
            if (low <= C(range) - high) {
                return U(high + low);
            }
        }
    }
    return 0; // unreachable
}

} // namespace internal

} // namespace std

// vim: syntax=cpp
