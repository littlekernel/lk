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

// SD card identification and bus mode selection (Physical Layer 7.10, sections 4.2 - 4.3).

namespace sdmmc {

namespace {

constexpr uint32_t SD_DS_CLOCK_HZ = 25000000;
constexpr uint32_t SD_HS_CLOCK_HZ = 50000000;
constexpr uint32_t SD_SDR50_CLOCK_HZ = 100000000;
constexpr uint32_t SD_SDR104_CLOCK_HZ = 208000000;
constexpr uint32_t SD_DDR50_CLOCK_HZ = 50000000;
constexpr lk_time_t SD_OP_COND_TIMEOUT = 1000;

} // namespace

// CMD8: cards from version 2.00 on answer; the argument is echoed back.
status_t card::sd_send_if_cond(bool *v2) {
    *v2 = false;
    uint32_t r[4];
    status_t err = cmd(CMD8_SEND_IF_COND, IF_COND_VHS_27_36 | IF_COND_CHECK_PATTERN, RSP_R7, r);
    if (err == ERR_TIMED_OUT || err == ERR_CRC_FAIL) {
        // a version 1 card does not know the command
        return NO_ERROR;
    }
    if (err != NO_ERROR) {
        return err;
    }
    if ((r[0] & 0xff) != IF_COND_CHECK_PATTERN) {
        LTRACEF("%s: CMD8 bad check pattern %#x\n", name(), r[0]);
        return ERR_IO;
    }
    *v2 = true;
    return NO_ERROR;
}

// ACMD41 until the card reports it is out of power up.
status_t card::sd_send_op_cond(uint32_t arg, uint32_t *ocr) {
    const lk_time_t start = current_time();
    for (;;) {
        uint32_t r[4];
        status_t err = app_cmd(ACMD41_SD_SEND_OP_COND, arg, RSP_R3, r);
        if (err != NO_ERROR) {
            return err;
        }
        if (r[0] & OCR_BUSY) {
            *ocr = r[0];
            return NO_ERROR;
        }
        if (current_time() - start > SD_OP_COND_TIMEOUT) {
            return ERR_TIMED_OUT;
        }
        thread_sleep(10);
    }
}

// CMD11: move the I/O lines to 1.8V. The card pulls CMD and DAT low while the host
// switches, and releases them once it sees the clock again at the new level.
status_t card::sd_voltage_switch() {
    status_t err = cmd(CMD11_VOLTAGE_SWITCH, 0, RSP_R1);
    if (err != NO_ERROR) {
        return err;
    }
    card_at_1v8_ = true;
    thread_sleep(2);  // at least 1 ms
    if (!host_.card_busy()) {
        LTRACEF("%s: card did not drive DAT low after CMD11\n", name());
        return ERR_IO;
    }

    const uint32_t clock = ios_.clock_hz;
    ios_.clock_hz = 0;
    err = apply_ios();
    if (err != NO_ERROR) {
        return err;
    }

    ios_.vsig = SDMMC_SIGNAL_1V8;
    err = apply_ios();
    if (err != NO_ERROR) {
        LTRACEF("%s: host failed the 1.8V switch (%d)\n", name(), err);
        return err;
    }
    thread_sleep(5);

    ios_.clock_hz = clock;
    err = apply_ios();
    if (err != NO_ERROR) {
        return err;
    }
    thread_sleep(2);  // at least 1 ms

    if (host_.card_busy()) {
        LTRACEF("%s: card still busy after the 1.8V switch\n", name());
        return ERR_IO;
    }
    signalling_1v8_ = true;
    return NO_ERROR;
}

// ACMD51: the 8 byte SD configuration register.
status_t card::sd_read_scr() {
    transfer d{};
    d.buf = scr_;
    d.block_size = sizeof(scr_);
    d.blocks = 1;
    status_t err = app_cmd(ACMD51_SEND_SCR, 0, RSP_R1, nullptr, &d);
    if (err != NO_ERROR) {
        return err;
    }
    sd_spec_ = scr_[0] & SCR_SD_SPEC_MASK;
    supports_cmd23_ = (scr_[2] & SCR_SD_SPEC3) && (scr_[3] & SCR_CMD_SUPPORT_CMD23);
    LTRACEF("%s: scr %02x%02x%02x%02x spec %u bus widths %#x cmd23 %d\n", name(), scr_[0],
            scr_[1], scr_[2], scr_[3], sd_spec_, scr_[1] & 0xf, supports_cmd23_);
    return NO_ERROR;
}

// CMD6 SWITCH_FUNC, leaving the 64 byte status in switch_status_.
status_t card::sd_switch(uint32_t mode, uint32_t group, uint32_t value) {
    transfer d{};
    d.buf = switch_status_;
    d.block_size = sizeof(switch_status_);
    d.blocks = 1;
    return cmd(CMD6_SWITCH, sd_switch_arg(mode, group, value), RSP_R1, nullptr, &d);
}

status_t card::sd_set_bus_width() {
    if (!(scr_[1] & SCR_BUS_WIDTH_4) || !(host_.get_caps().flags & CAP_4BIT)) {
        return NO_ERROR;
    }
    status_t err = app_cmd(ACMD6_SET_BUS_WIDTH, 2, RSP_R1);
    if (err != NO_ERROR) {
        return err;
    }
    return set_bus_width(SDMMC_BUS_WIDTH_4);
}

// Pick the fastest UHS-I access mode the card and host share, highest first, and fall
// back a step whenever the switch or the tuning does not work out.
status_t card::sd_select_uhs() {
    const caps &c = host_.get_caps();

    status_t err = sd_switch(SD_SWITCH_CHECK, SD_SWITCH_GROUP_ACCESS, SD_ACCESS_SDR12);
    if (err != NO_ERROR) {
        return err;
    }
    const uint8_t support = switch_status_[SD_SWITCH_STATUS_GROUP1_SUPPORT_BYTE];
    LTRACEF("%s: uhs group 1 support %#x\n", name(), support);

    struct candidate {
        uint8_t fn;
        uint32_t cap;
        sdmmc_timing timing;
        uint32_t clock;
        bool needs_tuning;
    };
    static const candidate candidates[] = {
        { SD_ACCESS_SDR104, CAP_SDR104, SDMMC_TIMING_UHS_SDR104, SD_SDR104_CLOCK_HZ, true },
        { SD_ACCESS_DDR50, CAP_DDR50, SDMMC_TIMING_UHS_DDR50, SD_DDR50_CLOCK_HZ, false },
        { SD_ACCESS_SDR50, CAP_SDR50, SDMMC_TIMING_UHS_SDR50, SD_SDR50_CLOCK_HZ, false },
        { SD_ACCESS_SDR25, 0, SDMMC_TIMING_UHS_SDR25, SD_HS_CLOCK_HZ, false },
    };

    for (const auto &cand : candidates) {
        if (!(support & (1u << cand.fn))) {
            continue;
        }
        if (cand.cap && !(c.flags & cand.cap)) {
            continue;
        }
        err = sd_switch(SD_SWITCH_SET, SD_SWITCH_GROUP_ACCESS, cand.fn);
        if (err != NO_ERROR) {
            return err;
        }
        if ((switch_status_[SD_SWITCH_STATUS_SELECTION_BYTE] & 0xf) != cand.fn) {
            LTRACEF("%s: card refused access mode %u\n", name(), cand.fn);
            continue;
        }
        err = set_timing(cand.timing, cand.clock);
        if (err != NO_ERROR) {
            return err;
        }
        const bool tune_it = cand.needs_tuning ||
                             (cand.fn == SD_ACCESS_SDR50 && (c.flags & CAP_SDR50_NEEDS_TUNING));
        if (tune_it) {
            err = tune(CMD19_SEND_TUNING_BLOCK);
            if (err != NO_ERROR) {
                printf("sdmmc: %s: tuning failed at %s (%d), stepping down\n", name(),
                       sdmmc_timing_name(cand.timing), err);
                // back to a safe clock before asking the card to change again
                err = set_timing(SDMMC_TIMING_UHS_SDR12, SD_DS_CLOCK_HZ);
                if (err != NO_ERROR) {
                    return err;
                }
                continue;
            }
        }
        return NO_ERROR;
    }

    // nothing beyond the default mode worked, or was offered
    return set_timing(SDMMC_TIMING_UHS_SDR12, SD_DS_CLOCK_HZ);
}

// High speed for a 3.3V card, or the UHS modes once signalling is at 1.8V.
status_t card::sd_select_speed() {
    const caps &c = host_.get_caps();

    if (signalling_1v8_) {
        return sd_select_uhs();
    }

    // CMD6 exists from spec 1.10 on and only with class 10 in the CSD
    const bool has_switch = sd_spec_ >= 1 && (unstuff_bits(raw_csd_, 84, 12) & (1u << 10));
    if (!has_switch || !(c.flags & CAP_SD_HS)) {
        return NO_ERROR;
    }

    status_t err = sd_switch(SD_SWITCH_CHECK, SD_SWITCH_GROUP_ACCESS, SD_ACCESS_SDR25);
    if (err != NO_ERROR) {
        return err;
    }
    if (!(switch_status_[SD_SWITCH_STATUS_GROUP1_SUPPORT_BYTE] & (1u << SD_ACCESS_SDR25))) {
        return NO_ERROR;
    }
    err = sd_switch(SD_SWITCH_SET, SD_SWITCH_GROUP_ACCESS, SD_ACCESS_SDR25);
    if (err != NO_ERROR) {
        return err;
    }
    if ((switch_status_[SD_SWITCH_STATUS_SELECTION_BYTE] & 0xf) != SD_ACCESS_SDR25) {
        LTRACEF("%s: card refused high speed\n", name());
        return NO_ERROR;
    }
    // the card needs 8 clocks at the old rate before the switch takes
    thread_sleep(1);
    return set_timing(SDMMC_TIMING_SD_HS, SD_HS_CLOCK_HZ);
}

status_t card::sd_probe() {
    const caps &c = host_.get_caps();
    type_ = type::sd;

    // Whether to ask for 1.8V signalling. If the switch fails the card is power cycled
    // and identified again without it.
    const bool can_1v8 = (c.flags & CAP_1V8_SIGNALING) &&
                         (c.flags & (CAP_SDR50 | CAP_SDR104 | CAP_DDR50)) &&
                         !(c.flags & CAP_FIXED_1V8);
    bool try_1v8 = can_1v8;

    // A card met at 1.8V (it never lost power since it switched) is identified there
    // without CMD11; if that does not work out the attempt is repeated from 3.3V.
    if (start_at_1v8_) {
        try_1v8 = false;
        signalling_1v8_ = true;
    }

    for (int attempt = 0; attempt < 3; attempt++) {
        status_t err = go_idle();
        if (err != NO_ERROR) {
            return err;
        }

        err = sd_send_if_cond(&sd_v2_);
        if (err == NO_ERROR) {
            uint32_t arg = c.ocr_avail & OCR_VDD_27_36;
            if (sd_v2_) {
                arg |= OCR_HCS | OCR_XPC;
                if (try_1v8) {
                    arg |= OCR_S18;
                }
            }
            err = sd_send_op_cond(arg, &ocr_);
        }
        if (err != NO_ERROR) {
            if (signalling_1v8_ && start_at_1v8_) {
                LTRACEF("%s: no answer at 1.8V (%d), retrying at 3.3V\n", name(), err);
                start_at_1v8_ = false;
                signalling_1v8_ = false;
                try_1v8 = can_1v8;
                power_off();
                err = power_up(SDMMC_SIGNAL_3V3);
                if (err != NO_ERROR) {
                    return err;
                }
                continue;
            }
            // CMD55 not answered: not an SD card at all
            LTRACEF("%s: CMD8 or ACMD41 failed (%d)\n", name(), err);
            return err == ERR_TIMED_OUT || err == ERR_NOT_SUPPORTED ? ERR_NOT_FOUND : err;
        }
        if (!signalling_1v8_) {
            card_at_1v8_ = false;
        }
        high_capacity_ = sd_v2_ && (ocr_ & OCR_HCS);

        if (try_1v8 && (ocr_ & OCR_S18)) {
            err = sd_voltage_switch();
            if (err != NO_ERROR) {
                printf("sdmmc: %s: 1.8V switch failed (%d), retrying at 3.3V\n", name(), err);
                try_1v8 = false;
                power_off();
                err = power_up(SDMMC_SIGNAL_3V3);
                if (err != NO_ERROR) {
                    return err;
                }
                continue;
            }
        }
        break;
    }

    status_t err = all_send_cid();
    if (err != NO_ERROR) {
        return err;
    }

    uint32_t r[4];
    err = cmd(CMD3_SEND_RELATIVE_ADDR, 0, RSP_R6, r);
    if (err != NO_ERROR) {
        return err;
    }
    rca_ = r[0] >> 16;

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

    if (!high_capacity_) {
        err = set_blocklen(512);
        if (err != NO_ERROR) {
            return err;
        }
    }

    err = sd_read_scr();
    if (err != NO_ERROR) {
        return err;
    }

    // the DAT3 card detect pull-up is in the way of a 4 bit bus
    err = app_cmd(ACMD42_SET_CLR_CARD_DETECT, 0, RSP_R1);
    if (err != NO_ERROR) {
        return err;
    }

    err = sd_set_bus_width();
    if (err != NO_ERROR) {
        return err;
    }

    err = set_clock(MIN(tran_speed_hz_ ? tran_speed_hz_ : SD_DS_CLOCK_HZ, SD_DS_CLOCK_HZ));
    if (err != NO_ERROR) {
        return err;
    }

    return sd_select_speed();
}

} // namespace sdmmc
