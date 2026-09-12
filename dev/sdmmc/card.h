/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <atomic>
#include <dev/sdmmc/host.h>
#include <dev/sdmmc/protocol.h>
#include <kernel/mutex.h>
#include <lib/bio.h>
#include <lk/compiler.h>
#include <lk/cpp.h>
#include <lktl/list.h>
#include <stdint.h>
#include <sys/types.h>
#include <type_traits>

namespace sdmmc {

// One slot: the host driving it and whatever card was found there. Everything the
// core does on the bus goes through here, serialized by lock_.
class card final : public lk::list_hook<> {
  public:
    explicit card(host &h);
    ~card();
    DISALLOW_COPY_ASSIGN_AND_MOVE(card);

    enum class type : uint8_t { none, sd, mmc };

    // Identify the card and publish its block devices. ERR_NOT_FOUND if nothing answers.
    status_t probe();

    host &get_host() { return host_; }
    const char *name() const { return host_.name(); }
    type card_type() const { return type_; }
    bool present() const { return type_ != type::none; }
    const ios &current_ios() const { return ios_; }
    uint64_t capacity_bytes() const { return capacity_bytes_; }

    // Print the card's identification to the console.
    void dump();

    // Re-run tuning at the current timing (console helper).
    status_t retune();

  private:
    // command layer (card.cpp)
    status_t cmd(uint8_t opcode, uint32_t arg, uint32_t flags, uint32_t *resp = nullptr,
                 transfer *d = nullptr, stop_mode stop = stop_mode::none, uint32_t sbc = 0);
    status_t app_cmd(uint8_t opcode, uint32_t arg, uint32_t flags, uint32_t *resp = nullptr,
                     transfer *d = nullptr);
    status_t go_idle();
    status_t send_status(uint32_t *status);
    status_t select_card(bool select);
    status_t set_blocklen(uint32_t len);
    status_t wait_for_tran(lk_time_t timeout, uint32_t *seen = nullptr);
    bool recover_transfer();
    status_t all_send_cid();
    status_t send_csd();
    status_t apply_ios();
    status_t set_clock(uint32_t hz);
    status_t set_bus_width(sdmmc_bus_width w);
    status_t set_timing(sdmmc_timing t, uint32_t hz);
    status_t power_up(sdmmc_signal_voltage vsig);
    status_t power_off();
    status_t do_rw(uint32_t lba, void *buf, uint32_t count, bool write);
    status_t tune(uint8_t opcode);
    uint32_t clamp_clock(uint32_t hz) const;
    void reset_state();
    void decode_cid();
    status_t parse_csd();

    // sd.cpp
    status_t sd_probe();
    status_t sd_send_if_cond(bool *v2);
    status_t sd_send_op_cond(uint32_t arg, uint32_t *ocr);
    status_t sd_voltage_switch();
    status_t sd_read_scr();
    status_t sd_switch(uint32_t mode, uint32_t group, uint32_t value);
    status_t sd_set_bus_width();
    status_t sd_select_speed();
    status_t sd_select_uhs();

    // mmc.cpp
    status_t mmc_probe(bool allow_fast);
    status_t mmc_send_op_cond();
    status_t mmc_read_ext_csd();
    status_t mmc_switch(uint8_t index, uint8_t value);
    status_t mmc_select_bus_width();
    status_t mmc_select_hs();
    status_t mmc_select_hs200();
    status_t mmc_select_hs400es();
    status_t mmc_select_hs400();
    status_t mmc_switch_part(uint8_t part);

    // block.cpp
    status_t publish_bdevs();
    void unpublish_bdevs();

    host &host_;
    Mutex probe_lock_;                // one probe at a time; taken before lock_
    Mutex lock_;
    ios ios_{};
    type type_ = type::none;

    // identification
    uint16_t rca_ = 0;
    uint32_t ocr_ = 0;
    bool high_capacity_ = false;      // block rather than byte addressing
    bool signalling_1v8_ = false;     // the I/O lines are at 1.8V
    bool start_at_1v8_ = false;       // identify at 1.8V without asking: the card never left it
    bool card_at_1v8_ = false;        // accepted CMD11 and has not been met at 3.3V since; kept
                                      // across a failed probe
    bool mmc_tried_fast_ = false;     // mmc_probe() got as far as a 200 MHz mode
    bool supports_cmd23_ = false;
    bool sd_v2_ = false;              // answered CMD8
    uint8_t sd_spec_ = 0;             // SCR SD_SPEC
    uint8_t mmc_spec_vers_ = 0;       // CSD SPEC_VERS
    uint8_t current_part_ = MMC_PART_ACCESS_USER;
    uint32_t raw_cid_[4]{};
    uint32_t raw_csd_[4]{};
    uint64_t capacity_bytes_ = 0;
    uint32_t boot_part_bytes_ = 0;
    uint32_t rpmb_bytes_ = 0;
    uint32_t tran_speed_hz_ = 0;      // CSD TRAN_SPEED, the legacy clock ceiling
    uint32_t cmd6_timeout_ms_ = 500;  // MMC GENERIC_CMD6_TIME
    uint32_t part_switch_ms_ = 500;   // MMC PARTITION_SWITCH_TIME
    uint8_t mid_ = 0;
    uint16_t oid_ = 0;
    char pnm_[8]{};
    uint8_t prv_ = 0;
    uint32_t psn_ = 0;
    uint16_t mdt_ = 0;

    // data buffers the card fills in; kept here so nothing lands on a stack
    uint8_t ext_csd_[EXT_CSD_SIZE] __ALIGNED(8){};
    uint8_t switch_status_[64] __ALIGNED(8){};
    uint8_t scr_[8] __ALIGNED(8){};

    // bio glue: a bdev_t at offset 0 so the hooks can get back here. On the heap, one per
    // published device, because a holder may keep it open past the card it was made for, and
    // 'bio remove' may close it while the card still points to it. Freed when both bio and the
    // card are done with it.
    struct bio_handler final {
        bdev_t bdev;
        card *owner;
        uint8_t part;       // MMC_PART_ACCESS_* this device maps to
        bool detached;      // unpublished: every access fails. Guarded by the card's lock
        std::atomic<int> owners;  // bio until the last close, and the card until unpublished

        void release() {
            if (owners.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                delete this;
            }
        }

        static bio_handler *from_bdev(bdev_t *b) { return reinterpret_cast<bio_handler *>(b); }
        static ssize_t read_block_hook(struct bdev *dev, void *buf, bnum_t block, uint count);
        static ssize_t write_block_hook(struct bdev *dev, const void *buf, bnum_t block, uint count);
        static void close_hook(struct bdev *dev) { from_bdev(dev)->release(); }
    };
    static_assert(std::is_standard_layout<bio_handler>::value, "");
    static_assert(offsetof(bio_handler, bdev) == 0, "");

    bio_handler *publish_bdev(const char *bname, uint8_t part, bnum_t sectors);
    static void unpublish_bdev(bio_handler *&h);
    ssize_t rw_sectors(const bio_handler *h, uint32_t lba, void *buf, uint32_t count, bool write);

    bio_handler *user_ = nullptr;
    bio_handler *boot_[2]{};
};

// the registry of slots (host.cpp)
void for_each_card(void (*fn)(card &));
card *card_by_name(const char *name);

} // namespace sdmmc
