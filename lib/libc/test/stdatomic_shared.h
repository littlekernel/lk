/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

// 1 and 2 byte atomics: inline, or from lib/atomic_fallback. Older gcc (before
// 13) on riscv has neither, so C++ refuses std::atomic of those sizes there.
#define STDATOMIC_TEST_SUBWORD                                                   \
    ((__GCC_ATOMIC_CHAR_LOCK_FREE == 2 && __GCC_ATOMIC_SHORT_LOCK_FREE == 2) || \
     WITH_LIB_ATOMIC_FALLBACK)

// A struct compiled as both C and C++, checking that _Atomic(T) has the same
// layout in both and that each language sees the other's updates. The padding
// bytes put each atomic where only its own alignment can place it.
struct stdatomic_shared {
    uint8_t pad0;
#if STDATOMIC_TEST_SUBWORD
    _Atomic(uint8_t) u8;
    uint8_t pad1;
    _Atomic(uint16_t) u16;
#endif
    uint8_t pad2;
    _Atomic(int) i;
    uint8_t pad3;
    _Atomic(long) l;
    uint8_t pad4;
    _Atomic(void *) p;
};

#define STDATOMIC_SHARED_LAYOUT_COUNT 7

__BEGIN_CDECLS

// C's view of the layout: sizeof, alignof, then the offsets of the atomics
// (0 for the sub-word ones when the struct has none)
void stdatomic_shared_c_layout(size_t out[STDATOMIC_SHARED_LAYOUT_COUNT]);

// adds 1 to every integer member and stores &s->pad0 to p, from C
void stdatomic_shared_c_update(struct stdatomic_shared *s);

__END_CDECLS
