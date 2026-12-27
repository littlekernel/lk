/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <limits.h>
#include <lk/compiler.h>
#include <stddef.h>

__BEGIN_CDECLS

/*
 * Fill buf with up to GETENTROPY_MAX random bytes that are good for key material. Returns 0, or
 * -1 with errno set to EINVAL if len is too large, or ENOSYS if nothing has seeded the generator
 * (see rand_is_seeded() in rand.h). Unlike arc4random_buf() it does not fall back to guessable
 * output.
 */
int getentropy(void *buf, size_t len);

__END_CDECLS
