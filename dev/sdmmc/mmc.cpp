/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include "card.h"

#include <kernel/thread.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <platform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOCAL_TRACE 0

// MMC / eMMC identification and bus mode selection (JESD84-B51 sections 6.4 and 6.6).

namespace sdmmc {

namespace {

constexpr uint8_t PART_UNKNOWN = 0xff;  // matches no MMC_PART_ACCESS_*, so the next access switches
constexpr uint32_t MMC_LEGACY_CLOCK_HZ = 26000000;
constexpr uint32_t MMC_HS_CLOCK_HZ = 52000000;
constexpr uint32_t MMC_HS200_CLOCK_HZ = 200000000;
constexpr uint32_t MMC_HS400_CLOCK_HZ = 200000000;
constexpr lk_time_t MMC_OP_COND_TIMEOUT = 1000;

uint32_t ext_csd_u32(const uint8_t *e, unsigned off) {
    return e[off] | (e[off + 1] << 8) | (e[off + 2] << 16) | ((uint32_t)e[off + 3] << 24);
}

} // namespace

// CMD1 until the card reports it is out of power up.
status_t card::mmc_send_op_cond() {
    const caps &c = host_.get_caps();

    // first ask what the card wants, then negotiate with what the host has
    uint32_t r[4];
    status_t err = cmd(CMD1_SEND_OP_COND, 0, RSP_R3, r);
    if (err != NO_ERROR) {
        return err;
    }
    uint32_t arg = r[0] & c.ocr_avail & OCR_VDD_MASK;
    if (arg == 0) {
        arg = r[0] & OCR_VDD_MASK;
    }
    arg |= OCR_MMC_SECTOR;

    const lk_time_t start = current_time();
    for (;;) {
        err = cmd(CMD1_SEND_OP_COND, arg, RSP_R3, r);
        if (err != NO_ERROR) {
            return err;
        }
        if (r[0] & OCR_BUSY) {
            ocr_ = r[0];
            high_capacity_ = (ocr_ & OCR_MMC_ACCESS_MODE_MASK) == OCR_MMC_SECTOR;
            return NO_ERROR;
        }
        if (current_time() - start > MMC_OP_COND_TIMEOUT) {
            return ERR_TIMED_OUT;
        }
        thread_sleep(10);
    }
}

status_t card::mmc_read_ext_csd() {
    transfer d{};
    d.buf = ext_csd_;
    d.block_size = EXT_CSD_SIZE;
    d.blocks = 1;
    return cmd(CMD8_SEND_EXT_CSD, 0, RSP_R1, nullptr, &d);
}

// CMD6 write of one EXT_CSD byte, then wait for the card to finish applying it.
status_t card::mmc_switch(uint8_t index, uint8_t value) {
    uint32_t r[4]{};
    status_t err = cmd(CMD6_SWITCH, mmc_switch_arg(index, value), RSP_R1B, r);
    if (err != NO_ERROR) {
        return err;
    }
    uint32_t status = r[0];
    err = wait_for_tran(cmd6_timeout_ms_, &status);
    if (err != NO_ERROR) {
        return err;
    }
    if (status & R1_SWITCH_ERROR) {
        LTRACEF("%s: switch %u=%#x rejected\n", name(), index, value);
        return ERR_NOT_SUPPORTED;
    }
    ext_csd_[index] = value;
    return NO_ERROR;
}

// Widen the bus, verifying each attempt by reading EXT_CSD back over it.
status_t card::mmc_select_bus_width() {
    const caps &c = host_.get_caps();
    if (mmc_spec_vers_ < 4) {
        return NO_ERROR;
    }

    struct choice {
        uint32_t cap;
        uint8_t value;
        sdmmc_bus_width width;
    };
    static const choice choices[] = {
        { CAP_8BIT, MMC_BUS_WIDTH_8, SDMMC_BUS_WIDTH_8 },
        { CAP_4BIT, MMC_BUS_WIDTH_4, SDMMC_BUS_WIDTH_4 },
    };
    const uint32_t sec_count = ext_csd_u32(ext_csd_, EXT_CSD_SEC_COUNT);

    for (const auto &ch : choices) {
        if (!(c.flags & ch.cap)) {
            continue;
        }
        status_t err = mmc_switch(EXT_CSD_BUS_WIDTH, ch.value);
        if (err != NO_ERROR) {
            continue;
        }
        err = set_bus_width(ch.width);
        if (err != NO_ERROR) {
            return err;
        }
        err = mmc_read_ext_csd();
        if (err == NO_ERROR && ext_csd_u32(ext_csd_, EXT_CSD_SEC_COUNT) == sec_count) {
            return NO_ERROR;
        }
        LTRACEF("%s: bus width %u did not verify (%d)\n", name(), ch.value, err);
        // undo and try the next narrower width
        err = set_bus_width(SDMMC_BUS_WIDTH_1);
        if (err != NO_ERROR) {
            return err;
        }
        err = mmc_switch(EXT_CSD_BUS_WIDTH, MMC_BUS_WIDTH_1);
        if (err != NO_ERROR) {
            return err;
        }
        // the failed attempt left junk in ext_csd_
        err = mmc_read_ext_csd();
        if (err != NO_ERROR) {
            return err;
        }
    }
    return NO_ERROR;
}

status_t card::mmc_select_hs() {
    const caps &c = host_.get_caps();
    const uint8_t dt = ext_csd_[EXT_CSD_DEVICE_TYPE];
    if (mmc_spec_vers_ < 4 || !(c.flags & CAP_MMC_HS) ||
        !(dt & (MMC_DEVICE_TYPE_HS26 | MMC_DEVICE_TYPE_HS52))) {
        return NO_ERROR;
    }
    status_t err = mmc_switch(EXT_CSD_HS_TIMING, MMC_HS_TIMING_HS);
    if (err == ERR_NOT_SUPPORTED) {
        return NO_ERROR;  // refused: stay at the legacy timing
    }
    if (err != NO_ERROR) {
        return err;
    }
    return set_timing(SDMMC_TIMING_MMC_HS,
                      (dt & MMC_DEVICE_TYPE_HS52) ? MMC_HS_CLOCK_HZ : MMC_LEGACY_CLOCK_HZ);
}

// From high speed to HS200: 1.8V signalling, HS_TIMING = 2, 200 MHz, tune.
status_t card::mmc_select_hs200() {
    if (!signalling_1v8_) {
        ios_.vsig = SDMMC_SIGNAL_1V8;
        status_t err = apply_ios();
        if (err != NO_ERROR) {
            return err;
        }
        signalling_1v8_ = true;
    }
    status_t err = mmc_switch(EXT_CSD_HS_TIMING, MMC_HS_TIMING_HS200);
    if (err != NO_ERROR) {
        return err;
    }
    err = set_timing(SDMMC_TIMING_MMC_HS200, MMC_HS200_CLOCK_HZ);
    if (err != NO_ERROR) {
        return err;
    }
    err = tune(CMD21_SEND_TUNING_BLOCK_HS200);
    if (err != NO_ERROR) {
        return err;
    }
    return send_status(nullptr);
}

// From high speed to HS400 with enhanced strobe: no tuning, the card drives the strobe.
status_t card::mmc_select_hs400es() {
    if (!signalling_1v8_) {
        ios_.vsig = SDMMC_SIGNAL_1V8;
        status_t err = apply_ios();
        if (err != NO_ERROR) {
            return err;
        }
        signalling_1v8_ = true;
    }
    status_t err = mmc_switch(EXT_CSD_BUS_WIDTH,
                              MMC_BUS_WIDTH_8_DDR | MMC_BUS_WIDTH_ENHANCED_STROBE);
    if (err != NO_ERROR) {
        return err;
    }
    err = mmc_switch(EXT_CSD_HS_TIMING, MMC_HS_TIMING_HS400);
    if (err != NO_ERROR) {
        return err;
    }
    err = set_timing(SDMMC_TIMING_MMC_HS400ES, MMC_HS400_CLOCK_HZ);
    if (err != NO_ERROR) {
        return err;
    }
    return send_status(nullptr);
}

// From tuned HS200 to HS400: drop to high speed, switch to DDR, then HS_TIMING = 3.
status_t card::mmc_select_hs400() {
    status_t err = set_timing(SDMMC_TIMING_MMC_HS200, MMC_HS_CLOCK_HZ);
    if (err != NO_ERROR) {
        return err;
    }
    err = mmc_switch(EXT_CSD_HS_TIMING, MMC_HS_TIMING_HS);
    if (err != NO_ERROR) {
        return err;
    }
    err = set_timing(SDMMC_TIMING_MMC_HS, MMC_HS_CLOCK_HZ);
    if (err != NO_ERROR) {
        return err;
    }
    err = mmc_switch(EXT_CSD_BUS_WIDTH, MMC_BUS_WIDTH_8_DDR);
    if (err != NO_ERROR) {
        return err;
    }
    err = mmc_switch(EXT_CSD_HS_TIMING, MMC_HS_TIMING_HS400);
    if (err != NO_ERROR) {
        return err;
    }
    err = set_timing(SDMMC_TIMING_MMC_HS400, MMC_HS400_CLOCK_HZ);
    if (err != NO_ERROR) {
        return err;
    }
    return send_status(nullptr);
}

// Point the card's user/boot access at part (MMC_PART_ACCESS_*).
status_t card::mmc_switch_part(uint8_t part) {
    if (part == current_part_) {
        return NO_ERROR;
    }
    if (type_ != type::mmc) {
        return ERR_NOT_SUPPORTED;
    }
    const uint8_t value = (ext_csd_[EXT_CSD_PART_CONFIG] & ~MMC_PART_ACCESS_MASK) | part;
    const uint32_t saved_timeout = cmd6_timeout_ms_;
    cmd6_timeout_ms_ = part_switch_ms_;
    status_t err = mmc_switch(EXT_CSD_PART_CONFIG, value);
    cmd6_timeout_ms_ = saved_timeout;
    if (err != NO_ERROR) {
        current_part_ = PART_UNKNOWN;  // it may have switched all the same
        return err;
    }
    current_part_ = part;
    return NO_ERROR;
}

// With allow_fast false the card is left at high speed or below.
status_t card::mmc_probe(bool allow_fast) {
    const caps &c = host_.get_caps();
    type_ = type::mmc;
    signalling_1v8_ = (c.flags & CAP_FIXED_1V8);

    status_t err = go_idle();
    if (err != NO_ERROR) {
        return err;
    }

    err = mmc_send_op_cond();
    if (err != NO_ERROR) {
        LTRACEF("%s: CMD1 failed (%d)\n", name(), err);
        return err == ERR_TIMED_OUT ? ERR_NOT_FOUND : err;
    }

    err = all_send_cid();
    if (err != NO_ERROR) {
        return err;
    }

    rca_ = 1;
    err = cmd(CMD3_SEND_RELATIVE_ADDR, (uint32_t)rca_ << 16, RSP_R1);
    if (err != NO_ERROR) {
        return err;
    }

    err = send_csd();
    if (err != NO_ERROR) {
        return err;
    }
    err = parse_csd();
    if (err != NO_ERROR) {
        return err;
    }

    err = select_card(true);
    if (err != NO_ERROR) {
        return err;
    }

    if (mmc_spec_vers_ >= 4) {
        err = mmc_read_ext_csd();
        if (err != NO_ERROR) {
            return err;
        }
        const uint32_t sec_count = ext_csd_u32(ext_csd_, EXT_CSD_SEC_COUNT);
        if (capacity_bytes_ == 0 || (sec_count && high_capacity_)) {
            capacity_bytes_ = (uint64_t)sec_count * 512;
        }
        if (ext_csd_[EXT_CSD_DATA_SECTOR_SIZE] != 0) {
            // takes transfers in aligned groups of 8 sectors only
            printf("sdmmc: %s: native 4KB sector mode is not supported\n", name());
            return ERR_NOT_SUPPORTED;
        }
        boot_part_bytes_ = ext_csd_[EXT_CSD_BOOT_SIZE_MULT] * MMC_BOOT_PARTITION_UNIT;
        rpmb_bytes_ = ext_csd_[EXT_CSD_RPMB_SIZE_MULT] * MMC_RPMB_PARTITION_UNIT;
        if (ext_csd_[EXT_CSD_GENERIC_CMD6_TIME]) {
            cmd6_timeout_ms_ = ext_csd_[EXT_CSD_GENERIC_CMD6_TIME] * 10;
        }
        if (ext_csd_[EXT_CSD_PARTITION_SWITCH_TIME]) {
            part_switch_ms_ = ext_csd_[EXT_CSD_PARTITION_SWITCH_TIME] * 10;
        }
        current_part_ = ext_csd_[EXT_CSD_PART_CONFIG] & MMC_PART_ACCESS_MASK;
        supports_cmd23_ = true;
        LTRACEF("%s: ext_csd rev %u sec_count %u device_type %#x\n", name(), ext_csd_[EXT_CSD_REV],
                sec_count, ext_csd_[EXT_CSD_DEVICE_TYPE]);
    }

    if (!high_capacity_) {
        err = set_blocklen(512);
        if (err != NO_ERROR) {
            return err;
        }
    }

    err = set_clock(MIN(tran_speed_hz_ ? tran_speed_hz_ : MMC_LEGACY_CLOCK_HZ, MMC_LEGACY_CLOCK_HZ));
    if (err != NO_ERROR) {
        return err;
    }

    err = mmc_select_bus_width();
    if (err != NO_ERROR) {
        return err;
    }

    err = mmc_select_hs();
    if (err != NO_ERROR) {
        return err;
    }

    // the 200 MHz modes, each needing 1.8V signalling and an 8 or 4 bit bus
    const uint8_t dt = ext_csd_[EXT_CSD_DEVICE_TYPE];
    const bool can_1v8 = signalling_1v8_ || (c.flags & CAP_1V8_SIGNALING);
    const bool eight_bit = ios_.width == SDMMC_BUS_WIDTH_8;
    if (allow_fast && ios_.timing == SDMMC_TIMING_MMC_HS && can_1v8 && ios_.width != SDMMC_BUS_WIDTH_1) {
        if (eight_bit && (dt & MMC_DEVICE_TYPE_HS400_1V8) && (c.flags & CAP_HS400ES) &&
            (ext_csd_[EXT_CSD_STROBE_SUPPORT] & 1)) {
            mmc_tried_fast_ = true;
            err = mmc_select_hs400es();
            if (err != NO_ERROR) {
                printf("sdmmc: %s: HS400ES failed (%d)\n", name(), err);
                return err;
            }
        } else if ((dt & MMC_DEVICE_TYPE_HS200_1V8) && (c.flags & CAP_HS200)) {
            mmc_tried_fast_ = true;
            err = mmc_select_hs200();
            if (err != NO_ERROR) {
                printf("sdmmc: %s: HS200 failed (%d)\n", name(), err);
                return err;
            }
            if (eight_bit && (dt & MMC_DEVICE_TYPE_HS400_1V8) && (c.flags & CAP_HS400)) {
                err = mmc_select_hs400();
                if (err != NO_ERROR) {
                    printf("sdmmc: %s: HS400 failed (%d)\n", name(), err);
                    return err;
                }
            }
        }
    }

    return NO_ERROR;
}

} // namespace sdmmc
