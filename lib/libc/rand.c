/*
 * Copyright (c) 2008-2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <arch/ops.h>
#include <arch/random.h>
#include <errno.h>
#include <kernel/spinlock.h>
#include <lk/compiler.h>
#include <platform/time.h>
#include <rand.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "rand_priv.h"

/*
 * Two generators.
 *
 * The pool is a ChaCha20 key that all entropy is hashed into and that arc4random() output is
 * generated from. Every block generated replaces the key with half of itself ("fast key erasure"),
 * so a copy of the state says nothing about earlier output. Time and a word from the cpu's own
 * random number generator go into every block too, so the state picks up what little entropy there
 * is on a system that never gets a proper seed.
 *
 * The prng behind rand() is xoshiro128++: 16 bytes of state and no multiplies, which keeps rand()
 * cheap on the smallest cores. It takes its seed from the pool, and a new one whenever entropy
 * arrives, until srand() is called.
 *
 * Nothing here runs until the first call, so an image that uses no random numbers has none of this
 * in it.
 */
static struct {
    spin_lock_t lock;

    uint32_t key[8];
    uint32_t out[8];   // the other half of the last block, unread bytes at the end
    size_t out_avail;  // in bytes
    bool seeded;       // had a full seed
    bool cpu_seeded;   // had one from arch_random_seed(), or found that it doesn't work

    uint32_t prng[4];
    bool prng_valid;   // cleared to take a new seed from the pool on the next call
    bool prng_user;    // srand() was called, leave the state alone
} rng = {
    .lock = SPIN_LOCK_INITIAL_VALUE,
};

STATIC_ASSERT(sizeof(rng.key) == RAND_SEED_SIZE);

// A memset of something that is about to go away, which the compiler has to keep.
static void wipe(void *ptr, size_t len) {
    memset(ptr, 0, len);
    __asm__ volatile("" :: "r"(ptr) : "memory");
}

static uint32_t rotl(uint32_t x, uint n) {
    return (x << n) | (x >> (32 - n));
}

static void quarter_round(uint32_t *x, uint a, uint b, uint c, uint d) {
    x[a] += x[b];
    x[d] = rotl(x[d] ^ x[a], 16);
    x[c] += x[d];
    x[b] = rotl(x[b] ^ x[c], 12);
    x[a] += x[b];
    x[d] = rotl(x[d] ^ x[a], 8);
    x[c] += x[d];
    x[b] = rotl(x[b] ^ x[c], 7);
}

void rand_chacha20_block(const uint32_t key[8], const uint32_t counter_nonce[4], uint32_t out[16]) {
    uint32_t in[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574 };

    memcpy(&in[4], key, 8 * sizeof(uint32_t));
    memcpy(&in[12], counter_nonce, 4 * sizeof(uint32_t));
    memcpy(out, in, sizeof(in));

    // The indexes are computed so there is one copy of the quarter round in the image, not eight.
    for (uint round = 0; round < 20; round++) {
        const uint diag = round & 1; // odd rounds work on the diagonals
        for (uint i = 0; i < 4; i++) {
            quarter_round(out, i, 4 + ((i + diag) & 3), 8 + ((i + 2 * diag) & 3),
                          12 + ((i + 3 * diag) & 3));
        }
    }

    for (uint i = 0; i < 16; i++) {
        out[i] += in[i];
    }
    wipe(in, sizeof(in));
}

// Replace the key and refill the output from the next block.
static void pool_step(const uint32_t counter_nonce[4]) {
    uint32_t block[16];

    rand_chacha20_block(rng.key, counter_nonce, block);
    memcpy(rng.key, block, sizeof(rng.key));
    memcpy(rng.out, &block[8], sizeof(rng.out));
    rng.out_avail = sizeof(rng.out);
    wipe(block, sizeof(block));
}

static void pool_mix(const void *buf, size_t len, bool full_seed) {
    const uint8_t *ptr = buf;

    while (len > 0) {
        uint32_t chunk[8] = { 0 };
        const size_t n = MIN(len, sizeof(chunk));
        memcpy(chunk, ptr, n);
        for (uint i = 0; i < countof(chunk); i++) {
            rng.key[i] ^= chunk[i];
        }
        wipe(chunk, sizeof(chunk));

        const uint32_t counter_nonce[4] = { n };
        pool_step(counter_nonce);
        ptr += n;
        len -= n;
    }

    // Output depends on nothing but the data so far, which may be the same on every boot. Drop
    // it, so the next read generates a block with the time in it.
    wipe(rng.out, sizeof(rng.out));
    rng.out_avail = 0;

    rng.seeded |= full_seed;
    if (!rng.prng_user) {
        rng.prng_valid = false;
    }
}

// Seed the pool from the cpu, if it has an instruction for that. Done on first use, because the
// cpu features may not be known any earlier.
static void pool_seed_from_cpu(void) {
    ulong seed[RAND_SEED_SIZE / sizeof(ulong)];

    if (rng.cpu_seeded) {
        return;
    }

    ulong differs = 0;
    for (uint i = 0; i < countof(seed); i++) {
        if (arch_random_seed(&seed[i]) < 0) {
            return; // no such instruction, or nothing available now
        }
        differs |= seed[i] ^ seed[0];
    }

    // There are cpus whose generator gets stuck on one value and still reports success.
    pool_mix(seed, sizeof(seed), differs != 0);
    rng.cpu_seeded = true;
    wipe(seed, sizeof(seed));
}

static void pool_read(void *buf, size_t len) {
    uint8_t *ptr = buf;

    while (len > 0) {
        if (rng.out_avail == 0) {
            ulong word = 0; // stays 0 if the cpu has none to give
            arch_random_seed(&word);

            // The key is new for every block, so nothing here has to be: it is fine for the clock
            // not to have moved, or for there to be no cycle counter.
            const lk_bigtime_t now = current_time_hires();
            const uint32_t counter_nonce[4] = {
                (uint32_t)word,
                (uint32_t)((uint64_t)word >> 32),
                (uint32_t)now,
                (uint32_t)arch_cycle_count(),
            };
            pool_step(counter_nonce);
        }

        uint8_t *src = (uint8_t *)rng.out + sizeof(rng.out) - rng.out_avail;
        const size_t n = MIN(len, rng.out_avail);
        memcpy(ptr, src, n);
        memset(src, 0, n);
        rng.out_avail -= n;
        ptr += n;
        len -= n;
    }
}

void arc4random_buf(void *buf, size_t len) {
    uint8_t *ptr = buf;

    // One block at a time under the lock, to bound how long interrupts are off.
    while (len > 0) {
        const size_t n = MIN(len, sizeof(rng.out));

        const arch_interrupt_saved_state_t state = spin_lock_irqsave(&rng.lock);
        pool_seed_from_cpu();
        pool_read(ptr, n);
        spin_unlock_irqrestore(&rng.lock, state);

        ptr += n;
        len -= n;
    }
}

uint32_t arc4random(void) {
    uint32_t val;

    arc4random_buf(&val, sizeof(val));
    return val;
}

uint32_t arc4random_uniform(uint32_t upper_bound) {
    if (upper_bound < 2) {
        return 0;
    }

    // Reject the first 2^32 % upper_bound values, so the rest divide evenly.
    const uint32_t min = -upper_bound % upper_bound;
    uint32_t val;
    do {
        val = arc4random();
    } while (val < min);
    return val % upper_bound;
}

bool rand_is_seeded(void) {
    const arch_interrupt_saved_state_t state = spin_lock_irqsave(&rng.lock);
    pool_seed_from_cpu();
    const bool seeded = rng.seeded;
    spin_unlock_irqrestore(&rng.lock, state);
    return seeded;
}

int getentropy(void *buf, size_t len) {
    if (len > GETENTROPY_MAX) {
        errno = EINVAL;
        return -1;
    }
    if (!rand_is_seeded()) {
        errno = ENOSYS;
        return -1;
    }
    arc4random_buf(buf, len);
    return 0;
}

void rand_add_seed(const void *buf, size_t len) {
    const arch_interrupt_saved_state_t state = spin_lock_irqsave(&rng.lock);
    pool_mix(buf, len, len >= RAND_SEED_SIZE);
    spin_unlock_irqrestore(&rng.lock, state);
}

void rand_add_entropy(const void *buf, size_t len) {
    const arch_interrupt_saved_state_t state = spin_lock_irqsave(&rng.lock);
    pool_mix(buf, len, false);
    spin_unlock_irqrestore(&rng.lock, state);
}

// Turns a counter into well mixed output, every 32 bit value once: SplitMix with the murmur3
// finalizer.
static uint32_t splitmix32(uint32_t *state) {
    uint32_t z = (*state += 0x9e3779b9);
    z = (z ^ (z >> 16)) * 0x85ebca6b;
    z = (z ^ (z >> 13)) * 0xc2b2ae35;
    return z ^ (z >> 16);
}

void srand(unsigned int seed) {
    uint32_t mix = seed;

    const arch_interrupt_saved_state_t state = spin_lock_irqsave(&rng.lock);
    // four different values, so this cannot be the all zero state xoshiro never leaves
    for (uint i = 0; i < countof(rng.prng); i++) {
        rng.prng[i] = splitmix32(&mix);
    }
    rng.prng_valid = true;
    rng.prng_user = true;
    spin_unlock_irqrestore(&rng.lock, state);
}

int rand(void) {
    const arch_interrupt_saved_state_t state = spin_lock_irqsave(&rng.lock);
    if (unlikely(!rng.prng_valid)) {
        pool_seed_from_cpu();
        pool_read(rng.prng, sizeof(rng.prng));
        rng.prng[0] |= 1; // not all zero
        rng.prng_valid = true;
    }
    const uint32_t val = rand_xoshiro128pp(rng.prng);
    spin_unlock_irqrestore(&rng.lock, state);
    return val >> 1;
}

int rand_r(unsigned int *seed) {
    return splitmix32(seed) >> 1;
}

long random(void) {
    return rand();
}

void srandom(unsigned int seed) {
    srand(seed);
}
