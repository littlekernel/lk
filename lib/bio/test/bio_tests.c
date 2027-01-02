/*
 * Copyright (c) 2025 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/bio.h>
#include <lib/heap.h>
#include <lib/unittest.h>
#include <lk/console_cmd.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <kernel/event.h>
#include <stdlib.h>
#include <string.h>

#define TEST_DEVICE_SIZE ((size_t)(64 * 1024))  // 64KB
#define BLOCK_SIZE ((size_t)512)

static bool basic_read_write(void) {
    BEGIN_TEST;

    // Allocate backing memory
    void *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");

    // Initialize with pattern
    memset(mem, 0xAA, TEST_DEVICE_SIZE);

    // Create memory block device
    EXPECT_EQ(0, create_membdev("test_bdev", mem, TEST_DEVICE_SIZE), "");

    // Open the device
    bdev_t *dev = bio_open("test_bdev");
    ASSERT_NONNULL(dev, "failed to open bio device");

    // Verify device properties
    EXPECT_EQ(TEST_DEVICE_SIZE, dev->total_size, "");
    EXPECT_EQ(BLOCK_SIZE, dev->block_size, "");
    EXPECT_EQ(TEST_DEVICE_SIZE / BLOCK_SIZE, dev->block_count, "");

    // Test simple read
    // heap allocated to keep the buffer out of the test's stack frame
    const size_t buf_len = 256;
    uint8_t *buf = malloc(buf_len);
    ASSERT_NONNULL(buf, "");
    ssize_t result = bio_read(dev, buf, 0, buf_len);
    EXPECT_EQ((ssize_t)buf_len, result, "");
    for (size_t i = 0; i < buf_len; i++) {
        EXPECT_EQ(0xAA, buf[i], "");
    }

    // Test simple write
    memset(buf, 0x55, buf_len);
    result = bio_write(dev, buf, 0, buf_len);
    EXPECT_EQ((ssize_t)buf_len, result, "");

    // Read back and verify
    memset(buf, 0, buf_len);
    result = bio_read(dev, buf, 0, buf_len);
    EXPECT_EQ((ssize_t)buf_len, result, "");
    for (size_t i = 0; i < buf_len; i++) {
        EXPECT_EQ(0x55, buf[i], "");
    }

    free(buf);
    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

static bool block_read_write(void) {
    BEGIN_TEST;

    // Allocate backing memory
    void *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");

    // Initialize with zeros
    memset(mem, 0, TEST_DEVICE_SIZE);

    // Create memory block device
    EXPECT_EQ(0, create_membdev("test_bdev_block", mem, TEST_DEVICE_SIZE), "");

    // Open the device
    bdev_t *dev = bio_open("test_bdev_block");
    ASSERT_NONNULL(dev, "failed to open bio device");

    // Allocate block-sized buffers
    uint8_t *write_buf = memalign(CACHE_LINE, BLOCK_SIZE * 4);
    uint8_t *read_buf = memalign(CACHE_LINE, BLOCK_SIZE * 4);
    ASSERT_NONNULL(write_buf, "");
    ASSERT_NONNULL(read_buf, "");

    // Fill write buffer with pattern
    for (size_t i = 0; i < BLOCK_SIZE * 4; i++) {
        write_buf[i] = i & 0xFF;
    }

    // Write 4 blocks starting at block 2
    ssize_t result = bio_write_block(dev, write_buf, 2, 4);
    EXPECT_EQ((ssize_t)(BLOCK_SIZE * 4), result, "");

    // Read back and verify
    memset(read_buf, 0, BLOCK_SIZE * 4);
    result = bio_read_block(dev, read_buf, 2, 4);
    EXPECT_EQ((ssize_t)(BLOCK_SIZE * 4), result, "");

    for (size_t i = 0; i < BLOCK_SIZE * 4; i++) {
        EXPECT_EQ(write_buf[i], read_buf[i], "");
    }

    // Verify blocks 0 and 1 are still zero
    memset(read_buf, 0xFF, BLOCK_SIZE * 2);
    result = bio_read_block(dev, read_buf, 0, 2);
    EXPECT_EQ((ssize_t)(BLOCK_SIZE * 2), result, "");
    for (size_t i = 0; i < BLOCK_SIZE * 2; i++) {
        EXPECT_EQ(0, read_buf[i], "");
    }

    free(write_buf);
    free(read_buf);
    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

static bool unaligned_read_write(void) {
    BEGIN_TEST;

    // Allocate backing memory
    void *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");

    // Initialize with zeros
    memset(mem, 0, TEST_DEVICE_SIZE);

    // Create memory block device
    EXPECT_EQ(0, create_membdev("test_bdev_unaligned", mem, TEST_DEVICE_SIZE), "");

    // Open the device
    bdev_t *dev = bio_open("test_bdev_unaligned");
    ASSERT_NONNULL(dev, "failed to open bio device");

    // Test unaligned write (offset not block-aligned)
    // heap allocated to keep the large buffers out of the test's stack frame
    const size_t pattern_len = 1024;
    uint8_t *pattern = malloc(pattern_len);
    uint8_t *read_buf = malloc(pattern_len);
    ASSERT_NONNULL(pattern, "");
    ASSERT_NONNULL(read_buf, "");
    for (size_t i = 0; i < pattern_len; i++) {
        pattern[i] = (i * 7) & 0xFF;
    }

    // Write at offset 100 (not block aligned)
    ssize_t result = bio_write(dev, pattern, 100, pattern_len);
    EXPECT_EQ((ssize_t)pattern_len, result, "");

    // Read back from same unaligned offset
    memset(read_buf, 0, pattern_len);
    result = bio_read(dev, read_buf, 100, pattern_len);
    EXPECT_EQ((ssize_t)pattern_len, result, "");

    // Verify data matches
    for (size_t i = 0; i < pattern_len; i++) {
        EXPECT_EQ(pattern[i], read_buf[i], "");
    }

    // Test partial block read at end of device
    off_t offset = TEST_DEVICE_SIZE - 256;
    const size_t small_buf_len = 256;
    uint8_t *small_buf = malloc(small_buf_len);
    ASSERT_NONNULL(small_buf, "");
    memset(small_buf, 0xBB, small_buf_len);
    result = bio_write(dev, small_buf, offset, small_buf_len);
    EXPECT_EQ((ssize_t)small_buf_len, result, "");

    memset(small_buf, 0, small_buf_len);
    result = bio_read(dev, small_buf, offset, small_buf_len);
    EXPECT_EQ((ssize_t)small_buf_len, result, "");
    for (size_t i = 0; i < small_buf_len; i++) {
        EXPECT_EQ(0xBB, small_buf[i], "");
    }

    free(pattern);
    free(read_buf);
    free(small_buf);
    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

static bool offset_operations(void) {
    BEGIN_TEST;

    // Allocate backing memory
    void *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");

    // Initialize each byte with its offset value (mod 256)
    for (size_t i = 0; i < TEST_DEVICE_SIZE; i++) {
        ((uint8_t *)mem)[i] = i & 0xFF;
    }

    // Create memory block device
    EXPECT_EQ(0, create_membdev("test_bdev_offset", mem, TEST_DEVICE_SIZE), "");

    // Open the device
    bdev_t *dev = bio_open("test_bdev_offset");
    ASSERT_NONNULL(dev, "failed to open bio device");

    // Test reads at various offsets
    uint8_t buf[128];

    // Read at offset 0
    ssize_t result = bio_read(dev, buf, 0, sizeof(buf));
    EXPECT_EQ((ssize_t)sizeof(buf), result, "");
    for (size_t i = 0; i < sizeof(buf); i++) {
        EXPECT_EQ(i & 0xFF, buf[i], "");
    }

    // Read at offset 1000
    result = bio_read(dev, buf, 1000, sizeof(buf));
    EXPECT_EQ((ssize_t)sizeof(buf), result, "");
    for (size_t i = 0; i < sizeof(buf); i++) {
        EXPECT_EQ((1000 + i) & 0xFF, buf[i], "");
    }

    // Read at offset 512 (block aligned)
    result = bio_read(dev, buf, 512, sizeof(buf));
    EXPECT_EQ((ssize_t)sizeof(buf), result, "");
    for (size_t i = 0; i < sizeof(buf); i++) {
        EXPECT_EQ((512 + i) & 0xFF, buf[i], "");
    }

    // Write at various offsets and verify
    uint8_t write_pattern[64];
    memset(write_pattern, 0xFF, sizeof(write_pattern));

    result = bio_write(dev, write_pattern, 2000, sizeof(write_pattern));
    EXPECT_EQ((ssize_t)sizeof(write_pattern), result, "");

    memset(buf, 0, sizeof(buf));
    result = bio_read(dev, buf, 2000, sizeof(write_pattern));
    EXPECT_EQ((ssize_t)sizeof(write_pattern), result, "");
    for (size_t i = 0; i < sizeof(write_pattern); i++) {
        EXPECT_EQ(0xFF, buf[i], "");
    }

    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

typedef struct {
    event_t event;
    ssize_t result;
} async_cookie_t;

static void async_callback(void *cookie, bdev_t *dev, ssize_t status) {
    async_cookie_t *async_cookie = (async_cookie_t *)cookie;
    async_cookie->result = status;
    event_signal(&async_cookie->event, false);
}

static bool async_read_write(void) {
    BEGIN_TEST;

    // Allocate backing memory
    void *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");

    // Initialize with zeros
    memset(mem, 0, TEST_DEVICE_SIZE);

    // Create memory block device
    EXPECT_EQ(0, create_membdev("test_bdev_async", mem, TEST_DEVICE_SIZE), "");

    // Open the device
    bdev_t *dev = bio_open("test_bdev_async");
    ASSERT_NONNULL(dev, "failed to open bio device");

    // Test async write
    // heap allocated to keep the large buffers out of the test's stack frame
    const size_t async_buf_len = 512;
    uint8_t *write_buf = malloc(async_buf_len);
    uint8_t *read_buf = malloc(async_buf_len);
    ASSERT_NONNULL(write_buf, "");
    ASSERT_NONNULL(read_buf, "");
    for (size_t i = 0; i < async_buf_len; i++) {
        write_buf[i] = (i ^ 0xAA) & 0xFF;
    }

    async_cookie_t write_cookie;
    event_init(&write_cookie.event, false, 0);
    write_cookie.result = -1;

    status_t status = bio_write_async(dev, write_buf, 1024, async_buf_len,
                                      async_callback, &write_cookie);
    EXPECT_EQ(NO_ERROR, status, "");

    // Wait for the async operation to complete
    event_wait(&write_cookie.event);
    EXPECT_EQ((ssize_t)async_buf_len, write_cookie.result, "");
    event_destroy(&write_cookie.event);

    // Test async read
    memset(read_buf, 0, async_buf_len);

    async_cookie_t read_cookie;
    event_init(&read_cookie.event, false, 0);
    read_cookie.result = -1;

    status = bio_read_async(dev, read_buf, 1024, async_buf_len,
                           async_callback, &read_cookie);
    EXPECT_EQ(NO_ERROR, status, "");

    // Wait for the async operation to complete
    event_wait(&read_cookie.event);
    EXPECT_EQ((ssize_t)async_buf_len, read_cookie.result, "");
    event_destroy(&read_cookie.event);

    // Verify data
    for (size_t i = 0; i < async_buf_len; i++) {
        EXPECT_EQ(write_buf[i], read_buf[i], "");
    }

    free(write_buf);
    free(read_buf);
    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

static bool large_transfer(void) {
    BEGIN_TEST;

    // Allocate backing memory
    void *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");

    // Initialize with zeros
    memset(mem, 0, TEST_DEVICE_SIZE);

    // Create memory block device
    EXPECT_EQ(0, create_membdev("test_bdev_large", mem, TEST_DEVICE_SIZE), "");

    // Open the device
    bdev_t *dev = bio_open("test_bdev_large");
    ASSERT_NONNULL(dev, "failed to open bio device");

    // Allocate large buffers for transfer
    size_t transfer_size = (size_t)(32 * 1024);  // 32KB
    uint8_t *large_write_buf = memalign(CACHE_LINE, transfer_size);
    uint8_t *large_read_buf = memalign(CACHE_LINE, transfer_size);
    ASSERT_NONNULL(large_write_buf, "");
    ASSERT_NONNULL(large_read_buf, "");

    // Fill with pattern
    for (size_t i = 0; i < transfer_size; i++) {
        large_write_buf[i] = (i * 3) & 0xFF;
    }

    // Write large chunk
    ssize_t result = bio_write(dev, large_write_buf, 0, transfer_size);
    EXPECT_EQ((ssize_t)transfer_size, result, "");

    // Read back
    memset(large_read_buf, 0, transfer_size);
    result = bio_read(dev, large_read_buf, 0, transfer_size);
    EXPECT_EQ((ssize_t)transfer_size, result, "");

    // Verify all data
    for (size_t i = 0; i < transfer_size; i++) {
        EXPECT_EQ(large_write_buf[i], large_read_buf[i], "");
    }

    free(large_write_buf);
    free(large_read_buf);
    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

static bool subdev_basic(void) {
    BEGIN_TEST;

    // Backing memory with known pattern
    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");
    for (size_t i = 0; i < TEST_DEVICE_SIZE; i++) {
        mem[i] = (uint8_t)(i & 0xFF);
    }

    // Create parent device and open it
    EXPECT_EQ(0, create_membdev("sub_parent", mem, TEST_DEVICE_SIZE), "");
    bdev_t *parent = bio_open("sub_parent");
    ASSERT_NONNULL(parent, "failed to open parent");

    // Publish subdevice starting at block 7, 30 blocks long
    const bnum_t startblock = 7;
    const bnum_t sub_blocks = 30;
    EXPECT_EQ(NO_ERROR, bio_publish_subdevice("sub_parent", "sub_dev", startblock, sub_blocks), "");

    // Open subdevice
    bdev_t *sub = bio_open("sub_dev");
    ASSERT_NONNULL(sub, "failed to open sub device");

    // Verify properties
    EXPECT_EQ(BLOCK_SIZE, sub->block_size, "");
    EXPECT_EQ(sub_blocks, sub->block_count, "");
    EXPECT_EQ((off_t)(sub_blocks * BLOCK_SIZE), sub->total_size, "");

    // Read from sub offset 0 and verify pattern
    uint8_t buf[128];
    ssize_t r = bio_read(sub, buf, 0, sizeof(buf));
    EXPECT_EQ((ssize_t)sizeof(buf), r, "");
    size_t base = (size_t)startblock * BLOCK_SIZE;
    for (size_t i = 0; i < sizeof(buf); i++) {
        EXPECT_EQ((uint8_t)((base + i) & 0xFF), buf[i], "");
    }

    // Read from an unaligned offset inside subdevice
    memset(buf, 0, sizeof(buf));
    r = bio_read(sub, buf, 600, sizeof(buf));
    EXPECT_EQ((ssize_t)sizeof(buf), r, "");
    for (size_t i = 0; i < sizeof(buf); i++) {
        EXPECT_EQ((uint8_t)((base + 600 + i) & 0xFF), buf[i], "");
    }

    bio_close(sub);
    bio_unregister_device(sub);
    bio_close(parent);
    bio_unregister_device(parent);
    free(mem);

    END_TEST;
}

static bool subdev_write_propagates(void) {
    BEGIN_TEST;

    // Backing memory zeros
    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");
    memset(mem, 0, TEST_DEVICE_SIZE);

    EXPECT_EQ(0, create_membdev("sub_parent2", mem, TEST_DEVICE_SIZE), "");
    bdev_t *parent = bio_open("sub_parent2");
    ASSERT_NONNULL(parent, "");

    const bnum_t startblock = 10;
    const bnum_t sub_blocks = 20;
    EXPECT_EQ(NO_ERROR, bio_publish_subdevice("sub_parent2", "sub_dev2", startblock, sub_blocks), "");
    bdev_t *sub = bio_open("sub_dev2");
    ASSERT_NONNULL(sub, "");

    uint8_t pattern[200];
    for (size_t i = 0; i < sizeof(pattern); i++) {
        pattern[i] = (uint8_t)((i * 5) & 0xFF);
    }

    // Write to subdevice at offset 123
    ssize_t w = bio_write(sub, pattern, 123, sizeof(pattern));
    EXPECT_EQ((ssize_t)sizeof(pattern), w, "");

    // Verify memory backing was updated at the correct base offset
    size_t base = (size_t)startblock * BLOCK_SIZE;
    for (size_t i = 0; i < sizeof(pattern); i++) {
        EXPECT_EQ(pattern[i], mem[base + 123 + i], "");
    }

    bio_close(sub);
    bio_unregister_device(sub);
    bio_close(parent);
    bio_unregister_device(parent);
    free(mem);

    END_TEST;
}

static bool subdev_block_ops(void) {
    BEGIN_TEST;

    // Backing memory zeros
    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");
    memset(mem, 0, TEST_DEVICE_SIZE);

    EXPECT_EQ(0, create_membdev("sub_parent3", mem, TEST_DEVICE_SIZE), "");
    bdev_t *parent = bio_open("sub_parent3");
    ASSERT_NONNULL(parent, "");

    const bnum_t startblock = 3;
    const bnum_t sub_blocks = 16;
    EXPECT_EQ(NO_ERROR, bio_publish_subdevice("sub_parent3", "sub_dev3", startblock, sub_blocks), "");
    bdev_t *sub = bio_open("sub_dev3");
    ASSERT_NONNULL(sub, "");

    // Prepare 2 blocks of data
    const uint count = 2;
    uint8_t *wbuf = memalign(CACHE_LINE, BLOCK_SIZE * count);
    uint8_t *rbuf = memalign(CACHE_LINE, BLOCK_SIZE * count);
    ASSERT_NONNULL(wbuf, "");
    ASSERT_NONNULL(rbuf, "");
    for (size_t i = 0; i < BLOCK_SIZE * count; i++) {
        wbuf[i] = (uint8_t)((0xA0 + i) & 0xFF);
    }

    // Write to blocks 3..4 within the subdevice
    ssize_t w = bio_write_block(sub, wbuf, 3, count);
    EXPECT_EQ((ssize_t)(BLOCK_SIZE * count), w, "");

    // Verify in backing memory
    size_t base = (size_t)startblock * BLOCK_SIZE + 3 * BLOCK_SIZE;
    for (size_t i = 0; i < BLOCK_SIZE * count; i++) {
        EXPECT_EQ(wbuf[i], mem[base + i], "");
    }

    // Read back via block interface and verify
    memset(rbuf, 0, BLOCK_SIZE * count);
    ssize_t r = bio_read_block(sub, rbuf, 3, count);
    EXPECT_EQ((ssize_t)(BLOCK_SIZE * count), r, "");
    for (size_t i = 0; i < BLOCK_SIZE * count; i++) {
        EXPECT_EQ(wbuf[i], rbuf[i], "");
    }

    free(wbuf);
    free(rbuf);
    bio_close(sub);
    bio_unregister_device(sub);
    bio_close(parent);
    bio_unregister_device(parent);
    free(mem);

    END_TEST;
}

typedef struct {
    event_t event;
    ssize_t result;
} sub_async_cookie_t;

static void sub_async_cb(void *cookie, bdev_t *dev, ssize_t status) {
    sub_async_cookie_t *c = (sub_async_cookie_t *)cookie;
    c->result = status;
    event_signal(&c->event, false);
}

static bool subdev_async(void) {
    BEGIN_TEST;

    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "");
    memset(mem, 0, TEST_DEVICE_SIZE);

    EXPECT_EQ(0, create_membdev("sub_parent4", mem, TEST_DEVICE_SIZE), "");
    bdev_t *parent = bio_open("sub_parent4");
    ASSERT_NONNULL(parent, "");

    const bnum_t startblock = 5;
    const bnum_t sub_blocks = 64;
    EXPECT_EQ(NO_ERROR, bio_publish_subdevice("sub_parent4", "sub_dev4", startblock, sub_blocks), "");
    bdev_t *sub = bio_open("sub_dev4");
    ASSERT_NONNULL(sub, "");

    // Async write into subdevice
    // heap allocated to keep the large buffers out of the test's stack frame
    const size_t sub_buf_len = 512;
    uint8_t *wbuf = malloc(sub_buf_len);
    uint8_t *rbuf = malloc(sub_buf_len);
    ASSERT_NONNULL(wbuf, "");
    ASSERT_NONNULL(rbuf, "");
    for (size_t i = 0; i < sub_buf_len; i++) {
        wbuf[i] = (uint8_t)(i ^ 0x5A);
    }
    sub_async_cookie_t wcookie = {0};
    event_init(&wcookie.event, false, 0);
    status_t st = bio_write_async(sub, wbuf, 1024, sub_buf_len, sub_async_cb, &wcookie);
    EXPECT_EQ(NO_ERROR, st, "");
    event_wait(&wcookie.event);
    EXPECT_EQ((ssize_t)sub_buf_len, wcookie.result, "");
    event_destroy(&wcookie.event);

    // Async read back from subdevice
    memset(rbuf, 0, sub_buf_len);
    sub_async_cookie_t rcookie = {0};
    event_init(&rcookie.event, false, 0);
    st = bio_read_async(sub, rbuf, 1024, sub_buf_len, sub_async_cb, &rcookie);
    EXPECT_EQ(NO_ERROR, st, "");
    event_wait(&rcookie.event);
    EXPECT_EQ((ssize_t)sub_buf_len, rcookie.result, "");
    event_destroy(&rcookie.event);

    // Verify data matches
    for (size_t i = 0; i < sub_buf_len; i++) {
        EXPECT_EQ(wbuf[i], rbuf[i], "");
    }

    free(wbuf);
    free(rbuf);
    bio_close(sub);
    bio_unregister_device(sub);
    bio_close(parent);
    bio_unregister_device(parent);
    free(mem);

    END_TEST;
}

static bool subdev_nested(void) {
    BEGIN_TEST;

    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "");
    memset(mem, 0, TEST_DEVICE_SIZE);

    EXPECT_EQ(0, create_membdev("sub_parent5", mem, TEST_DEVICE_SIZE), "");
    bdev_t *parent = bio_open("sub_parent5");
    ASSERT_NONNULL(parent, "");

    // sub1: offset 10 blocks
    EXPECT_EQ(NO_ERROR, bio_publish_subdevice("sub_parent5", "sub_lvl1", 10, 40), "");
    // sub2 of sub1: offset 5 blocks
    EXPECT_EQ(NO_ERROR, bio_publish_subdevice("sub_lvl1", "sub_lvl2", 5, 10), "");

    bdev_t *sub1 = bio_open("sub_lvl1");
    ASSERT_NONNULL(sub1, "");

    bdev_t *sub2 = bio_open("sub_lvl2");
    ASSERT_NONNULL(sub2, "");

    // Write into sub2 and verify absolute placement
    // heap allocated to keep the buffer out of the test's stack frame
    const size_t data_len = 256;
    uint8_t *data = malloc(data_len);
    ASSERT_NONNULL(data, "");
    for (size_t i = 0; i < data_len; i++) {
        data[i] = (uint8_t)(0xC0 + (i & 0x3F));
    }
    EXPECT_EQ((ssize_t)data_len, bio_write(sub2, data, 33, data_len), "");

    size_t base = (size_t)(10 + 5) * BLOCK_SIZE; // total block offset into parent
    for (size_t i = 0; i < data_len; i++) {
        EXPECT_EQ(data[i], mem[base + 33 + i], "");
    }

    free(data);
    bio_close(sub2);
    bio_unregister_device(sub2);
    bio_close(sub1);
    bio_unregister_device(sub1);
    // Close/unregister parent last
    bio_close(parent);
    bio_unregister_device(parent);
    free(mem);

    END_TEST;
}

static bool memdev_direct_ops_clamp(void) {
    BEGIN_TEST;

    const size_t guard_size = 256;
    const size_t alloc_size = TEST_DEVICE_SIZE + guard_size * 2;
    uint8_t *raw = memalign(CACHE_LINE, alloc_size);
    ASSERT_NONNULL(raw, "failed to allocate guarded backing memory");

    memset(raw, 0xEE, alloc_size);
    uint8_t *mem = raw + guard_size;
    memset(mem, 0, TEST_DEVICE_SIZE);

    EXPECT_EQ(0, create_membdev("test_bdev_memdev_clamp", mem, TEST_DEVICE_SIZE), "");
    bdev_t *dev = bio_open("test_bdev_memdev_clamp");
    ASSERT_NONNULL(dev, "failed to open bio device");

    // heap allocated to keep the large buffers out of the test's stack frame
    const size_t write_buf_len = 512;
    uint8_t *write_buf = malloc(write_buf_len);
    ASSERT_NONNULL(write_buf, "");
    for (size_t i = 0; i < write_buf_len; i++) {
        write_buf[i] = (uint8_t)(0x80 + (i & 0x7F));
    }

    // Direct-write over end-of-device should clamp to the remaining byte count.
    ssize_t result = dev->write(dev, write_buf, TEST_DEVICE_SIZE - 128, 300);
    EXPECT_EQ((ssize_t)128, result, "");
    for (size_t i = 0; i < 128; i++) {
        EXPECT_EQ(write_buf[i], mem[TEST_DEVICE_SIZE - 128 + i], "");
    }

    // Out-of-range direct read should return 0 and not modify destination.
    uint8_t read_buf[64];
    memset(read_buf, 0x5A, sizeof(read_buf));
    result = dev->read(dev, read_buf, TEST_DEVICE_SIZE, sizeof(read_buf));
    EXPECT_EQ((ssize_t)0, result, "");
    for (size_t i = 0; i < sizeof(read_buf); i++) {
        EXPECT_EQ(0x5A, read_buf[i], "");
    }

    const bnum_t last_block = dev->block_count - 1;
    const size_t block_write_len = BLOCK_SIZE * 2;
    uint8_t *block_write = malloc(block_write_len);
    ASSERT_NONNULL(block_write, "");
    for (size_t i = 0; i < block_write_len; i++) {
        block_write[i] = (uint8_t)(i & 0xFF);
    }

    // Direct block write past end should clamp to one block.
    result = dev->write_block(dev, block_write, last_block, 2);
    EXPECT_EQ((ssize_t)BLOCK_SIZE, result, "");

    size_t last_block_offset = (size_t)last_block * BLOCK_SIZE;
    for (size_t i = 0; i < BLOCK_SIZE; i++) {
        EXPECT_EQ(block_write[i], mem[last_block_offset + i], "");
    }

    // Block access starting at block_count should be out-of-range.
    uint8_t *block_read = malloc(BLOCK_SIZE);
    ASSERT_NONNULL(block_read, "");
    memset(block_read, 0xA5, BLOCK_SIZE);
    result = dev->read_block(dev, block_read, dev->block_count, 1);
    EXPECT_EQ((ssize_t)0, result, "");
    for (size_t i = 0; i < BLOCK_SIZE; i++) {
        EXPECT_EQ(0xA5, block_read[i], "");
    }

    // Guard regions around the backing memory must stay untouched.
    for (size_t i = 0; i < guard_size; i++) {
        EXPECT_EQ(0xEE, raw[i], "");
        EXPECT_EQ(0xEE, raw[guard_size + TEST_DEVICE_SIZE + i], "");
    }

    free(write_buf);
    free(block_write);
    free(block_read);
    bio_close(dev);
    bio_unregister_device(dev);
    free(raw);

    END_TEST;
}

static bool memdev_create_rejects_null_args(void) {
    BEGIN_TEST;

    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");

    EXPECT_EQ(ERR_INVALID_ARGS, create_membdev(NULL, mem, TEST_DEVICE_SIZE), "");
    EXPECT_EQ(ERR_INVALID_ARGS, create_membdev("test_bdev_null_ptr", NULL, TEST_DEVICE_SIZE), "");

    bdev_t *dev = bio_open("test_bdev_null_ptr");
    EXPECT_EQ(NULL, dev, "device with invalid args should not be registered");

    free(mem);

    END_TEST;
}

static bool memdev_ioctl_memory_map(void) {
    BEGIN_TEST;

    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");

    // Create memory block device
    EXPECT_EQ(0, create_membdev("test_bdev_ioctl", mem, TEST_DEVICE_SIZE), "");

    // Open the device
    bdev_t *dev = bio_open("test_bdev_ioctl");
    ASSERT_NONNULL(dev, "failed to open bio device");

    // Test BIO_IOCTL_GET_MEM_MAP
    void *map_addr = NULL;
    int err = bio_ioctl(dev, BIO_IOCTL_GET_MEM_MAP, (void *)&map_addr);
    EXPECT_EQ(NO_ERROR, err, "");
    EXPECT_EQ((uintptr_t)mem, (uintptr_t)map_addr, "");

    // Test BIO_IOCTL_GET_MAP_ADDR
    void *map_addr2 = NULL;
    err = bio_ioctl(dev, BIO_IOCTL_GET_MAP_ADDR, (void *)&map_addr2);
    EXPECT_EQ(NO_ERROR, err, "");
    EXPECT_EQ((uintptr_t)mem, (uintptr_t)map_addr2, "");

    // Test BIO_IOCTL_IS_MAPPED
    bool is_mapped = false;
    err = bio_ioctl(dev, BIO_IOCTL_IS_MAPPED, (void *)&is_mapped);
    EXPECT_EQ(NO_ERROR, err, "");
    EXPECT_TRUE(is_mapped, "");

    // Test BIO_IOCTL_PUT_MEM_MAP (should be a no-op)
    err = bio_ioctl(dev, BIO_IOCTL_PUT_MEM_MAP, NULL);
    EXPECT_EQ(NO_ERROR, err, "");

    // Test null argp handling
    err = bio_ioctl(dev, BIO_IOCTL_GET_MEM_MAP, NULL);
    EXPECT_EQ(ERR_INVALID_ARGS, err, "");

    err = bio_ioctl(dev, BIO_IOCTL_IS_MAPPED, NULL);
    EXPECT_EQ(ERR_INVALID_ARGS, err, "");

    // Test unsupported ioctl
    err = bio_ioctl(dev, 999, NULL);
    EXPECT_EQ(ERR_NOT_SUPPORTED, err, "");

    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

// A parent device large enough that a subdevice can start beyond the 4GB mark.
// There is no backing store: the read hook only records the byte offset it was
// handed, which is exactly the value the truncation bug used to corrupt.
static bdev_t big_parent;
static off_t big_parent_last_offset;

static ssize_t big_parent_read(struct bdev *dev, void *buf, off_t offset, size_t len) {
    big_parent_last_offset = offset;
    memset(buf, 0, len);
    return (ssize_t)len;
}

static ssize_t big_parent_write(struct bdev *dev, const void *buf, off_t offset, size_t len) {
    big_parent_last_offset = offset;
    return (ssize_t)len;
}

static ssize_t big_parent_erase(struct bdev *dev, off_t offset, size_t len) {
    big_parent_last_offset = offset;
    return (ssize_t)len;
}

// Regression test for subdev_byte_offset(): the block-to-byte multiply has to be
// done at off_t width. bnum_t is 32 bits and so is size_t on a 32 bit build, so
// computing 'offset * block_size' in 32 bits silently wraps, and every access to a
// subdevice starting 4GB or more into its parent lands somewhere else entirely.
// This passes trivially on a 64 bit build; the 32 bit ones are what it guards.
static bool subdev_offset_no_truncation(void) {
    BEGIN_TEST;

    // 16M blocks of 512 bytes is an 8GB parent.
    const bnum_t parent_blocks = 16 * 1024 * 1024;
    bio_initialize_bdev(&big_parent, "big_parent", BLOCK_SIZE, parent_blocks,
                        0, NULL, BIO_FLAGS_NONE);
    big_parent.read = &big_parent_read;
    big_parent.write = &big_parent_write;
    big_parent.erase = &big_parent_erase;
    bio_register_device(&big_parent);

    // 9M blocks in is 4.5GB, which does not fit in 32 bits.
    const bnum_t startblock = 9 * 1024 * 1024;
    const off_t expected_base = (off_t)startblock * BLOCK_SIZE;
    EXPECT_GT(expected_base, ((off_t)1 << 32), "test premise: base must exceed 32 bits");

    EXPECT_EQ(NO_ERROR, bio_publish_subdevice("big_parent", "big_sub", startblock, 8), "");

    bdev_t *sub = bio_open("big_sub");
    ASSERT_NONNULL(sub, "failed to open sub device");
    EXPECT_EQ((off_t)(8 * BLOCK_SIZE), sub->total_size, "");

    // Every entry point that translates a byte offset goes through the same
    // helper, so check more than one of them: re-inlining the multiply in any
    // single path would otherwise slip past this test.
    uint8_t buf[64];
    big_parent_last_offset = -1;
    ssize_t r = bio_read(sub, buf, 0, sizeof(buf));
    EXPECT_EQ((ssize_t)sizeof(buf), r, "");
    EXPECT_EQ_LL(expected_base, big_parent_last_offset, "read byte offset truncated");

    big_parent_last_offset = -1;
    r = bio_write(sub, buf, 0, sizeof(buf));
    EXPECT_EQ((ssize_t)sizeof(buf), r, "");
    EXPECT_EQ_LL(expected_base, big_parent_last_offset, "write byte offset truncated");

    big_parent_last_offset = -1;
    r = bio_erase(sub, 0, BLOCK_SIZE);
    EXPECT_EQ((ssize_t)BLOCK_SIZE, r, "");
    EXPECT_EQ_LL(expected_base, big_parent_last_offset, "erase byte offset truncated");

    bio_close(sub);
    bio_unregister_device(sub);
    bio_unregister_device(&big_parent);

    END_TEST;
}

// The end of the range must not wrap on a device with close to 2^32 blocks.
static bool trim_block_range_no_wrap(void) {
    BEGIN_TEST;

    static bdev_t dev;
    dev.block_count = 0xffffffff;
    EXPECT_EQ(1u, bio_trim_block_range(&dev, 0xfffffffe, 8), "");
    EXPECT_EQ(0u, bio_trim_block_range(&dev, 0xffffffff, 8), "");
    EXPECT_EQ(8u, bio_trim_block_range(&dev, 0, 8), "");
    EXPECT_EQ(0u, bio_trim_block_range(&dev, 0, 0), "");

    END_TEST;
}

// Nor may the end of a byte range, however long.
static bool trim_range_no_wrap(void) {
    BEGIN_TEST;

    static bdev_t dev;
    dev.total_size = 1024 * 1024;
    EXPECT_EQ((size_t)(1024 * 1024), bio_trim_range(&dev, 0, SIZE_MAX), "");
    EXPECT_EQ((size_t)1, bio_trim_range(&dev, 1024 * 1024 - 1, SIZE_MAX), "");
    EXPECT_EQ((size_t)512, bio_trim_range(&dev, 512, 512), "");
    EXPECT_EQ((size_t)0, bio_trim_range(&dev, 1024 * 1024, 1), "");

    END_TEST;
}

static bool unregister_twice(void) {
    BEGIN_TEST;

    uint8_t *mem = calloc(1, 512);
    ASSERT_NONNULL(mem, "");
    EXPECT_EQ(0, create_membdev("test_twice", mem, 512), "");
    bdev_t *dev = bio_open("test_twice");
    ASSERT_NONNULL(dev, "");
    bio_unregister_device(dev);
    bio_unregister_device(dev);
    uint8_t buf[16];
    EXPECT_EQ((ssize_t)sizeof(buf), bio_read(dev, buf, 0, sizeof(buf)), "handle still good");
    bio_close(dev);
    free(mem);

    END_TEST;
}

// An 8GB device with only block hooks, so byte accesses go through lib/bio's own
// deblocking. Each block reads back as its own number, and writes record theirs.
static bdev_t big_block_dev;
static bnum_t big_block_last_write;

static ssize_t big_block_read(struct bdev *dev, void *buf, bnum_t block, uint count) {
    for (uint i = 0; i < count; i++) {
        memset((uint8_t *)buf + i * BLOCK_SIZE, 0, BLOCK_SIZE);
        memcpy((uint8_t *)buf + i * BLOCK_SIZE, &(bnum_t){block + i}, sizeof(bnum_t));
    }
    return (ssize_t)(count * BLOCK_SIZE);
}

static ssize_t big_block_write(struct bdev *dev, const void *buf, bnum_t block, uint count) {
    big_block_last_write = block;
    return (ssize_t)(count * BLOCK_SIZE);
}

// The byte offset has to be turned into a block number at off_t width, or an access
// beyond 4GB lands in the first 4GB of the device.
static bool deblock_offset_no_truncation(void) {
    BEGIN_TEST;

    bio_initialize_bdev(&big_block_dev, "big_block", BLOCK_SIZE, 16 * 1024 * 1024,
                        0, NULL, BIO_FLAGS_NONE);
    big_block_dev.read_block = &big_block_read;
    big_block_dev.write_block = &big_block_write;
    bio_register_device(&big_block_dev);

    bdev_t *dev = bio_open("big_block");
    ASSERT_NONNULL(dev, "failed to open device");

    const bnum_t block = 9 * 1024 * 1024 + 3; // just past 4.5GB
    const off_t offset = (off_t)block * BLOCK_SIZE;
    uint8_t *buf = memalign(CACHE_LINE, 2 * BLOCK_SIZE);
    ASSERT_NONNULL(buf, "");
    bnum_t got;

    // whole blocks
    EXPECT_EQ((ssize_t)(2 * BLOCK_SIZE), bio_read(dev, buf, offset, 2 * BLOCK_SIZE), "");
    memcpy(&got, buf, sizeof(got));
    EXPECT_EQ(block, got, "read from the wrong block");
    memcpy(&got, buf + BLOCK_SIZE, sizeof(got));
    EXPECT_EQ(block + 1, got, "read from the wrong block");
    EXPECT_EQ((ssize_t)BLOCK_SIZE, bio_write(dev, buf, offset, BLOCK_SIZE), "");
    EXPECT_EQ(block, big_block_last_write, "wrote the wrong block");

    // part of a block
    big_block_last_write = 0;
    EXPECT_EQ((ssize_t)sizeof(got), bio_read(dev, &got, offset, sizeof(got)), "");
    EXPECT_EQ(block, got, "partial read from the wrong block");
    EXPECT_EQ(16, bio_write(dev, buf, offset + 8, 16), "");
    EXPECT_EQ(block, big_block_last_write, "partial write to the wrong block");

    free(buf);
    bio_close(dev);
    bio_unregister_device(&big_block_dev);

    END_TEST;
}

#define NOR_ERASE_SIZE ((size_t)4096)

static bool nor_memdev_geometry(void) {
    BEGIN_TEST;

    void *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");

    EXPECT_EQ(0, create_nor_membdev("test_nor_geo", mem, TEST_DEVICE_SIZE,
                                    NOR_ERASE_SIZE, 0xff), "");

    bdev_t *dev = bio_open("test_nor_geo");
    ASSERT_NONNULL(dev, "failed to open nor device");

    EXPECT_EQ(TEST_DEVICE_SIZE, dev->total_size, "");
    EXPECT_EQ(BLOCK_SIZE, dev->block_size, "");
    EXPECT_EQ(0xff, dev->erase_byte, "erase byte should survive bdev init");

    // A single uniform region covering the whole device. erase_size is in bytes
    // and erase_shift is its log2; conflating the two is a mistake real drivers
    // have made, so pin both down here.
    ASSERT_EQ((size_t)1, dev->geometry_count, "");
    ASSERT_NONNULL(dev->geometry, "");
    EXPECT_EQ(NOR_ERASE_SIZE, dev->geometry->erase_size, "");
    EXPECT_EQ((size_t)12, dev->geometry->erase_shift, "");
    EXPECT_EQ(NOR_ERASE_SIZE, (size_t)1 << dev->geometry->erase_shift, "");
    EXPECT_EQ((off_t)0, dev->geometry->start, "");
    EXPECT_EQ((off_t)TEST_DEVICE_SIZE, dev->geometry->size, "");

    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

static bool nor_memdev_erase(void) {
    BEGIN_TEST;

    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");
    memset(mem, 0xAA, TEST_DEVICE_SIZE);

    EXPECT_EQ(0, create_nor_membdev("test_nor_erase", mem, TEST_DEVICE_SIZE,
                                    NOR_ERASE_SIZE, 0xff), "");

    bdev_t *dev = bio_open("test_nor_erase");
    ASSERT_NONNULL(dev, "failed to open nor device");

    // erase the second sector only
    EXPECT_EQ((ssize_t)NOR_ERASE_SIZE,
              bio_erase(dev, NOR_ERASE_SIZE, NOR_ERASE_SIZE), "");

    uint8_t *buf = malloc(NOR_ERASE_SIZE);
    ASSERT_NONNULL(buf, "");

    // the erased sector reads back as the erase byte...
    EXPECT_EQ((ssize_t)NOR_ERASE_SIZE,
              bio_read(dev, buf, NOR_ERASE_SIZE, NOR_ERASE_SIZE), "");
    for (size_t i = 0; i < NOR_ERASE_SIZE; i++) {
        if (buf[i] != 0xff) {
            UNITTEST_FAIL_TRACEF("erased byte %zu is %#x, expected 0xff\n", i, buf[i]);
            all_ok = false;
            break;
        }
    }

    // ...and its neighbours are untouched
    EXPECT_EQ((ssize_t)NOR_ERASE_SIZE, bio_read(dev, buf, 0, NOR_ERASE_SIZE), "");
    for (size_t i = 0; i < NOR_ERASE_SIZE; i++) {
        if (buf[i] != 0xAA) {
            UNITTEST_FAIL_TRACEF("sector before erase: byte %zu is %#x\n", i, buf[i]);
            all_ok = false;
            break;
        }
    }
    EXPECT_EQ((ssize_t)NOR_ERASE_SIZE,
              bio_read(dev, buf, 2 * NOR_ERASE_SIZE, NOR_ERASE_SIZE), "");
    for (size_t i = 0; i < NOR_ERASE_SIZE; i++) {
        if (buf[i] != 0xAA) {
            UNITTEST_FAIL_TRACEF("sector after erase: byte %zu is %#x\n", i, buf[i]);
            all_ok = false;
            break;
        }
    }

    // real flash cannot erase part of a sector, so neither can this
    EXPECT_EQ((ssize_t)ERR_INVALID_ARGS,
              bio_erase(dev, 512, NOR_ERASE_SIZE), "unaligned offset");
    EXPECT_EQ((ssize_t)ERR_INVALID_ARGS,
              bio_erase(dev, 0, 512), "length below the erase unit");

    free(buf);
    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

// A device with no erase geometry still supports bio_erase, via the default
// hook, which fills with erase_byte. create_membdev leaves that at zero.
static bool memdev_default_erase(void) {
    BEGIN_TEST;

    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");
    memset(mem, 0xAA, TEST_DEVICE_SIZE);

    EXPECT_EQ(0, create_membdev("test_default_erase", mem, TEST_DEVICE_SIZE), "");

    bdev_t *dev = bio_open("test_default_erase");
    ASSERT_NONNULL(dev, "failed to open device");

    EXPECT_EQ((size_t)0, dev->geometry_count, "");
    EXPECT_EQ(0, dev->erase_byte, "");

    const size_t len = 2 * BLOCK_SIZE;
    EXPECT_EQ((ssize_t)len, bio_erase(dev, BLOCK_SIZE, len), "");

    for (size_t i = 0; i < BLOCK_SIZE; i++) {
        EXPECT_EQ(0xAA, mem[i], "before the erased range");
    }
    for (size_t i = BLOCK_SIZE; i < BLOCK_SIZE + len; i++) {
        EXPECT_EQ(0, mem[i], "inside the erased range");
    }
    for (size_t i = BLOCK_SIZE + len; i < BLOCK_SIZE + len + BLOCK_SIZE; i++) {
        EXPECT_EQ(0xAA, mem[i], "after the erased range");
    }

    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

// A read only device reads and maps like the plain one, and refuses every way
// of changing the memory under it.
static bool ro_memdev_refuses_writes(void) {
    BEGIN_TEST;

    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");
    memset(mem, 0xAA, TEST_DEVICE_SIZE);

    EXPECT_EQ(0, create_ro_membdev("test_bdev_ro", mem, TEST_DEVICE_SIZE), "");

    bdev_t *dev = bio_open("test_bdev_ro");
    ASSERT_NONNULL(dev, "failed to open device");

    uint8_t *buf = malloc(BLOCK_SIZE);
    ASSERT_NONNULL(buf, "failed to allocate buffer");

    EXPECT_EQ((ssize_t)BLOCK_SIZE, bio_read(dev, buf, BLOCK_SIZE, BLOCK_SIZE), "read");
    EXPECT_EQ(0xAA, buf[0], "");
    EXPECT_EQ((ssize_t)BLOCK_SIZE, bio_read_block(dev, buf, 1, 1), "read block");

    void *map_addr = NULL;
    EXPECT_EQ(NO_ERROR, bio_ioctl(dev, BIO_IOCTL_GET_MAP_ADDR, &map_addr), "");
    EXPECT_EQ((uintptr_t)mem, (uintptr_t)map_addr, "");

    memset(buf, 0x55, BLOCK_SIZE);
    EXPECT_EQ(ERR_NOT_SUPPORTED, bio_write(dev, buf, 0, BLOCK_SIZE), "write");
    EXPECT_EQ(ERR_NOT_SUPPORTED, bio_write(dev, buf, 3, 5), "unaligned write");
    EXPECT_EQ(ERR_NOT_SUPPORTED, bio_write_block(dev, buf, 0, 1), "write block");
    EXPECT_EQ(ERR_NOT_SUPPORTED, bio_erase(dev, 0, BLOCK_SIZE), "erase");

    for (size_t i = 0; i < TEST_DEVICE_SIZE; i++) {
        if (mem[i] != 0xAA) {
            EXPECT_EQ(0xAA, mem[i], "the memory is untouched");
            break;
        }
    }

    free(buf);
    bio_close(dev);
    bio_unregister_device(dev);
    free(mem);

    END_TEST;
}

static bool nor_memdev_create_rejects_bad_args(void) {
    BEGIN_TEST;

    uint8_t *mem = memalign(CACHE_LINE, TEST_DEVICE_SIZE);
    ASSERT_NONNULL(mem, "failed to allocate memory");

    EXPECT_EQ(ERR_INVALID_ARGS,
              create_nor_membdev(NULL, mem, TEST_DEVICE_SIZE, NOR_ERASE_SIZE, 0xff),
              "null name");
    EXPECT_EQ(ERR_INVALID_ARGS,
              create_nor_membdev("test_nor_bad", NULL, TEST_DEVICE_SIZE, NOR_ERASE_SIZE, 0xff),
              "null buffer");
    EXPECT_EQ(ERR_INVALID_ARGS,
              create_nor_membdev("test_nor_bad", mem, TEST_DEVICE_SIZE, 3000, 0xff),
              "erase size not a power of 2");
    EXPECT_EQ(ERR_INVALID_ARGS,
              create_nor_membdev("test_nor_bad", mem, TEST_DEVICE_SIZE, 256, 0xff),
              "erase size below the block size");
    EXPECT_EQ(ERR_INVALID_ARGS,
              create_nor_membdev("test_nor_bad", mem, TEST_DEVICE_SIZE - 512,
                                 NOR_ERASE_SIZE, 0xff),
              "size not a whole number of erase units");

    bdev_t *dev = bio_open("test_nor_bad");
    EXPECT_EQ(NULL, dev, "device with invalid args should not be registered");

    free(mem);

    END_TEST;
}

BEGIN_TEST_CASE(bio_tests)
RUN_TEST(basic_read_write)
RUN_TEST(block_read_write)
RUN_TEST(unaligned_read_write)
RUN_TEST(offset_operations)
RUN_TEST(async_read_write)
RUN_TEST(large_transfer)
RUN_TEST(subdev_basic)
RUN_TEST(subdev_write_propagates)
RUN_TEST(subdev_block_ops)
RUN_TEST(subdev_async)
RUN_TEST(subdev_nested)
RUN_TEST(subdev_offset_no_truncation)
RUN_TEST(deblock_offset_no_truncation)
RUN_TEST(trim_block_range_no_wrap)
RUN_TEST(trim_range_no_wrap)
RUN_TEST(unregister_twice)
RUN_TEST(memdev_direct_ops_clamp)
RUN_TEST(memdev_create_rejects_null_args)
RUN_TEST(memdev_ioctl_memory_map)
RUN_TEST(memdev_default_erase)
RUN_TEST(ro_memdev_refuses_writes)
RUN_TEST(nor_memdev_geometry)
RUN_TEST(nor_memdev_erase)
RUN_TEST(nor_memdev_create_rejects_bad_args)
END_TEST_CASE(bio_tests)
