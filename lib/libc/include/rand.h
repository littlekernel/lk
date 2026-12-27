/*
 * Copyright (c) 2008-2014 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/*
 * Random numbers. docs/random.md has the longer version.
 *
 * rand() and friends are fast and statistically good but predictable: use them for tests,
 * jitter and load spreading. arc4random() and friends are what anything an attacker should not
 * guess comes from. All of them can be called from any context, interrupt handlers included.
 */

__BEGIN_CDECLS

/* rand(), rand_r() and random() return 0..RAND_MAX, never negative. */
#define RAND_MAX 0x7fffffff

/*
 * rand() and random() share one generator. Until something calls srand() it is seeded from the
 * generator behind arc4random(), so the sequence is different on every boot that has a source of
 * entropy. srand() makes the sequence depend on nothing but the seed from then on.
 */
int rand(void);
void srand(unsigned int seed);
long random(void);
void srandom(unsigned int seed);

/* The caller holds the state, for a private repeatable sequence. */
int rand_r(unsigned int *seed);

/*
 * Cryptographic generator, as in the BSDs. srand() has no effect on it. These never fail: without
 * a source of entropy the output still looks random but is guessable, so check rand_is_seeded()
 * or use getentropy() (unistd.h) for key material.
 */
uint32_t arc4random(void);
void arc4random_buf(void *buf, size_t len);

/* Uniform in 0..upper_bound-1, without the bias of a modulus. 0 for an upper_bound of 0 or 1. */
uint32_t arc4random_uniform(uint32_t upper_bound);

/*
 * LK extensions, for drivers and platforms that have entropy to offer. Neither can make the
 * generator worse, whatever the data is.
 */

/* The smallest amount rand_add_seed() accepts as a full seed, in bytes. */
#define RAND_SEED_SIZE 32

/*
 * Mix in data from a source that is good for cryptographic use: a hardware random number
 * generator, or a seed from the bootloader or hypervisor. One call with at least RAND_SEED_SIZE
 * bytes marks the generator as seeded. Less than that is only mixed in.
 */
void rand_add_seed(const void *buf, size_t len);

/*
 * Mix in data that differs between devices or boots but that somebody could know or guess: serial
 * numbers, timestamps, sensor readings. Never marks the generator as seeded.
 */
void rand_add_entropy(const void *buf, size_t len);

/* True once the generator has had a full seed, from rand_add_seed() or a cpu instruction. */
bool rand_is_seeded(void);

__END_CDECLS
