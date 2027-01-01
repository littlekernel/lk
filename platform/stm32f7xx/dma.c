/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <platform/dma.h>

#include <arch/interrupts.h>
#include <lk/pow2.h>
#include <platform/stm32.h>

/* the DTCM is the 64KB below the sram */
#define DTCM_SIZE (64 * 1024)

_Static_assert(MEMBASE >= RAMDTCM_BASE + DTCM_SIZE, "the DTCM is used for DMA memory");

static uintptr_t dtcm_next = RAMDTCM_BASE;

void *stm32_dma_alloc(size_t size, size_t align) {
    DEBUG_ASSERT(ispow2(align));

    arch_interrupt_saved_state_t state = arch_interrupt_save();

    uintptr_t ptr = ROUNDUP(dtcm_next, align);
    bool fits = ptr <= RAMDTCM_BASE + DTCM_SIZE && size <= RAMDTCM_BASE + DTCM_SIZE - ptr;
    if (fits) {
        dtcm_next = ptr + size;
    }

    arch_interrupt_restore(state);

    return fits ? (void *)ptr : NULL;
}
