/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// Runs DMA2 memory to memory transfers against cached memory, to test the cache
// maintenance in platform/dma.h the way a driver uses it.

#include <arch/interrupts.h>
#include <platform/dma.h>

#include <kernel/novm.h>
#include <lib/unittest.h>
#include <platform/stm32.h>
#include <platform/time.h>
#include <string.h>

namespace {

// The unit tests own stream 0; the qspi driver uses stream 7.
DMA_Stream_TypeDef *const stream = DMA2_Stream0;

constexpr uint32_t ALL_FLAGS = DMA_LIFCR_CTCIF0 | DMA_LIFCR_CHTIF0 | DMA_LIFCR_CTEIF0 |
                               DMA_LIFCR_CDMEIF0 | DMA_LIFCR_CFEIF0;

// slow: single byte transfers, so that the cpu has time to get at the buffer meanwhile
void start_copy(void *dst, const void *src, size_t len, bool slow) {
    RCC->AHB1ENR |= RCC_AHB1ENR_DMA2EN;
    (void)RCC->AHB1ENR;

    const uint32_t size = slow ? 0 : 2;
    stream->CR = 0;
    while (stream->CR & DMA_SxCR_EN)
        ;
    DMA2->LIFCR = ALL_FLAGS;
    stream->PAR = reinterpret_cast<uintptr_t>(src);
    stream->M0AR = reinterpret_cast<uintptr_t>(dst);
    stream->NDTR = len >> size;
    stream->FCR = DMA_SxFCR_DMDIS | DMA_SxFCR_FTH;
    stream->CR = (2u << DMA_SxCR_DIR_Pos) | DMA_SxCR_MINC | DMA_SxCR_PINC |
                 (size << DMA_SxCR_PSIZE_Pos) | (size << DMA_SxCR_MSIZE_Pos);
    __DSB();
    stream->CR |= DMA_SxCR_EN;
}

bool copy_running() { return (DMA2->LISR & (DMA_LISR_TCIF0 | DMA_LISR_TEIF0)) == 0; }

bool finish_copy() {
    const lk_bigtime_t start = current_time_hires();
    while (copy_running()) {
        if (current_time_hires() - start > 100000) {
            return false;
        }
    }
    return (DMA2->LISR & DMA_LISR_TEIF0) == 0;
}

// two page sized buffers from one arena
struct buffers {
    explicit buffers(uint32_t arena)
        : src(static_cast<uint8_t *>(novm_alloc_pages(1, arena))),
          dst(static_cast<uint8_t *>(novm_alloc_pages(1, arena))) {}
    ~buffers() {
        if (src) novm_free_pages(src, 1);
        if (dst) novm_free_pages(dst, 1);
    }
    bool ok() const { return src && dst; }

    static constexpr size_t len = PAGE_SIZE;
    uint8_t *const src;
    uint8_t *const dst;
};

void fill(uint8_t *buf, size_t len, uint8_t seed) {
    for (size_t i = 0; i < len; i++) {
        buf[i] = static_cast<uint8_t>(seed + i * 7 + (i >> 8));
    }
}

// read every line of the buffer into the cache
uint32_t touch(const uint8_t *buf, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i < len; i += CACHE_LINE) {
        sum += *const_cast<const volatile uint8_t *>(buf + i);
    }
    return sum;
}

// The engine sees what the cpu wrote, and the cpu sees what the engine wrote.
bool test_copy(uint32_t arena) {
    BEGIN_TEST;

    buffers b(arena);
    ASSERT_TRUE(b.ok(), "");

    for (uint8_t round = 0; round < 8; round++) {
        fill(b.src, b.len, round);
        memset(b.dst, 0xee, b.len);

        stm32_dma_prepare_tx(b.src, b.len);
        stm32_dma_prepare_rx(b.dst, b.len);
        start_copy(b.dst, b.src, b.len, false);
        ASSERT_TRUE(finish_copy(), "");
        stm32_dma_finish_rx(b.dst, b.len);

        EXPECT_BYTES_EQ(b.src, b.dst, b.len, "");
    }

    END_TEST;
}

// The cpu reads the destination while the transfer runs, as speculation is free to, which
// leaves old data in the cache for the finish to drop.
bool test_read_during_copy(uint32_t arena) {
    BEGIN_TEST;

    buffers b(arena);
    ASSERT_TRUE(b.ok(), "");

    fill(b.src, b.len, 0x55);
    memset(b.dst, 0xee, b.len);

    stm32_dma_prepare_tx(b.src, b.len);
    stm32_dma_prepare_rx(b.dst, b.len);
    const arch_interrupt_saved_state_t state = arch_interrupt_save();
    start_copy(b.dst, b.src, b.len, true);
    touch(b.dst, b.len);
    const bool running = copy_running();
    arch_interrupt_restore(state);
    EXPECT_TRUE(running, "the transfer should outlast the reads");
    ASSERT_TRUE(finish_copy(), "");
    stm32_dma_finish_rx(b.dst, b.len);

    EXPECT_BYTES_EQ(b.src, b.dst, b.len, "");

    END_TEST;
}

bool sram_copy() { return test_copy(NOVM_ARENA_MAIN); }
bool sram_read_during_copy() { return test_read_during_copy(NOVM_ARENA_MAIN); }
#if ENABLE_SDRAM
bool sdram_copy() { return test_copy(NOVM_ARENA_SECONDARY); }
bool sdram_read_during_copy() { return test_read_during_copy(NOVM_ARENA_SECONDARY); }
#endif

// Uncached memory needs no maintenance at all.
bool uncached_copy() {
    BEGIN_TEST;

    // there is no free, so keep it for the next run
    constexpr size_t len = 256;
    static uint8_t *mem;
    if (!mem) {
        mem = static_cast<uint8_t *>(stm32_dma_alloc(len * 2, CACHE_LINE));
    }
    ASSERT_NONNULL(mem, "");
    EXPECT_TRUE(IS_ALIGNED(reinterpret_cast<uintptr_t>(mem), CACHE_LINE), "");

    for (uint8_t round = 0; round < 8; round++) {
        fill(mem, len, round);
        memset(mem + len, 0xee, len);
        start_copy(mem + len, mem, len, false);
        ASSERT_TRUE(finish_copy(), "");
        EXPECT_BYTES_EQ(mem, mem + len, len, "");
    }

    EXPECT_NULL(stm32_dma_alloc(1024 * 1024, 4), "more than there is");

    END_TEST;
}

} // namespace

BEGIN_TEST_CASE(stm32f7_dma_tests)
RUN_TEST(sram_copy)
RUN_TEST(sram_read_during_copy)
#if ENABLE_SDRAM
RUN_TEST(sdram_copy)
RUN_TEST(sdram_read_during_copy)
#endif
RUN_TEST(uncached_copy)
END_TEST_CASE(stm32f7_dma_tests)
