/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <arch/ops.h>
#include <kernel/vm.h>
#include <lk/compiler.h>
#include <lk/reg.h>
#include <platform/eic7700.h>

// The P550 cores have no Zicbom, so the only cache maintenance available is the L3
// controller's flush-by-physical-address register, which writes back and invalidates
// one 64 byte line from every cache level. All three range operations therefore do
// the same thing; an "invalidate" also writes back whatever was dirty, which is what
// a driver preparing a buffer for a device wants anyway.

static void ccache_flush_range(addr_t start, size_t len) {
    if (len == 0) {
        return;
    }
    const addr_t end = start + len;
    addr_t line = ROUNDDOWN(start, CCACHE_LINE_SIZE);

    mb();
    while (line < end) {
        // one translation per page, the lines within it are contiguous
        const paddr_t pa = vaddr_to_paddr((void *)line);
        DEBUG_ASSERT(pa != 0);  // not mapped
        const addr_t page_end = ROUNDDOWN(line, PAGE_SIZE) + PAGE_SIZE;
        const addr_t stop = end < page_end ? end : page_end;
        paddr_t pa_line = pa;
        for (; line < stop; line += CCACHE_LINE_SIZE, pa_line += CCACHE_LINE_SIZE) {
            mmio_write64(REG64(CCACHE_BASE_VIRT + CCACHE_FLUSH64), pa_line);
        }
    }
    mb();
}

void arch_disable_cache(uint flags) {}
void arch_enable_cache(uint flags) {}

void arch_clean_cache_range(addr_t start, size_t len) {
    ccache_flush_range(start, len);
}

void arch_clean_invalidate_cache_range(addr_t start, size_t len) {
    ccache_flush_range(start, len);
}

void arch_invalidate_cache_range(addr_t start, size_t len) {
    ccache_flush_range(start, len);
}

void arch_sync_cache_range(addr_t start, size_t len) {
    ccache_flush_range(start, len);
    __asm__ volatile("fence.i" ::: "memory");
}
