/*
 * Copyright (c) 2026 Kuan-Wei Chiu <visitorckw@gmail.com>
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

#include <dev/virtio/rng.h>

#include <algorithm>

#include <dev/virtio/virtio-device.h>
#include <dev/virtio/virtio_ring.h>
#include <kernel/event.h>
#include <kernel/thread.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/init.h>
#include <lk/trace.h>
#include <stdlib.h>
#include <string.h>

#if WITH_KERNEL_VM
#include <kernel/vm.h>
#endif

#define LOCAL_TRACE 0

namespace {

constexpr uint16_t RNG_QUEUE_INDEX = 0;

struct virtio_rng_state {
    virtio_device *dev;
    volatile size_t last_rx_len;
    event_t irq_wait;
    bool initialized;
};

virtio_rng_state rng;

enum handler_return virtio_rng_irq(virtio_device *dev, uint ring_index, const vring_used_elem *e) {
    LTRACEF("IRQ received on ring %u\n", ring_index);
    if (ring_index == RNG_QUEUE_INDEX && e) {
        rng.last_rx_len = e->len;
        rng.dev->virtio_free_desc(RNG_QUEUE_INDEX, e->id);

        if (event_signal(&rng.irq_wait, false) > 0) {
            return INT_RESCHEDULE;
        }
    }

    return INT_NO_RESCHEDULE;
}

} // namespace

status_t virtio_rng_init(virtio_device *dev) {
    LTRACE_ENTRY;

    rng.dev = dev;
    rng.initialized = false;
    rng.last_rx_len = 0;
    event_init(&rng.irq_wait, false, 0);

    /* start from a known reset state */
    dev->bus()->virtio_reset_device();

    const bool modern = dev->config_is_modern();
    dprintf(INFO, "virtio-rng: modern config %u, expecting %s-endian config\n",
            modern, modern ? "little" : "native");

    /* ack and set the driver status bit. The transport negotiates the mandatory
     * VERSION_1 bit for us on the modern transports. */
    dev->bus()->virtio_status_acknowledge_driver();

    /* virtio-rng has no device specific feature bits to negotiate, so the feature set is
     * already final here. Confirm it before configuring the queue: the spec requires
     * FEATURES_OK to be set and read back before any queue is touched. */
    status_t err = dev->bus()->virtio_status_features_ok();
    if (err != NO_ERROR) {
        TRACEF("virtio-rng: device rejected feature negotiation\n");
        return err;
    }

    /* only one request is ever outstanding, so any ring the device offers is enough.
     * QEMU's virtio-rng has an 8 entry queue. */
    uint16_t ring_len = std::min<uint16_t>(32, dev->bus()->virtio_queue_max_size(RNG_QUEUE_INDEX));
    err = dev->virtio_alloc_ring(RNG_QUEUE_INDEX, ring_len);
    if (err != NO_ERROR) {
        TRACEF("virtio-rng: Failed to allocate virtqueue\n");
        return err;
    }

    dev->set_irq_callbacks(virtio_rng_irq, nullptr);
    dev->bus()->unmask_interrupt();

    dev->bus()->virtio_status_driver_ok();
    rng.initialized = true;

    dprintf(INFO, "virtio-rng: initialized successfully\n");
    return NO_ERROR;
}

ssize_t virtio_rng_read(void *buf, size_t len) {
    if (!rng.initialized || len == 0) {
        return ERR_NOT_CONFIGURED;
    }

    vaddr_t v_start = (vaddr_t)buf;
    vaddr_t v_end = v_start + len - 1;
    if ((v_start / PAGE_SIZE) != (v_end / PAGE_SIZE)) {
        return ERR_INVALID_ARGS;
    }

#if WITH_KERNEL_VM
    paddr_t paddr = vaddr_to_paddr(buf);
    if (!paddr) {
        return ERR_INVALID_ARGS;
    }
#else
    paddr_t paddr = (paddr_t)buf;
#endif

    uint16_t desc_idx = rng.dev->virtio_alloc_desc(RNG_QUEUE_INDEX);
    if (desc_idx == 0xffff) {
        return ERR_NO_MEMORY;
    }

    vring_desc *desc = rng.dev->virtio_desc_index_to_desc(RNG_QUEUE_INDEX, desc_idx);
    desc->addr = paddr;
    desc->len = (uint32_t)len;
    desc->flags = VRING_DESC_F_WRITE;

    rng.last_rx_len = 0;
    event_unsignal(&rng.irq_wait);

    rng.dev->virtio_submit_chain(RNG_QUEUE_INDEX, desc_idx);
    rng.dev->bus()->virtio_kick(RNG_QUEUE_INDEX);

    event_wait(&rng.irq_wait);

    size_t rx_len = rng.last_rx_len;

    return rx_len;
}

namespace {

void seed_system_prng(uint level) {
    // aligned to its size, so it doesn't cross a page
    alignas(RAND_SEED_SIZE) uint8_t seed[RAND_SEED_SIZE];

    if (!rng.initialized) {
        return;
    }

    // the device may return less than was asked for
    size_t len = 0;
    while (len < sizeof(seed)) {
        const ssize_t bytes_read = virtio_rng_read(seed + len, sizeof(seed) - len);
        if (bytes_read <= 0 || (size_t)bytes_read > sizeof(seed) - len) {
            dprintf(INFO, "virtio-rng: Failed to seed system PRNG\n");
            return;
        }
        len += bytes_read;
    }

    if (LOCAL_TRACE) {
        hexdump8(seed, sizeof(seed));
    }
    rand_add_seed(seed, sizeof(seed));
    dprintf(INFO, "virtio-rng: System PRNG seeded with hardware entropy\n");
}

LK_INIT_HOOK(virtio_rng_seed, seed_system_prng, LK_INIT_LEVEL_TARGET + 1);

} // namespace
