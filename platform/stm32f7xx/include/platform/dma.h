/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <arch/defines.h>
#include <arch/ops.h>
#include <assert.h>
#include <lk/compiler.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/* Memory shared with a bus master (DMA1/2, ethernet, usb, sdmmc, ltdc).
 *
 * The cortex-m7 data cache is not coherent with any of them, and the sram and sdram are
 * mapped write back. There are two ways to share memory:
 *
 * 1. Allocate it from the DTCM, which is never cached and which every master can reach.
 *    For descriptor rings and bounce buffers.
 *
 *        ring = stm32_dma_alloc(sizeof(desc) * count, 16);
 *        ...fill in the descriptor...
 *        __DMB();                 // before handing it over with the own bit
 *        ring[i].status = OWN;
 *        __DSB();                 // before the register write that starts the engine
 *
 * 2. Transfer to or from ordinary memory, and maintain the cache around it.
 *
 *        stm32_dma_prepare_tx(buf, len);   // memory to device
 *        ...start, wait...
 *
 *        stm32_dma_prepare_rx(buf, len);   // device to memory
 *        ...start, wait...
 *        stm32_dma_finish_rx(buf, len);
 *
 *    Both halves of the receive case are needed. The first keeps a dirty line from being
 *    written back on top of the data, and the second drops lines the core read, or
 *    speculatively fetched, while the transfer ran. The buffer has to cover whole cache
 *    lines, since invalidating a partial one throws away its neighbour's writes.
 *
 * Do not map memory write through instead: the r0p1 core loses stores to it (ES0290 2.1.1).
 */

__BEGIN_CDECLS

/* Allocate uncached memory. align is a power of 2. There is no way to free it, so this is
 * for driver initialization. Returns NULL when the DTCM is used up. */
void *stm32_dma_alloc(size_t size, size_t align);

static inline void stm32_dma_prepare_tx(const void *buf, size_t len) {
    arch_clean_cache_range((addr_t)buf, len);
}

static inline void stm32_dma_prepare_rx(void *buf, size_t len) {
    DEBUG_ASSERT(IS_ALIGNED((uintptr_t)buf, CACHE_LINE));
    DEBUG_ASSERT(IS_ALIGNED(len, CACHE_LINE));
    arch_invalidate_cache_range((addr_t)buf, len);
}

static inline void stm32_dma_finish_rx(void *buf, size_t len) {
    arch_invalidate_cache_range((addr_t)buf, len);
}

__END_CDECLS
