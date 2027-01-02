/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include "fake_host.h"

#include <lk/err.h>
#include <lk/trace.h>
#include <stdlib.h>
#include <string.h>

#define LOCAL_TRACE 0

using namespace sdmmc;

namespace {

void stuff_bits(uint32_t r[4], unsigned start, unsigned size, uint32_t value) {
    for (unsigned i = 0; i < size; i++) {
        const unsigned bit = start + i;
        const unsigned off = 3 - bit / 32;
        const unsigned shift = bit & 31;
        if (value & (1u << i)) {
            r[off] |= 1u << shift;
        } else {
            r[off] &= ~(1u << shift);
        }
    }
}

} // namespace

caps fake_host::make_caps(const config &cfg) {
    caps c{};
    c.flags = cfg.caps_flags;
    c.f_min_hz = 100000;
    c.f_max_hz = cfg.f_max_hz;
    c.ocr_avail = OCR_VDD_32_33 | OCR_VDD_33_34 | OCR_VDD_165_195;
    c.max_request_bytes = cfg.max_request_bytes;
    c.max_block_size = 512;
    c.dma_align = 4;
    return c;
}

fake_host::fake_host(const config &cfg, const char *name) : host(make_caps(cfg), name), cfg_(cfg) {
    store_ = static_cast<uint8_t *>(malloc(cfg_.store_bytes));
    if (store_) {
        for (size_t i = 0; i < cfg_.store_bytes; i++) {
            store_[i] = pattern_byte(0, i);
        }
    }
    build_registers();
}

fake_host::~fake_host() {
    free(store_);
}

void fake_host::build_registers() {
    memset(cid_, 0, sizeof(cid_));
    memset(csd_, 0, sizeof(csd_));
    memset(scr_, 0, sizeof(scr_));
    memset(ext_csd_, 0, sizeof(ext_csd_));

    switch (cfg_.card) {
        case model::sd_v1:
        case model::sd_v2: {
            stuff_bits(cid_, 120, 8, 0x03);       // MID
            stuff_bits(cid_, 104, 16, 0x5344);    // OID "SD"
            const char pnm[5] = { 'F', 'A', 'K', 'E', '1' };
            for (int i = 0; i < 5; i++) {
                stuff_bits(cid_, 96 - i * 8, 8, pnm[i]);
            }
            stuff_bits(cid_, 56, 8, 0x12);        // PRV
            stuff_bits(cid_, 24, 32, 0xdeadbeef); // PSN
            stuff_bits(cid_, 8, 12, 0x1a3);       // MDT

            stuff_bits(csd_, 96, 8, 0x32);        // TRAN_SPEED 25 MHz
            stuff_bits(csd_, 84, 12, 0x5b5);      // CCC, includes class 10
            stuff_bits(csd_, 80, 4, 9);           // READ_BL_LEN 512
            if (cfg_.card == model::sd_v1) {
                stuff_bits(csd_, 126, 2, 0);
                // capacity = (c_size + 1) * 4 * 512 with C_SIZE_MULT 0
                stuff_bits(csd_, 62, 12, (uint32_t)(cfg_.capacity_bytes / 2048) - 1);
                stuff_bits(csd_, 47, 3, 0);
                if (cfg_.sdsc_huge_csd) {
                    stuff_bits(csd_, 80, 4, 15);
                    stuff_bits(csd_, 62, 12, 0xfff);
                    stuff_bits(csd_, 47, 3, 7);
                }
            } else {
                stuff_bits(csd_, 126, 2, 1);
                stuff_bits(csd_, 48, 22, (uint32_t)(cfg_.capacity_bytes / (512 * 1024)) - 1);
            }

            scr_[0] = (cfg_.card == model::sd_v2) ? 2 : 1;  // SD_SPEC
            scr_[1] = SCR_BUS_WIDTH_1 | SCR_BUS_WIDTH_4;
            scr_[2] = (cfg_.card == model::sd_v2) ? (uint8_t)SCR_SD_SPEC3 : (uint8_t)0;
            scr_[3] = cfg_.sd_cmd23 ? (uint8_t)SCR_CMD_SUPPORT_CMD23 : (uint8_t)0;
            break;
        }
        case model::mmc: {
            stuff_bits(cid_, 120, 8, 0x11);       // MID
            stuff_bits(cid_, 112, 2, 1);          // CBX BGA
            stuff_bits(cid_, 104, 8, 0x01);       // OID
            const char pnm[6] = { 'F', 'A', 'K', 'E', 'M', 'M' };
            for (int i = 0; i < 6; i++) {
                stuff_bits(cid_, 96 - i * 8, 8, pnm[i]);
            }
            stuff_bits(cid_, 48, 8, 0x21);        // PRV
            stuff_bits(cid_, 16, 32, 0xcafef00d); // PSN
            stuff_bits(cid_, 8, 8, 0x95);         // MDT

            stuff_bits(csd_, 126, 2, 3);          // CSD_STRUCTURE: see EXT_CSD
            stuff_bits(csd_, 122, 4, 4);          // SPEC_VERS 4
            stuff_bits(csd_, 96, 8, 0x32);        // TRAN_SPEED 26 MHz
            stuff_bits(csd_, 84, 12, 0x0f5);      // CCC
            stuff_bits(csd_, 80, 4, 9);           // READ_BL_LEN
            stuff_bits(csd_, 62, 12, 0xfff);      // C_SIZE: from EXT_CSD

            const uint32_t sec_count = cfg_.capacity_bytes / 512;
            ext_csd_[EXT_CSD_SEC_COUNT] = sec_count & 0xff;
            ext_csd_[EXT_CSD_SEC_COUNT + 1] = (sec_count >> 8) & 0xff;
            ext_csd_[EXT_CSD_SEC_COUNT + 2] = (sec_count >> 16) & 0xff;
            ext_csd_[EXT_CSD_SEC_COUNT + 3] = (sec_count >> 24) & 0xff;
            if (cfg_.mmc_2gb) {
                stuff_bits(csd_, 47, 3, 7);           // C_SIZE_MULT
                stuff_bits(csd_, 80, 4, 10);          // READ_BL_LEN
                memset(&ext_csd_[EXT_CSD_SEC_COUNT], 0, 4);
            }
            ext_csd_[EXT_CSD_DATA_SECTOR_SIZE] = cfg_.mmc_native_4k ? 1 : 0;
            ext_csd_[EXT_CSD_REV] = 8;                        // 5.1
            ext_csd_[EXT_CSD_CSD_STRUCTURE] = 2;
            ext_csd_[EXT_CSD_DEVICE_TYPE] = cfg_.mmc_device_type;
            ext_csd_[EXT_CSD_STROBE_SUPPORT] = cfg_.mmc_strobe ? 1 : 0;
            ext_csd_[EXT_CSD_BOOT_SIZE_MULT] = cfg_.mmc_boot_size_mult;
            ext_csd_[EXT_CSD_RPMB_SIZE_MULT] = 1;
            ext_csd_[EXT_CSD_GENERIC_CMD6_TIME] = 1;         // 10 ms
            ext_csd_[EXT_CSD_PARTITION_SWITCH_TIME] = 1;     // 10 ms
            ext_csd_[EXT_CSD_PARTITIONING_SUPPORT] = 1;
            ext_csd_[EXT_CSD_HS_TIMING] = 0;
            ext_csd_[EXT_CSD_BUS_WIDTH] = 0;
            break;
        }
        case model::none:
            break;
    }
}

uint32_t fake_host::r1_status() {
    uint32_t s = (state_ << 9) | R1_READY_FOR_DATA;
    if (app_cmd_) {
        s |= R1_APP_CMD;
    }
    if (illegal_) {
        s |= R1_ILLEGAL_COMMAND;
        illegal_ = false;
    }
    s |= pending_errors_;
    pending_errors_ = 0;
    return s;
}

// Data commands are only legal in the transfer state.
bool fake_host::in_tran(sdmmc::command &c) {
    if (state_ == R1_STATE_TRAN) {
        return true;
    }
    illegal_ = true;
    return false;
}

// A write protected card takes the command and the data, then reports the violation.
status_t fake_host::refuse_write(sdmmc::request &req) {
    req.cmd.resp[0] = r1_status();
    pending_errors_ |= R1_WP_VIOLATION;
    req.data->bytes_done = req.data->block_size * req.data->blocks;
    block_count_set_ = false;
    return NO_ERROR;
}


status_t fake_host::set_ios(const ios &ios) {
    LTRACEF("clock %u width %d timing %d vsig %d power %d\n", ios.clock_hz, ios.width, ios.timing,
            ios.vsig, ios.power_on);
    if (ios.power_on && !ios_.power_on) {
        power_cycles_++;
        // a power cycle takes the card back to the start
        state_ = R1_STATE_IDLE;
        rca_ = 0;
        app_cmd_ = false;
        busy_ = false;
        switching_voltage_ = false;
        if (!cfg_.no_power_cycle) {
            signalling_1v8_ = false;
        }
        sd_fn_ = 0;
        current_part_ = 0;
        op_cond_polls_ = 0;
        build_registers();
    }
    if (ios.vsig == SDMMC_SIGNAL_1V8 && ios_.vsig != SDMMC_SIGNAL_1V8) {
        if (cfg_.fail_voltage_switch) {
            return ERR_IO;
        }
        signalling_1v8_ = true;
    }
    if (ios.timing >= SDMMC_TIMING_UHS_SDR12 && ios.timing <= SDMMC_TIMING_UHS_DDR50 &&
        ios.vsig != SDMMC_SIGNAL_1V8) {
        return ERR_INVALID_ARGS;
    }
    // the CMD11 handshake completes once the clock runs again at 1.8V
    if (switching_voltage_ && ios.clock_hz != 0 && ios.vsig == SDMMC_SIGNAL_1V8) {
        switching_voltage_ = false;
        busy_ = false;
    }
    ios_ = ios;
    return NO_ERROR;
}

status_t fake_host::execute_tuning(uint8_t opcode) {
    tuning_count_++;
    return cfg_.tuning_error;
}

status_t fake_host::fill(sdmmc::transfer *d, const void *src, size_t len) {
    if (!d || d->write || (size_t)d->block_size * d->blocks < len) {
        return ERR_INVALID_ARGS;
    }
    memcpy(d->buf, src, len);
    d->bytes_done = len;
    return NO_ERROR;
}

// block data to or from the store at addr (bytes or sectors per the addressing mode)
status_t fake_host::xfer_blocks(sdmmc::request &req, uint32_t addr) {
    sdmmc::transfer *d = req.data;
    if (!d || d->block_size != 512) {
        return ERR_INVALID_ARGS;
    }
    const bool block_addressing = (cfg_.card == model::sd_v2 || (cfg_.card == model::mmc && !cfg_.mmc_2gb));
    uint64_t offset = block_addressing ? (uint64_t)addr * 512 : addr;
    const size_t len = (size_t)d->block_size * d->blocks;
    uint8_t *buf = static_cast<uint8_t *>(d->buf);

    if (d->blocks > max_blocks_seen_) {
        max_blocks_seen_ = d->blocks;
    }
    last_stop_ = req.stop;
    last_sbc_count_ = req.sbc_count;
    const bool open_ended = d->blocks > 1 && !block_count_set_ && req.stop != stop_mode::auto_cmd23;
    block_count_set_ = false;

    if (break_transfers_ > 0 && d->blocks > 1) {
        break_transfers_--;
        state_ = d->write ? R1_STATE_RCV : R1_STATE_DATA;
        d->error = ERR_CRC_FAIL;
        return NO_ERROR;
    }

    for (size_t i = 0; i < len; i++, offset++) {
        const bool backed = current_part_ == 0 && offset < cfg_.store_bytes;
        if (d->write) {
            if (!backed) {
                d->error = ERR_IO;
                return ERR_IO;
            }
            store_[offset] = buf[i];
        } else {
            buf[i] = backed ? store_[offset] : pattern_byte(current_part_, offset);
        }
    }
    d->bytes_done = len;
    // an open ended read up to the last sector has the card looking for the one after it
    if (!d->write && open_ended && offset == cfg_.capacity_bytes) {
        pending_errors_ |= R1_OUT_OF_RANGE;
    }
    return NO_ERROR;
}

status_t fake_host::handle_sd(sdmmc::request &req, bool app) {
    command &c = req.cmd;
    const bool v2 = cfg_.card == model::sd_v2;

    if (app) {
        switch (c.opcode) {
            case ACMD41_SD_SEND_OP_COND: {
                uint32_t ocr = OCR_VDD_27_36;
                if (++op_cond_polls_ > cfg_.op_cond_polls) {
                    ocr |= OCR_BUSY;
                    if (v2 && (c.arg & OCR_HCS)) {
                        ocr |= OCR_HCS;
                    }
                    // a card already at 1.8V does not offer the switch again
                    if (v2 && (c.arg & OCR_S18) && cfg_.sd_s18a && !signalling_1v8_) {
                        ocr |= OCR_S18;
                    }
                    state_ = R1_STATE_READY;
                }
                c.resp[0] = ocr;
                return NO_ERROR;
            }
            case ACMD51_SEND_SCR:
                c.resp[0] = r1_status();
                return fill(req.data, scr_, sizeof(scr_));
            case ACMD6_SET_BUS_WIDTH:
            case ACMD42_SET_CLR_CARD_DETECT:
                c.resp[0] = r1_status();
                return NO_ERROR;
            default:
                // fall through to the regular command set, as a real card does
                break;
        }
    }

    switch (c.opcode) {
        case CMD0_GO_IDLE_STATE:
            state_ = R1_STATE_IDLE;
            rca_ = 0;
            op_cond_polls_ = 0;
            return NO_ERROR;
        case CMD8_SEND_IF_COND:
            if (!v2) {
                illegal_ = true;
                return ERR_TIMED_OUT;
            }
            c.resp[0] = c.arg & 0x1ff;
            return NO_ERROR;
        case CMD55_APP_CMD:
            app_cmd_ = true;
            c.resp[0] = r1_status();
            return NO_ERROR;
        case CMD11_VOLTAGE_SWITCH:
            if (!v2 || !cfg_.sd_s18a) {
                illegal_ = true;
                return ERR_TIMED_OUT;
            }
            c.resp[0] = r1_status();
            busy_ = true;
            switching_voltage_ = true;
            return NO_ERROR;
        case CMD2_ALL_SEND_CID:
            if (state_ != R1_STATE_READY) {
                return ERR_TIMED_OUT;
            }
            memcpy(c.resp, cid_, sizeof(cid_));
            c.resp[3] &= ~0xffu;
            state_ = R1_STATE_IDENT;
            return NO_ERROR;
        case CMD3_SEND_RELATIVE_ADDR:
            rca_ = 0xabcd;
            state_ = R1_STATE_STBY;
            c.resp[0] = ((uint32_t)rca_ << 16) | (state_ << 9) | R1_READY_FOR_DATA;
            return NO_ERROR;
        case CMD9_SEND_CSD:
            if ((c.arg >> 16) != rca_) {
                return ERR_TIMED_OUT;
            }
            memcpy(c.resp, csd_, sizeof(csd_));
            c.resp[3] &= ~0xffu;
            return NO_ERROR;
        case CMD7_SELECT_CARD:
            if ((c.arg >> 16) != rca_) {
                return ERR_TIMED_OUT;
            }
            c.resp[0] = r1_status();
            state_ = R1_STATE_TRAN;
            return NO_ERROR;
        case CMD13_SEND_STATUS:
            c.resp[0] = r1_status();
            if (not_ready_) {
                not_ready_ = false;
                c.resp[0] &= ~R1_READY_FOR_DATA;
            }
            return NO_ERROR;
        case CMD16_SET_BLOCKLEN:
            c.resp[0] = r1_status();
            return c.arg == 512 ? NO_ERROR : ERR_IO;
        case CMD6_SWITCH: {
            c.resp[0] = r1_status();
            const bool set = c.arg >> 31;
            const uint8_t fn = c.arg & 0xf;
            uint8_t support = 1;  // SDR12 always
            if (cfg_.sd_hs) {
                support |= 1u << SD_ACCESS_SDR25;
            }
            if (signalling_1v8_) {
                support |= cfg_.sd_uhs_support;
            }
            uint8_t status[64] = {};
            status[12] = 0;
            status[13] = support;
            uint8_t selected = sd_fn_;
            if (fn != SD_SWITCH_NOCHANGE) {
                if (support & (1u << fn)) {
                    selected = fn;
                    if (set) {
                        sd_fn_ = fn;
                    }
                } else {
                    selected = 0xf;
                }
            }
            status[16] = selected & 0xf;
            return fill(req.data, status, sizeof(status));
        }
        case CMD19_SEND_TUNING_BLOCK: {
            c.resp[0] = r1_status();
            size_t len;
            const uint8_t *p = tuning_block_pattern(SDMMC_BUS_WIDTH_4, &len);
            return fill(req.data, p, len);
        }
        case CMD17_READ_SINGLE_BLOCK:
        case CMD18_READ_MULTIPLE_BLOCK:
            if (!in_tran(c)) {
                return ERR_TIMED_OUT;
            }
            c.resp[0] = r1_status();
            return xfer_blocks(req, c.arg);
        case CMD24_WRITE_BLOCK:
        case CMD25_WRITE_MULTIPLE_BLOCK:
            if (!in_tran(c)) {
                return ERR_TIMED_OUT;
            }
            if (cfg_.write_protect) {
                return refuse_write(req);
            }
            c.resp[0] = r1_status();
            return xfer_blocks(req, c.arg);
        case CMD12_STOP_TRANSMISSION:
            c.resp[0] = r1_status();
            state_ = R1_STATE_TRAN;
            return NO_ERROR;
        case CMD23_SET_BLOCK_COUNT:
            block_count_set_ = true;
            c.resp[0] = r1_status();
            return NO_ERROR;
        default:
            illegal_ = true;
            return ERR_TIMED_OUT;
    }
}

status_t fake_host::handle_mmc(sdmmc::request &req) {
    command &c = req.cmd;

    switch (c.opcode) {
        case CMD0_GO_IDLE_STATE:
            state_ = R1_STATE_IDLE;
            rca_ = 0;
            op_cond_polls_ = 0;
            return NO_ERROR;
        case CMD1_SEND_OP_COND: {
            uint32_t ocr = OCR_VDD_27_36 | OCR_VDD_165_195;
            if (!cfg_.mmc_2gb) {
                ocr |= OCR_MMC_SECTOR;
            }
            if (c.arg != 0 && ++op_cond_polls_ > cfg_.op_cond_polls) {
                ocr |= OCR_BUSY;
                state_ = R1_STATE_READY;
            }
            c.resp[0] = ocr;
            return NO_ERROR;
        }
        case CMD2_ALL_SEND_CID:
            if (state_ != R1_STATE_READY) {
                return ERR_TIMED_OUT;
            }
            memcpy(c.resp, cid_, sizeof(cid_));
            c.resp[3] &= ~0xffu;
            state_ = R1_STATE_IDENT;
            return NO_ERROR;
        case CMD3_SEND_RELATIVE_ADDR:
            rca_ = c.arg >> 16;
            state_ = R1_STATE_STBY;
            c.resp[0] = r1_status();
            return NO_ERROR;
        case CMD9_SEND_CSD:
            if ((c.arg >> 16) != rca_) {
                return ERR_TIMED_OUT;
            }
            memcpy(c.resp, csd_, sizeof(csd_));
            c.resp[3] &= ~0xffu;
            return NO_ERROR;
        case CMD7_SELECT_CARD:
            if ((c.arg >> 16) != rca_) {
                return ERR_TIMED_OUT;
            }
            c.resp[0] = r1_status();
            state_ = R1_STATE_TRAN;
            return NO_ERROR;
        case CMD8_SEND_EXT_CSD:
            c.resp[0] = r1_status();
            return fill(req.data, ext_csd_, sizeof(ext_csd_));
        case CMD13_SEND_STATUS:
            c.resp[0] = r1_status();
            if (not_ready_) {
                not_ready_ = false;
                c.resp[0] &= ~R1_READY_FOR_DATA;
            }
            return NO_ERROR;
        case CMD16_SET_BLOCKLEN:
            c.resp[0] = r1_status();
            return NO_ERROR;
        case CMD6_SWITCH: {
            const uint8_t index = (c.arg >> 16) & 0xff;
            const uint8_t value = (c.arg >> 8) & 0xff;
            bool ok = false;
            switch (index) {
                case EXT_CSD_HS_TIMING:
                    ok = value <= MMC_HS_TIMING_HS400;
                    break;
                case EXT_CSD_BUS_WIDTH:
                    ok = value == MMC_BUS_WIDTH_1 || value == MMC_BUS_WIDTH_4 ||
                         value == MMC_BUS_WIDTH_8 || value == MMC_BUS_WIDTH_4_DDR ||
                         value == MMC_BUS_WIDTH_8_DDR ||
                         (cfg_.mmc_strobe &&
                          value == (MMC_BUS_WIDTH_8_DDR | MMC_BUS_WIDTH_ENHANCED_STROBE));
                    break;
                case EXT_CSD_PART_CONFIG:
                    ok = (value & MMC_PART_ACCESS_MASK) <= MMC_PART_ACCESS_BOOT1 &&
                         !cfg_.reject_part_switch;
                    if (ok) {
                        current_part_ = value & MMC_PART_ACCESS_MASK;
                    }
                    break;
                default:
                    break;
            }
            c.resp[0] = r1_status();
            if (ok) {
                ext_csd_[index] = value;
            } else {
                pending_errors_ |= R1_SWITCH_ERROR;
            }
            return NO_ERROR;
        }
        case CMD21_SEND_TUNING_BLOCK_HS200: {
            c.resp[0] = r1_status();
            size_t len;
            const uint8_t *p = tuning_block_pattern(ios_.width, &len);
            return fill(req.data, p, len);
        }
        case CMD17_READ_SINGLE_BLOCK:
        case CMD18_READ_MULTIPLE_BLOCK:
            if (!in_tran(c)) {
                return ERR_TIMED_OUT;
            }
            c.resp[0] = r1_status();
            return xfer_blocks(req, c.arg);
        case CMD24_WRITE_BLOCK:
        case CMD25_WRITE_MULTIPLE_BLOCK:
            if (!in_tran(c)) {
                return ERR_TIMED_OUT;
            }
            if (cfg_.write_protect) {
                return refuse_write(req);
            }
            c.resp[0] = r1_status();
            return xfer_blocks(req, c.arg);
        case CMD12_STOP_TRANSMISSION:
            c.resp[0] = r1_status();
            state_ = R1_STATE_TRAN;
            return NO_ERROR;
        case CMD23_SET_BLOCK_COUNT:
            block_count_set_ = true;
            c.resp[0] = r1_status();
            return NO_ERROR;
        default:
            illegal_ = true;
            return ERR_TIMED_OUT;
    }
}

status_t fake_host::request(sdmmc::request &req) {
    command &c = req.cmd;
    c.error = NO_ERROR;
    memset(c.resp, 0, sizeof(c.resp));
    if (req.data) {
        req.data->error = NO_ERROR;
        req.data->bytes_done = 0;
    }

    LTRACEF("CMD%u arg %#x flags %#x app %d\n", c.opcode, c.arg, c.flags, app_cmd_);

    if (cfg_.card == model::none || !ios_.power_on || ios_.clock_hz == 0) {
        c.error = ERR_TIMED_OUT;
        return c.error;
    }

    if (drop_count_ > 0 && c.opcode == drop_opcode_) {
        drop_count_--;
        c.error = drop_error_;
        return c.error;
    }

    const bool app = app_cmd_ && c.opcode != CMD55_APP_CMD;
    if (app) {
        acmd_count_[c.opcode & 63]++;
    } else {
        cmd_count_[c.opcode & 63]++;
    }

    status_t err;
    if (cfg_.card == model::mmc) {
        err = handle_mmc(req);
    } else {
        err = handle_sd(req, app);
    }
    if (c.opcode != CMD55_APP_CMD) {
        app_cmd_ = false;
    }
    if (cfg_.slow_ready && ((req.data && req.data->write) ||
                            (cfg_.card == model::mmc && c.opcode == CMD6_SWITCH))) {
        not_ready_ = true;
    }
    c.error = err;
    return err;
}
