/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <dev/sdmmc/types.h>
#include <lk/compiler.h>
#include <lk/cpp.h>
#include <lk/err.h>
#include <stdint.h>
#include <sys/types.h>

// The interface a host controller driver implements for the sdmmc core.
//
// A driver derives from sdmmc::host, fills in a caps struct describing what the
// controller can do, and hands itself to sdmmc::register_host(), which identifies
// whatever card is in the slot and publishes it as a bio block device:
//
//     class my_host final : public sdmmc::host {
//       public:
//         my_host() : sdmmc::host(my_caps, "sd0") {}
//         status_t request(sdmmc::request &req) override;   // one command, blocks until done
//         status_t set_ios(const sdmmc::ios &ios) override;  // clock/width/timing/voltage/power
//         status_t execute_tuning(uint8_t opcode) override;  // CMD19 or CMD21 tuning
//         bool card_busy() override;                         // DAT0 held low by the card
//     };
//     ...
//     sdmmc::register_host(new my_host);
//
// The core serializes everything it does to a host with one mutex, so request(),
// set_ios() and execute_tuning() are never called concurrently and never re-enter the
// core. A host's own tuning code issues commands through its request path directly.
// Buffers are plain kernel virtual addresses; the host decides between PIO and DMA and
// does any physical run splitting itself, so the core has no dependency on kernel/vm.

namespace sdmmc {

// Response format flags. The RSP_R* values are the compositions a command uses.
enum : uint32_t {
    RSP_PRESENT = 1u << 0,
    RSP_136     = 1u << 1,  // 136 bit response (R2), else 48 bit
    RSP_CRC     = 1u << 2,  // host checks the CRC7
    RSP_BUSY    = 1u << 3,  // card may hold DAT0 low after the response (R1b)
    RSP_OPCODE  = 1u << 4,  // host checks the command index in the response
    RSP_STATUS  = 1u << 5,  // response carries R1 card status; the core checks its error bits

    RSP_NONE = 0,
    RSP_R1   = RSP_PRESENT | RSP_CRC | RSP_OPCODE | RSP_STATUS,
    RSP_R1B  = RSP_R1 | RSP_BUSY,
    RSP_R2   = RSP_PRESENT | RSP_136 | RSP_CRC,
    RSP_R3   = RSP_PRESENT,  // OCR, no CRC, no opcode (R4 likewise)
    RSP_R5   = RSP_PRESENT | RSP_CRC | RSP_OPCODE,
    RSP_R6   = RSP_PRESENT | RSP_CRC | RSP_OPCODE,  // RCA + a status subset
    RSP_R7   = RSP_PRESENT | RSP_CRC | RSP_OPCODE,  // CMD8 echo

    CMD_ABORT  = 1u << 8,   // abort type command (CMD12): issue with the data lines busy
    CMD_TUNING = 1u << 9,   // CMD19/CMD21 issued by a host's own tuning code
};

struct command {
    uint8_t opcode;
    uint32_t arg;
    uint32_t flags;      // RSP_* | CMD_*

    // Out. 48 bit: resp[0] holds response bits [39:8]. 136 bit: resp[0..3] hold bits
    // [127:96] .. [31:0] of the 128 bit register the response carries, with the CRC7
    // and end bit in the low byte of resp[3] cleared.
    uint32_t resp[4];
    status_t error;      // Out: ERR_TIMED_OUT (no response), ERR_CRC_FAIL, ERR_IO
};

struct transfer {
    void *buf;           // kernel virtual address, any alignment
    uint32_t block_size; // 8 (SCR), 64 (switch status, CMD19), 128 (CMD21 at 8 bit), 512
    uint32_t blocks;
    bool write;
    uint32_t timeout_ms; // software timeout for the whole transfer, 0 = host default

    uint32_t bytes_done; // Out
    status_t error;      // Out
};

// How a multi block transfer is ended. Chosen by the core from the host's caps. There is no
// auto CMD12: its response carries the card's errors, which reading clears, and a host
// controller does not have to deliver it before the transfer completes.
enum class stop_mode : uint8_t {
    none,        // single block, or the core sends CMD12 / CMD23 itself
    auto_cmd23,  // host issues CMD23 with sbc_count before the command
};

struct request {
    command cmd;
    transfer *data = nullptr;
    stop_mode stop = stop_mode::none;
    uint32_t sbc_count = 0;   // block count for auto_cmd23
};

// The complete bus state. The host diffs against what it last applied and orders the
// register writes itself.
struct ios {
    uint32_t clock_hz = 0;                       // 0 = clock stopped
    sdmmc_bus_width width = SDMMC_BUS_WIDTH_1;
    sdmmc_timing timing = SDMMC_TIMING_LEGACY;
    sdmmc_signal_voltage vsig = SDMMC_SIGNAL_3V3;
    bool power_on = false;
    uint8_t drv_type = 0;                        // driver strength type B/A/C/D = 0..3
};

// Host capability flags.
enum : uint32_t {
    CAP_4BIT               = 1u << 0,
    CAP_8BIT               = 1u << 1,
    CAP_SD_HS              = 1u << 2,
    CAP_MMC_HS             = 1u << 3,
    CAP_SDR50              = 1u << 4,
    CAP_SDR104             = 1u << 5,
    CAP_DDR50              = 1u << 6,
    CAP_SDR50_NEEDS_TUNING = 1u << 7,
    CAP_MMC_DDR52          = 1u << 8,
    CAP_HS200              = 1u << 9,
    CAP_HS400              = 1u << 10,
    CAP_HS400ES            = 1u << 11,
    CAP_1V8_SIGNALING      = 1u << 12,  // can switch the I/O lines to 1.8V
    CAP_FIXED_1V8          = 1u << 13,  // I/O wired at 1.8V: start there, never send CMD11
    CAP_AUTO_CMD23         = 1u << 15,
    CAP_WAIT_WHILE_BUSY    = 1u << 16,  // request() returns only after an R1b busy clears
    CAP_NONREMOVABLE       = 1u << 17,
    CAP_NO_SD              = 1u << 18,  // skip the SD probe
    CAP_NO_MMC             = 1u << 19,  // skip the MMC probe
    CAP_NO_SDIO            = 1u << 20,
    CAP_NEEDS_POLL         = 1u << 21,  // no card detect interrupt
    CAP_NO_POWER_CYCLE     = 1u << 22,  // power off does not remove the card's VDD: a card that
                                        // switched to 1.8V stays there and must be identified there
};

struct caps {
    uint32_t flags;             // CAP_*
    uint32_t f_min_hz;          // slowest clock the host can make, <= 400 kHz
    uint32_t f_max_hz;          // fastest, whatever the timing
    uint32_t ocr_avail;         // OCR format voltage window the host supplies (bits 23..7)
    uint32_t max_request_bytes; // largest single transfer; the core chunks to it
    uint32_t max_block_size;    // 512 is enough
    uint32_t dma_align;         // buffer alignment the host wants; 0 = anything goes
};

class host {
  public:
    virtual ~host() = default;
    DISALLOW_COPY_ASSIGN_AND_MOVE(host);

    // Issue one command, with optional data, and wait for it to finish. Returns the
    // command error; a data error is reported in req.data->error.
    virtual status_t request(request &req) = 0;

    // Apply new bus parameters. Fails only for what the card must be told about: the
    // 1.8V switch did not take, or the clock cannot be made.
    virtual status_t set_ios(const ios &ios) = 0;

    // Run the host's tuning procedure with CMD19 (SD) or CMD21 (MMC) at the current timing.
    virtual status_t execute_tuning(uint8_t opcode) = 0;

    // The card is holding DAT0 low.
    virtual bool card_busy() = 0;

    // Card detect. Hosts without one report the card present.
    virtual bool card_present() { return true; }

    // Pulse the eMMC RST_n line.
    virtual status_t hw_reset() { return ERR_NOT_SUPPORTED; }

    const caps &get_caps() const { return caps_; }
    const char *name() const { return name_; }

  protected:
    host(const caps &c, const char *name) : caps_(c), name_(name) {}

    // For a driver that only learns its capabilities after touching hardware; must be
    // called before register_host().
    void set_caps(const caps &c) { caps_ = c; }

  private:
    caps caps_;
    const char *const name_;
};

// Hand a host to the core. Probes the slot (SD then MMC, unless the caps rule one out)
// and publishes the card as the bio device named after the host, plus <name>boot0/1 for
// eMMC boot partitions. Blocks for the whole identification. ERR_NOT_FOUND means there is
// no usable card: the host stays registered and a later rescan can find one. After any other
// error the core has not taken the host. The host must outlive the core's use of it.
status_t register_host(host *h);

// Take a host back out of the core, unpublishing its block devices. Every handle to
// them must have been closed first.
status_t unregister_host(host *h);

// The data block a card returns for CMD19 (64 bytes, 4 bit bus) or CMD21 at 8 bit
// (128 bytes). For hosts whose tuning is software managed.
const uint8_t *tuning_block_pattern(sdmmc_bus_width width, size_t *len);

} // namespace sdmmc
