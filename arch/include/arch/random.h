/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>
#include <lk/err.h>
#include <sys/types.h>

__BEGIN_CDECLS

/* Read a word from the cpu's own random number generator. Returns ERR_NOT_SUPPORTED if the cpu has
 * none and ERR_NOT_READY if it has nothing to give right now, and leaves *out alone in both cases.
 * Good enough to seed a cryptographic generator from, which is what lib/libc does with it: use
 * arc4random() rather than calling this. An arch that implements it defines ARCH_HAS_RANDOM_SEED
 * in its rules.mk. */
#if ARCH_HAS_RANDOM_SEED
status_t arch_random_seed(ulong *out);
#else
static inline status_t arch_random_seed(ulong *out) { return ERR_NOT_SUPPORTED; }
#endif

__END_CDECLS
