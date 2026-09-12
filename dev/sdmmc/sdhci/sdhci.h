/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <dev/sdmmc/host.h>
#include <dev/sdmmc/sdhci.h>
#include <kernel/event.h>
#include <kernel/spinlock.h>
#include <kernel/vm.h>
#include <lk/cpp.h>
#include <lk/reg.h>
#include <lktl/list.h>
#include <platform/interrupts.h>
#include <stdint.h>

#include "sdhci_hw.h"

// One SDHCI controller as an sdmmc host. Everything here runs on the caller's thread
// under the core's per host mutex; the interrupt handler only acknowledges status,
// records it and wakes the waiter.
struct sdhci_host final : public sdmmc::host, public lk::list_hook<> {
  public:
    explicit sdhci_host(const sdhci_config &cfg);
    ~sdhci_host() override;
    DISALLOW_COPY_ASSIGN_AND_MOVE(sdhci_host);

    // reset, decode the capabilities and hook the interrupt, ready for the sdmmc core. On
    // failure the interrupt is not hooked and the host can be deleted.
    status_t init();
    void quiesce();  // stop the controller from interrupting

    // sdmmc::host
    status_t request(sdmmc::request &req) override;
    status_t set_ios(const sdmmc::ios &ios) override;
    status_t execute_tuning(uint8_t opcode) override;
    bool card_busy() override;
    bool card_present() override;

    // for the C helpers and platform hooks
    uint8_t read8(uint32_t off) const { return mmio_read8(reg_ptr<uint8_t>(off)); }
    uint16_t read16(uint32_t off) const { return mmio_read16(reg_ptr<uint16_t>(off)); }
    uint32_t read32(uint32_t off) const { return mmio_read32(reg_ptr<uint32_t>(off)); }
    void write8(uint32_t off, uint8_t v) { mmio_write8(reg_ptr<uint8_t>(off), v); }
    void write16(uint32_t off, uint16_t v) { mmio_write16(reg_ptr<uint16_t>(off), v); }
    void write32(uint32_t off, uint32_t v) { mmio_write32(reg_ptr<uint32_t>(off), v); }

    status_t send_tuning(uint8_t opcode);
    void reset_lines(bool cmd, bool dat);
    uint8_t version() const { return version_; }
    bool is_emmc() const { return cfg_.flags & SDHCI_FLAG_EMMC; }
    bool is_dwc() const { return cfg_.flags & SDHCI_FLAG_DWC_MSHC; }
    sdmmc_bus_width bus_width() const { return ios_.width; }
    uint32_t vendor_area() const { return vendor_area1_; }
    void dump_regs();
    void set_dma_enabled(bool on) { dma_enabled_ = on; }
    bool dma_enabled() const { return dma_enabled_ && dma_mode_ != dma_mode::none; }

  private:
    enum class dma_mode : uint8_t { none, adma2_32, adma2_64_v3, adma2_64_v4 };

    template <typename T>
    volatile T *reg_ptr(uint32_t off) const {
        return reinterpret_cast<volatile T *>(regs_ + off);
    }

    status_t reset(uint8_t mask);
    status_t set_clock(uint32_t hz);
    void set_power(bool on, sdmmc_signal_voltage vsig);
    status_t set_signal_voltage(sdmmc_signal_voltage vsig);
    void set_bus_width(sdmmc_bus_width w);
    void set_uhs_mode(sdmmc_timing t);
    status_t setup_dma();
    status_t prepare_dma(void *buf, size_t len, bool write);
    status_t wait_inhibit(bool data);
    status_t wait_irq(uint32_t mask, lk_time_t timeout, uint32_t *status);
    status_t pio_transfer(sdmmc::transfer &d, lk_time_t timeout);
    status_t wait_busy_end(lk_time_t timeout);
    status_t status_to_error(uint32_t status, bool *cmd_error, bool *data_error);
    status_t standard_tuning(uint8_t opcode);
    void set_irq_mask(uint32_t mask);
    handler_return irq_handler();

    const sdhci_config cfg_;
    const uintptr_t regs_;

    uint8_t version_ = 0;
    uint32_t caps0_ = 0;
    uint32_t caps1_ = 0;
    uint32_t base_clock_hz_ = 0;
    uint32_t timeout_clock_hz_ = 0;
    uint32_t max_block_size_ = 512;
    uint32_t vendor_area1_ = 0;
    bool v4_mode_ = false;
    uint32_t dma_align_ = 4;
    bool noncoherent_ = false;

    dma_mode dma_mode_ = dma_mode::none;
    size_t desc_size_ = 0;
    size_t desc_count_ = 0;
    uint8_t *desc_table_ = nullptr;
    paddr_t desc_table_pa_ = 0;
    vm_pa_run *runs_ = nullptr;
    uint8_t *bounce_ = nullptr;      // aligned copy of a buffer the engine cannot take directly
    size_t bounce_size_ = 0;
    bool dma_enabled_ = true;

    sdmmc::ios ios_{};
    bool ios_applied_ = false;
    uint32_t actual_clock_hz_ = 0;

    event_t irq_event_;
    spin_lock_t lock_ = SPIN_LOCK_INITIAL_VALUE;
    uint32_t irq_pending_ = 0;
    uint32_t irq_mask_ = 0;

    uint8_t tuning_buf_[128] __ALIGNED(8){};
};

// A host by its device name, for the console.
sdhci_host *sdhci_host_by_name(const char *name);
