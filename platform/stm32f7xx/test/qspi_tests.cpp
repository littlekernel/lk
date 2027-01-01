/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// Reads the qspi flash in the three ways the driver has, which have to agree: by DMA, by cpu
// into a buffer that is not cache aligned, and through the memory mapped window. Writes
// nothing, so it can run on a board with something in its flash; `bio test` is the one that
// erases and programs.

#include <lib/bio.h>
#include <lib/unittest.h>
#include <lk/err.h>
#include <platform/stm32.h>
#include <stdlib.h>
#include <string.h>

namespace {

constexpr size_t LEN = 8192;

struct fixture {
    fixture()
        : dev(bio_open("qspi-flash")), a(static_cast<uint8_t *>(memalign(CACHE_LINE, LEN))),
          b(static_cast<uint8_t *>(memalign(CACHE_LINE, LEN + CACHE_LINE))) {}
    ~fixture() {
        free(a);
        free(b);
        if (dev) bio_close(dev);
    }
    bdev_t *const dev;
    uint8_t *const a;
    uint8_t *const b;
};

constexpr off_t offsets[] = {0, 256, 0x10000, 0x12300};

bool dma_and_cpu_reads_agree() {
    BEGIN_TEST;

    fixture f;
    if (!f.dev) {
        unittest_printf("no qspi flash; skipping\n");
        END_TEST;
    }
    ASSERT_TRUE(f.a && f.b, "");

    for (uint round = 0; round < 8; round++) {
        for (off_t offset : offsets) {
            memset(f.a, 0x11, LEN);
            memset(f.b, 0x22, LEN + 1);
            EXPECT_EQ((ssize_t)LEN, bio_read(f.dev, f.a, offset, LEN), "dma");
            EXPECT_EQ((ssize_t)LEN, bio_read(f.dev, f.b + 1, offset, LEN), "cpu");
            EXPECT_EQ(0, memcmp(f.a, f.b + 1, LEN), "");
        }
    }

    END_TEST;
}

bool mapped_reads_agree() {
    BEGIN_TEST;

    fixture f;
    if (!f.dev) {
        unittest_printf("no qspi flash; skipping\n");
        END_TEST;
    }
    ASSERT_TRUE(f.a && f.b, "");

    for (off_t offset : offsets) {
        EXPECT_EQ((ssize_t)LEN, bio_read(f.dev, f.a, offset, LEN), "before");

        const uint8_t *window = nullptr;
        ASSERT_EQ(NO_ERROR, bio_ioctl(f.dev, BIO_IOCTL_GET_MEM_MAP, &window), "");
        EXPECT_EQ(0, memcmp(f.a, window + offset, LEN), "window");

        bool mapped = false;
        EXPECT_EQ(NO_ERROR, bio_ioctl(f.dev, BIO_IOCTL_IS_MAPPED, &mapped), "");
        EXPECT_TRUE(mapped, "");
        EXPECT_EQ((ssize_t)LEN, bio_read(f.dev, f.b, offset, LEN), "read while mapped");
        EXPECT_EQ(0, memcmp(f.a, f.b, LEN), "");
        // nothing changes the flash while somebody is looking at it
        EXPECT_EQ(ERR_BUSY, bio_erase(f.dev, offset & ~(off_t)0xfff, 4096), "");

        EXPECT_EQ(NO_ERROR, bio_ioctl(f.dev, BIO_IOCTL_PUT_MEM_MAP, nullptr), "");
        memset(f.b, 0x22, LEN);
        EXPECT_EQ((ssize_t)LEN, bio_read(f.dev, f.b, offset, LEN), "after");
        EXPECT_EQ(0, memcmp(f.a, f.b, LEN), "");
    }

    END_TEST;
}

} // namespace

BEGIN_TEST_CASE(stm32f7_qspi_tests)
RUN_TEST(dma_and_cpu_reads_agree)
RUN_TEST(mapped_reads_agree)
END_TEST_CASE(stm32f7_qspi_tests)
