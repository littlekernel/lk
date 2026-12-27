/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>
#include <stdint.h>

/* The two generators rand.c is built from, shared with the unit tests. */

__BEGIN_CDECLS

/* The ChaCha20 block function of RFC 8439, on words. counter_nonce is words 12 to 15 of the
 * initial state: the block counter followed by the nonce. */
void rand_chacha20_block(const uint32_t key[8], const uint32_t counter_nonce[4], uint32_t out[16]);

/* One step of xoshiro128++ 1.0 by Blackman and Vigna (https://prng.di.unimi.it/). The state must
 * not be all zero. */
static inline uint32_t rand_xoshiro128pp(uint32_t s[4]) {
    const uint32_t sum = s[0] + s[3];
    const uint32_t result = ((sum << 7) | (sum >> 25)) + s[0];
    const uint32_t t = s[1] << 9;

    s[2] ^= s[0];
    s[3] ^= s[1];
    s[1] ^= s[2];
    s[0] ^= s[3];
    s[2] ^= t;
    s[3] = (s[3] << 11) | (s[3] >> 21);

    return result;
}

__END_CDECLS
