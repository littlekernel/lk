/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/err.h>
#include <dev/sdmmc/host.h>
#include <dev/sdmmc/protocol.h>
#include <lk/cpp.h>
#include <stdint.h>

// A host with a scripted card behind it, for exercising the core's identification and
// I/O paths without hardware. The card answers the identification commands from a
// small model (CID/CSD/SCR/EXT_CSD built from the config) and backs block I/O with a
// heap buffer; sectors past the buffer read as a lba-derived pattern.
class fake_host final : public sdmmc::host {
  public:
    enum class model : uint8_t {
        none,   // empty slot
        sd_v1,  // SDSC, no CMD8, byte addressing
        sd_v2,  // SDHC, CMD8, block addressing
        mmc,    // eMMC 5.1 with EXT_CSD
    };

    struct config {
        model card = model::sd_v2;
        uint32_t caps_flags = sdmmc::CAP_4BIT | sdmmc::CAP_SD_HS | sdmmc::CAP_MMC_HS;
        uint32_t f_max_hz = 52000000;
        uint32_t max_request_bytes = 64 * 1024;
        uint64_t capacity_bytes = 4ull * 1024 * 1024 * 1024;
        size_t store_bytes = 64 * 1024;

        // sd
        bool sd_hs = true;               // group 1 function 1
        uint8_t sd_uhs_support = 0;      // extra group 1 bits: SDR50, SDR104, DDR50
        bool sd_s18a = false;            // accepts the 1.8V switch
        bool sd_cmd23 = true;

        // mmc
        uint8_t mmc_device_type = sdmmc::MMC_DEVICE_TYPE_HS26 | sdmmc::MMC_DEVICE_TYPE_HS52;
        bool mmc_strobe = false;
        uint8_t mmc_boot_size_mult = 1;  // 128 KiB boot partitions

        // fault injection
        bool fail_voltage_switch = false;  // set_ios rejects 1.8V signalling
        bool no_power_cycle = false;       // power off leaves the card at its signalling level
        status_t tuning_error = NO_ERROR;  // execute_tuning result
        bool write_protect = false;        // writes are refused with WP_VIOLATION
        bool reject_part_switch = false;   // CMD6 to PARTITION_CONFIG gives SWITCH_ERROR
        bool slow_ready = false;           // one CMD13 in tran without READY_FOR_DATA after a write
                                           // or CMD6
        bool sdsc_huge_csd = false;        // sd_v1: a CSD that claims 64 GiB
        bool mmc_2gb = false;              // byte addressed, exactly 2 GB, no SEC_COUNT
        bool mmc_native_4k = false;        // DATA_SECTOR_SIZE = 4 KiB
        int op_cond_polls = 2;             // ACMD41/CMD1 answers busy this many times
    };

    fake_host(const config &cfg, const char *name);
    ~fake_host() override;
    DISALLOW_COPY_ASSIGN_AND_MOVE(fake_host);

    status_t request(sdmmc::request &req) override;
    status_t set_ios(const sdmmc::ios &ios) override;
    status_t execute_tuning(uint8_t opcode) override;
    bool card_busy() override { return busy_; }
    bool card_present() override { return cfg_.card != model::none; }

    // Break the next count multi block transfers half way: a data error, with the card left
    // in the data or receive state until CMD12.
    void break_transfers(unsigned count) { break_transfers_ = count; }
    // Fail the next count issues of a command, by default for want of an answer.
    void drop_command(uint8_t opcode, unsigned count, status_t err = ERR_TIMED_OUT) {
        drop_error_ = err;
        drop_opcode_ = opcode;
        drop_count_ = count;
    }

    // what happened
    const sdmmc::ios &last_ios() const { return ios_; }
    uint32_t cmd_count(uint8_t opcode) const { return cmd_count_[opcode & 63]; }
    uint32_t acmd_count(uint8_t opcode) const { return acmd_count_[opcode & 63]; }
    uint32_t tuning_count() const { return tuning_count_; }
    uint32_t power_cycles() const { return power_cycles_; }
    sdmmc::stop_mode last_stop() const { return last_stop_; }
    uint32_t last_sbc_count() const { return last_sbc_count_; }
    uint32_t max_blocks_seen() const { return max_blocks_seen_; }
    uint8_t ext_csd(unsigned i) const { return ext_csd_[i]; }
    uint8_t *store() { return store_; }
    size_t store_bytes() const { return cfg_.store_bytes; }
    uint8_t current_part() const { return current_part_; }
    bool ok() const { return store_ != nullptr; }

    // the byte a sector past the store reads as
    static uint8_t pattern_byte(uint8_t part, uint64_t byte_offset) {
        return (uint8_t)(byte_offset >> 9) ^ (uint8_t)(byte_offset) ^ (uint8_t)(part * 0x55);
    }

  private:
    static sdmmc::caps make_caps(const config &cfg);
    void build_registers();
    uint32_t r1_status();
    bool in_tran(sdmmc::command &c);
    status_t refuse_write(sdmmc::request &req);
    status_t handle_sd(sdmmc::request &req, bool app);
    status_t handle_mmc(sdmmc::request &req);
    status_t xfer_blocks(sdmmc::request &req, uint32_t addr);
    status_t fill(sdmmc::transfer *d, const void *src, size_t len);

    const config cfg_;
    sdmmc::ios ios_{};
    uint8_t *store_ = nullptr;

    // card state
    uint32_t state_ = sdmmc::R1_STATE_IDLE;
    bool app_cmd_ = false;
    bool illegal_ = false;
    uint32_t pending_errors_ = 0;  // found after the response went out: reported in the next one
    bool block_count_set_ = false; // by a CMD23, for the next transfer
    unsigned break_transfers_ = 0;
    uint8_t drop_opcode_ = 0;
    unsigned drop_count_ = 0;
    status_t drop_error_ = ERR_TIMED_OUT;
    bool not_ready_ = false;
    bool busy_ = false;
    bool switching_voltage_ = false;
    bool signalling_1v8_ = false;
    uint16_t rca_ = 0;
    int op_cond_polls_ = 0;
    uint8_t sd_fn_ = 0;
    uint8_t current_part_ = 0;
    uint32_t cid_[4]{};
    uint32_t csd_[4]{};
    uint8_t scr_[8]{};
    uint8_t ext_csd_[512]{};

    // bookkeeping
    uint32_t cmd_count_[64]{};
    uint32_t acmd_count_[64]{};
    uint32_t tuning_count_ = 0;
    uint32_t power_cycles_ = 0;
    sdmmc::stop_mode last_stop_ = sdmmc::stop_mode::none;
    uint32_t last_sbc_count_ = 0;
    uint32_t max_blocks_seen_ = 0;
};
