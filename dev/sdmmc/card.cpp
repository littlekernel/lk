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

namespace sdmmc {

namespace {

constexpr uint32_t INIT_CLOCK_HZ = 400000;
constexpr uint32_t SECTOR_SIZE = 512;
constexpr lk_time_t WRITE_BUSY_TIMEOUT = 10000;  // worn cards can be far slower than the spec

// CSD TRAN_SPEED: [2:0] unit, [6:3] time value
uint32_t tran_speed_to_hz(uint32_t tran_speed) {
    static const uint32_t unit[8] = { 10000, 100000, 1000000, 10000000, 0, 0, 0, 0 };
    static const uint8_t mult[16] = { 0, 10, 12, 13, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 70, 80 };
    return unit[tran_speed & 7] * mult[(tran_speed >> 3) & 0xf];
}

} // namespace

card::card(host &h) : host_(h) {}

card::~card() {
    AutoLock guard(lock_);
    unpublish_bdevs();
}

void card::reset_state() {
    type_ = type::none;
    ios_ = ios{};
    rca_ = 0;
    ocr_ = 0;
    high_capacity_ = false;
    signalling_1v8_ = false;
    start_at_1v8_ = false;
    mmc_tried_fast_ = false;
    supports_cmd23_ = false;
    sd_v2_ = false;
    sd_spec_ = 0;
    mmc_spec_vers_ = 0;
    current_part_ = MMC_PART_ACCESS_USER;
    memset(raw_cid_, 0, sizeof(raw_cid_));
    memset(raw_csd_, 0, sizeof(raw_csd_));
    capacity_bytes_ = 0;
    boot_part_bytes_ = 0;
    rpmb_bytes_ = 0;
    tran_speed_hz_ = 0;
    cmd6_timeout_ms_ = 500;
    part_switch_ms_ = 500;
    memset(ext_csd_, 0, sizeof(ext_csd_));
    memset(scr_, 0, sizeof(scr_));
    memset(switch_status_, 0, sizeof(switch_status_));
}

// Issue one command through the host and check what the card said about it.
status_t card::cmd(uint8_t opcode, uint32_t arg, uint32_t flags, uint32_t *resp, transfer *d,
                   stop_mode stop, uint32_t sbc) {
    DEBUG_ASSERT(lock_.is_held());

    request req{};
    req.cmd.opcode = opcode;
    req.cmd.arg = arg;
    req.cmd.flags = flags;
    req.data = d;
    req.stop = stop;
    req.sbc_count = sbc;

    status_t err = host_.request(req);
    LTRACEF("%s: CMD%u arg %#x flags %#x -> err %d resp %#x\n", name(), opcode, arg, flags, err,
            req.cmd.resp[0]);
    if (err != NO_ERROR) {
        return err;
    }
    if (resp) {
        memcpy(resp, req.cmd.resp, sizeof(req.cmd.resp));
    }
    if (d && d->error != NO_ERROR) {
        LTRACEF("%s: CMD%u data error %d\n", name(), opcode, d->error);
        return d->error;
    }
    if (flags & RSP_STATUS) {
        const uint32_t status = req.cmd.resp[0];
        if (status & R1_ILLEGAL_COMMAND) {
            LTRACEF("%s: CMD%u illegal command (status %#x)\n", name(), opcode, status);
            return ERR_NOT_SUPPORTED;
        }
        if (status & R1_STATUS_ERROR_MASK) {
            LTRACEF("%s: CMD%u card status error %#x\n", name(), opcode, status);
            return ERR_IO;
        }
    }
    return NO_ERROR;
}

// CMD55 then an application command.
status_t card::app_cmd(uint8_t opcode, uint32_t arg, uint32_t flags, uint32_t *resp, transfer *d) {
    uint32_t r[4]{};
    status_t err = cmd(CMD55_APP_CMD, (uint32_t)rca_ << 16, RSP_R1, r);
    // ILLEGAL_COMMAND is about the command before this one: a version 1 card reports the
    // CMD8 it did not know here
    if (err != NO_ERROR && err != ERR_NOT_SUPPORTED) {
        return err;
    }
    if (!(r[0] & R1_APP_CMD)) {
        return ERR_NOT_SUPPORTED;
    }
    return cmd(opcode, arg, flags, resp, d);
}

status_t card::go_idle() {
    status_t err = cmd(CMD0_GO_IDLE_STATE, 0, RSP_NONE);
    thread_sleep(1);
    return err;
}

status_t card::send_status(uint32_t *status) {
    uint32_t r[4];
    status_t err = cmd(CMD13_SEND_STATUS, (uint32_t)rca_ << 16, RSP_R1, r);
    if (err == NO_ERROR && status) {
        *status = r[0];
    }
    return err;
}

status_t card::select_card(bool select) {
    if (select) {
        return cmd(CMD7_SELECT_CARD, (uint32_t)rca_ << 16, RSP_R1B);
    }
    return cmd(CMD7_SELECT_CARD, 0, RSP_NONE);
}

status_t card::set_blocklen(uint32_t len) {
    return cmd(CMD16_SET_BLOCKLEN, len, RSP_R1);
}

status_t card::all_send_cid() {
    return cmd(CMD2_ALL_SEND_CID, 0, RSP_R2, raw_cid_);
}

status_t card::send_csd() {
    return cmd(CMD9_SEND_CSD, (uint32_t)rca_ << 16, RSP_R2, raw_csd_);
}

// Wait for the card to leave programming and be ready for the next data command. Status
// bits clear once reported, so any of them showing up on the way are ORed into seen.
status_t card::wait_for_tran(lk_time_t timeout, uint32_t *seen) {
    const lk_time_t start = current_time();
    for (;;) {
        if (!host_.card_busy()) {
            uint32_t status;
            status_t err = send_status(&status);
            if (err != NO_ERROR) {
                return err;
            }
            if (seen) {
                *seen |= status;
            }
            const uint32_t state = r1_current_state(status);
            if (state == R1_STATE_TRAN && (status & R1_READY_FOR_DATA)) {
                return NO_ERROR;
            }
            if (state != R1_STATE_TRAN && state != R1_STATE_PRG && state != R1_STATE_RCV &&
                state != R1_STATE_DATA) {
                LTRACEF("%s: unexpected state %u (status %#x)\n", name(), state, status);
                return ERR_BAD_STATE;
            }
        }
        if (current_time() - start > timeout) {
            return ERR_TIMED_OUT;
        }
        thread_sleep(1);
    }
}

// After a failed transfer the card may still be sending or waiting for data, where it takes
// no new ones. Stop it and wait until it is ready again. False if that did not work out.
bool card::recover_transfer() {
    const lk_time_t start = current_time();
    int unanswered = 0;
    while (unanswered < 3 && current_time() - start < WRITE_BUSY_TIMEOUT) {
        // the state is good even when left over error bits make cmd() fail
        uint32_t r[4]{};
        cmd(CMD13_SEND_STATUS, (uint32_t)rca_ << 16, RSP_R1, r);
        if (r[0] == 0) {
            unanswered++;
            continue;
        }
        const uint32_t state = r1_current_state(r[0]);
        if (state == R1_STATE_TRAN && (r[0] & R1_READY_FOR_DATA)) {
            return true;
        } else if (state == R1_STATE_DATA || state == R1_STATE_RCV) {
            cmd(CMD12_STOP_TRANSMISSION, 0, RSP_R1B | CMD_ABORT);
        } else if (state == R1_STATE_PRG || state == R1_STATE_TRAN) {
            thread_sleep(1);
        } else {
            break;
        }
    }
    LTRACEF("%s: card did not return to the transfer state\n", name());
    return false;
}

status_t card::apply_ios() {
    LTRACEF("%s: clock %u width %d timing %s vsig %d power %d\n", name(), ios_.clock_hz,
            ios_.width, sdmmc_timing_name(ios_.timing), ios_.vsig, ios_.power_on);
    return host_.set_ios(ios_);
}

uint32_t card::clamp_clock(uint32_t hz) const {
    const caps &c = host_.get_caps();
    if (hz > c.f_max_hz) {
        hz = c.f_max_hz;
    }
    if (hz < c.f_min_hz) {
        hz = c.f_min_hz;
    }
    return hz;
}

status_t card::set_clock(uint32_t hz) {
    ios_.clock_hz = clamp_clock(hz);
    return apply_ios();
}

status_t card::set_bus_width(sdmmc_bus_width w) {
    ios_.width = w;
    return apply_ios();
}

status_t card::set_timing(sdmmc_timing t, uint32_t hz) {
    ios_.timing = t;
    ios_.clock_hz = clamp_clock(hz);
    return apply_ios();
}

status_t card::power_up(sdmmc_signal_voltage vsig) {
    ios_ = ios{};
    ios_.power_on = true;
    ios_.vsig = vsig;
    status_t err = apply_ios();
    if (err != NO_ERROR) {
        return err;
    }
    // the card needs 1 ms and 74 clocks before the first command
    thread_sleep(1);
    ios_.clock_hz = clamp_clock(INIT_CLOCK_HZ);
    err = apply_ios();
    thread_sleep(2);
    return err;
}

status_t card::power_off() {
    ios_ = ios{};
    status_t err = apply_ios();
    thread_sleep(10);
    return err;
}

status_t card::tune(uint8_t opcode) {
    return host_.execute_tuning(opcode);
}

void card::decode_cid() {
    const uint32_t *r = raw_cid_;
    mid_ = unstuff_bits(r, 120, 8);
    if (type_ == type::sd) {
        oid_ = unstuff_bits(r, 104, 16);
        for (int i = 0; i < 5; i++) {
            pnm_[i] = unstuff_bits(r, 96 - i * 8, 8);
        }
        pnm_[5] = 0;
        prv_ = unstuff_bits(r, 56, 8);
        psn_ = unstuff_bits(r, 24, 32);
        mdt_ = unstuff_bits(r, 8, 12);
    } else {
        oid_ = unstuff_bits(r, 104, 8);
        for (int i = 0; i < 6; i++) {
            pnm_[i] = unstuff_bits(r, 96 - i * 8, 8);
        }
        pnm_[6] = 0;
        prv_ = unstuff_bits(r, 48, 8);
        psn_ = unstuff_bits(r, 16, 32);
        mdt_ = unstuff_bits(r, 8, 8);
    }
    // keep the product name printable
    for (char &ch : pnm_) {
        if (ch != 0 && (ch < 0x20 || ch > 0x7e)) {
            ch = '?';
        }
    }
}

status_t card::parse_csd() {
    const uint32_t *r = raw_csd_;
    const uint32_t structure = unstuff_bits(r, 126, 2);

    tran_speed_hz_ = tran_speed_to_hz(unstuff_bits(r, 96, 8));

    if (type_ == type::sd) {
        if (structure == 0) {
            const uint32_t read_bl_len = unstuff_bits(r, 80, 4);
            const uint32_t c_size = unstuff_bits(r, 62, 12);
            const uint32_t c_size_mult = unstuff_bits(r, 47, 3);
            capacity_bytes_ = (uint64_t)(c_size + 1) << (c_size_mult + 2) << read_bl_len;
        } else if (structure == 1) {
            const uint32_t c_size = unstuff_bits(r, 48, 22);
            capacity_bytes_ = (uint64_t)(c_size + 1) * 512 * 1024;
        } else {
            // CSD 3.0: SDUC, more than 2 TB, needs 64 bit block numbers
            printf("sdmmc: %s: unsupported CSD structure %u\n", name(), structure);
            return ERR_NOT_SUPPORTED;
        }
    } else {
        mmc_spec_vers_ = unstuff_bits(r, 122, 4);
        const uint32_t c_size = unstuff_bits(r, 62, 12);
        if (c_size == 0xfff) {
            capacity_bytes_ = 0;  // from EXT_CSD SEC_COUNT
        } else {
            const uint32_t read_bl_len = unstuff_bits(r, 80, 4);
            const uint32_t c_size_mult = unstuff_bits(r, 47, 3);
            capacity_bytes_ = (uint64_t)(c_size + 1) << (c_size_mult + 2) << read_bl_len;
        }
    }
    LTRACEF("%s: csd structure %u tran_speed %u Hz capacity %llu\n", name(), structure,
            tran_speed_hz_, capacity_bytes_);
    return NO_ERROR;
}

status_t card::probe() {
    AutoLock probe_guard(probe_lock_);
    AutoLock guard(lock_);

    const caps &c = host_.get_caps();

    unpublish_bdevs();
    // a card that was already identified may be at 1.8V, which only a power cycle resets;
    // where the host cannot really cut power the card stays there and is met at 1.8V
    const bool stays_1v8 = card_at_1v8_ && (c.flags & CAP_NO_POWER_CYCLE);
    if (ios_.power_on) {
        power_off();
    }
    reset_state();
    start_at_1v8_ = stays_1v8;

    if (!host_.card_present()) {
        LTRACEF("%s: no card present\n", name());
        return ERR_NOT_FOUND;
    }

    const sdmmc_signal_voltage init_vsig =
        (c.flags & CAP_FIXED_1V8) || start_at_1v8_ ? SDMMC_SIGNAL_1V8 : SDMMC_SIGNAL_3V3;

    status_t err = power_up(init_vsig);
    if (err != NO_ERROR) {
        printf("sdmmc: %s: power up failed (%d)\n", name(), err);
        return err;
    }

    err = ERR_NOT_FOUND;
    if (!(c.flags & CAP_NO_SD)) {
        err = sd_probe();
        if (err != NO_ERROR) {
            LTRACEF("%s: sd probe failed (%d)\n", name(), err);
        }
    }
    if (err != NO_ERROR && !(c.flags & CAP_NO_MMC)) {
        // back to the identification clock and voltage in case the SD attempt moved them
        reset_state();
        err = power_up(init_vsig);
        if (err == NO_ERROR) {
            err = mmc_probe(true);
        }
        if (err != NO_ERROR && mmc_tried_fast_) {
            // it answers, just not at 200 MHz
            power_off();
            reset_state();
            err = power_up(init_vsig);
            if (err == NO_ERROR) {
                err = mmc_probe(false);
            }
        }
        if (err != NO_ERROR) {
            LTRACEF("%s: mmc probe failed (%d)\n", name(), err);
        }
    }
    if (err != NO_ERROR) {
        power_off();
        reset_state();
        return ERR_NOT_FOUND;
    }

    decode_cid();

    err = publish_bdevs();
    if (err != NO_ERROR) {
        printf("sdmmc: %s: failed to publish block devices (%d)\n", name(), err);
        power_off();
        reset_state();
        return err;
    }

    printf("sdmmc: %s: %s card '%s' %llu MB, %s @ %u MHz, %u bit\n", name(),
           type_ == type::sd ? "SD" : "MMC", pnm_, capacity_bytes_ / (1024 * 1024),
           sdmmc_timing_name(ios_.timing), ios_.clock_hz / 1000000,
           ios_.width == SDMMC_BUS_WIDTH_8 ? 8 : ios_.width == SDMMC_BUS_WIDTH_4 ? 4 : 1);
    return NO_ERROR;
}

// Move count sectors starting at lba, in pieces the host can take. A piece that fails is tried
// once more if the card can be made ready for it.
status_t card::do_rw(uint32_t lba, void *buf, uint32_t count, bool write) {
    DEBUG_ASSERT(lock_.is_held());
    DEBUG_ASSERT(count > 0);

    const caps &c = host_.get_caps();
    uint32_t max_blocks = c.max_request_bytes / SECTOR_SIZE;
    if (max_blocks == 0) {
        max_blocks = 1;
    }
    if (max_blocks > 65535) {
        max_blocks = 65535;
    }

    uint8_t *ptr = static_cast<uint8_t *>(buf);
    bool retried = false;
    while (count > 0) {
        const uint32_t n = MIN(count, max_blocks);

        transfer d{};
        d.buf = ptr;
        d.block_size = SECTOR_SIZE;
        d.blocks = n;
        d.write = write;

        const uint32_t addr = high_capacity_ ? lba : lba * SECTOR_SIZE;
        uint8_t opcode;
        stop_mode stop = stop_mode::none;
        uint32_t sbc = 0;
        bool manual_sbc = false;
        bool manual_stop = false;
        if (n == 1) {
            opcode = write ? CMD24_WRITE_BLOCK : CMD17_READ_SINGLE_BLOCK;
        } else {
            opcode = write ? CMD25_WRITE_MULTIPLE_BLOCK : CMD18_READ_MULTIPLE_BLOCK;
            if (supports_cmd23_ && (c.flags & CAP_AUTO_CMD23)) {
                stop = stop_mode::auto_cmd23;
                sbc = n;
            } else if (supports_cmd23_) {
                manual_sbc = true;
            } else {
                manual_stop = true;
            }
        }

        status_t err = NO_ERROR;
        if (manual_sbc) {
            err = cmd(CMD23_SET_BLOCK_COUNT, n, RSP_R1);
        }
        if (err == NO_ERROR) {
            err = cmd(opcode, addr, RSP_R1, nullptr, &d, stop, sbc);
        }
        if (err == NO_ERROR && manual_stop) {
            uint32_t r[4]{};
            err = cmd(CMD12_STOP_TRANSMISSION, 0, RSP_R1B | CMD_ABORT, r);
            // a read that ended on the last sector had the card looking past the end
            if (err == ERR_IO && !write && (r[0] & R1_STATUS_ERROR_MASK) == R1_OUT_OF_RANGE) {
                err = NO_ERROR;
            }
        }
        // the card reports a failed or refused write in the next response: CMD12 or this CMD13
        if (err == NO_ERROR && write) {
            err = wait_for_tran(WRITE_BUSY_TIMEOUT);
        }
        if (err != NO_ERROR) {
            const bool recovered = recover_transfer();
            LTRACEF("%s: %s of %u sectors at %u failed (%d)\n", name(),
                    write ? "write" : "read", n, lba, err);
            if (recovered && !retried) {
                retried = true;
                continue;
            }
            return err;
        }

        ptr += n * SECTOR_SIZE;
        lba += n;
        count -= n;
        retried = false;
    }
    return NO_ERROR;
}

status_t card::retune() {
    AutoLock guard(lock_);
    if (!present()) {
        return ERR_NOT_FOUND;
    }
    if (ios_.timing != SDMMC_TIMING_UHS_SDR50 && ios_.timing != SDMMC_TIMING_UHS_SDR104 &&
        ios_.timing != SDMMC_TIMING_MMC_HS200) {
        return ERR_NOT_SUPPORTED;  // the card takes the tuning command in these modes only
    }
    return tune(type_ == type::sd ? CMD19_SEND_TUNING_BLOCK : CMD21_SEND_TUNING_BLOCK_HS200);
}

void card::dump() {
    AutoLock guard(lock_);

    printf("%s: host caps %#x f_min %u f_max %u ocr %#x max_request %u\n", name(),
           host_.get_caps().flags, host_.get_caps().f_min_hz, host_.get_caps().f_max_hz,
           host_.get_caps().ocr_avail, host_.get_caps().max_request_bytes);
    if (!present()) {
        printf("%s: no card\n", name());
        return;
    }
    printf("%s: %s card, rca %#x ocr %#x, %s addressing\n", name(),
           type_ == type::sd ? "SD" : "MMC", rca_, ocr_, high_capacity_ ? "block" : "byte");
    printf("  cid: mid %#x oid %#x pnm '%s' prv %u.%u psn %#x mdt %#x\n", mid_, oid_, pnm_,
           prv_ >> 4, prv_ & 0xf, psn_, mdt_);
    printf("  raw cid %08x %08x %08x %08x\n", raw_cid_[0], raw_cid_[1], raw_cid_[2], raw_cid_[3]);
    printf("  raw csd %08x %08x %08x %08x\n", raw_csd_[0], raw_csd_[1], raw_csd_[2], raw_csd_[3]);
    printf("  capacity %llu bytes (%llu MB), tran_speed %u Hz\n", capacity_bytes_,
           capacity_bytes_ / (1024 * 1024), tran_speed_hz_);
    printf("  bus: %s @ %u Hz, %u bit, %s signalling, cmd23 %s\n", sdmmc_timing_name(ios_.timing),
           ios_.clock_hz, ios_.width == SDMMC_BUS_WIDTH_8 ? 8 : ios_.width == SDMMC_BUS_WIDTH_4 ? 4 : 1,
           ios_.vsig == SDMMC_SIGNAL_1V8 ? "1.8V" : "3.3V", supports_cmd23_ ? "yes" : "no");
    if (type_ == type::sd) {
        printf("  sd v%s spec %u, scr %02x%02x%02x%02x%02x%02x%02x%02x\n", sd_v2_ ? "2+" : "1",
               sd_spec_, scr_[0], scr_[1], scr_[2], scr_[3], scr_[4], scr_[5], scr_[6], scr_[7]);
        printf("  switch status group 1 support %#x\n",
               (switch_status_[12] << 8) | switch_status_[13]);
    } else {
        printf("  mmc spec_vers %u", mmc_spec_vers_);
        if (mmc_spec_vers_ >= 4) {
            printf(", ext_csd rev %u device_type %#x strobe %u hs_timing %u bus_width %#x "
                   "part_config %#x\n",
                   ext_csd_[EXT_CSD_REV], ext_csd_[EXT_CSD_DEVICE_TYPE],
                   ext_csd_[EXT_CSD_STROBE_SUPPORT], ext_csd_[EXT_CSD_HS_TIMING],
                   ext_csd_[EXT_CSD_BUS_WIDTH], ext_csd_[EXT_CSD_PART_CONFIG]);
            printf("  boot partitions %u bytes each, rpmb %u bytes, cmd6 timeout %u ms, "
                   "partition switch %u ms\n",
                   boot_part_bytes_, rpmb_bytes_, cmd6_timeout_ms_, part_switch_ms_);
        } else {
            printf("\n");
        }
    }
}

} // namespace sdmmc
