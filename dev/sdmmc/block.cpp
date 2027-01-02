/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include "card.h"

#include <lib/bio.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <new>
#include <stdio.h>
#include <string.h>

#if WITH_LIB_PARTITION
#include <lib/partition.h>
#endif

#define LOCAL_TRACE 0

// The lib/bio side of a card: the user area as one device and each eMMC boot
// partition as another, all backed by the same card object.

namespace sdmmc {

namespace {

constexpr uint32_t SECTOR_SIZE = 512;
constexpr uint64_t MAX_BYTE_ADDRESSED = 1ull << 32;  // what the command argument reaches

} // namespace

ssize_t card::rw_sectors(const bio_handler *h, uint32_t lba, void *buf, uint32_t count, bool write) {
    AutoLock guard(lock_);
    if (h->detached || !present()) {
        return ERR_NOT_FOUND;
    }
    if (count == 0) {
        return 0;
    }
    status_t err = mmc_switch_part(h->part);
    // an earlier transfer that could not be cleaned up leaves the card unable to take CMD6
    if (err != NO_ERROR && recover_transfer()) {
        err = mmc_switch_part(h->part);
    }
    if (err != NO_ERROR) {
        return err;
    }
    err = do_rw(lba, buf, count, write);
    if (err != NO_ERROR) {
        return err;
    }
    return (ssize_t)count * SECTOR_SIZE;
}

ssize_t card::bio_handler::read_block_hook(struct bdev *dev, void *buf, bnum_t block, uint count) {
    bio_handler *h = from_bdev(dev);
    return h->owner->rw_sectors(h, block, buf, count, false);
}

ssize_t card::bio_handler::write_block_hook(struct bdev *dev, const void *buf, bnum_t block,
                                            uint count) {
    bio_handler *h = from_bdev(dev);
    return h->owner->rw_sectors(h, block, const_cast<void *>(buf), count, true);
}

card::bio_handler *card::publish_bdev(const char *bname, uint8_t part, bnum_t sectors) {
    bio_handler *h = new (std::nothrow) bio_handler{};
    if (!h) {
        return nullptr;
    }
    h->owner = this;
    h->owners.store(2, std::memory_order_relaxed);
    h->part = part;
    bio_initialize_bdev(&h->bdev, bname, SECTOR_SIZE, sectors, 0, nullptr, BIO_FLAGS_NONE);
    h->bdev.read_block = &bio_handler::read_block_hook;
    h->bdev.write_block = &bio_handler::write_block_hook;
    h->bdev.close = &bio_handler::close_hook;
    bio_register_device(&h->bdev);
    return h;
}

// Frees the device unless somebody still has it open; their accesses fail from here on.
void card::unpublish_bdev(bio_handler *&h) {
    if (h) {
        h->detached = true;
        bio_unregister_device(&h->bdev);
        h->release();
        h = nullptr;
    }
}

status_t card::publish_bdevs() {
    DEBUG_ASSERT(lock_.is_held());

    const uint64_t sectors = capacity_bytes_ / SECTOR_SIZE;
    if (sectors == 0 || sectors > 0xffffffffull) {
        printf("sdmmc: %s: capacity %llu bytes not representable\n", name(), capacity_bytes_);
        return ERR_NOT_SUPPORTED;
    }
    if (!high_capacity_ && capacity_bytes_ > MAX_BYTE_ADDRESSED) {
        printf("sdmmc: %s: %llu bytes claimed by a byte addressed card\n", name(), capacity_bytes_);
        return ERR_NOT_SUPPORTED;
    }

    user_ = publish_bdev(name(), MMC_PART_ACCESS_USER, (bnum_t)sectors);
    if (!user_) {
        return ERR_NO_MEMORY;
    }

    for (int i = 0; i < 2 && boot_part_bytes_ > 0; i++) {
        char bname[32];
        snprintf(bname, sizeof(bname), "%sboot%d", name(), i);
        boot_[i] = publish_bdev(bname, MMC_PART_ACCESS_BOOT0 + i, boot_part_bytes_ / SECTOR_SIZE);
        if (!boot_[i]) {
            unpublish_bdevs();
            return ERR_NO_MEMORY;
        }
    }

#if WITH_LIB_PARTITION
    // the partition scan reads through bio, which takes the lock again on this thread;
    // probe_lock_ keeps another probe out meanwhile
    lock_.release();
    partition_publish(name(), 0);
    lock_.acquire();
#endif

    return NO_ERROR;
}

void card::unpublish_bdevs() {
#if WITH_LIB_PARTITION
    if (user_) {
        partition_unpublish(name());
    }
#endif
    unpublish_bdev(boot_[0]);
    unpublish_bdev(boot_[1]);
    unpublish_bdev(user_);
}

} // namespace sdmmc
