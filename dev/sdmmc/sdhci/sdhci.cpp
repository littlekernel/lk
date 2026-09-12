/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include "sdhci.h"

#include <arch/defines.h>
#include <arch/ops.h>
#include <dev/sdmmc/protocol.h>
#include <kernel/mutex.h>
#include <kernel/thread.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <new>
#include <platform.h>
#include <platform/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOCAL_TRACE 0

using namespace sdhci_reg;

namespace {

constexpr lk_time_t CMD_TIMEOUT = 1000;
constexpr lk_time_t RESET_TIMEOUT = 100;
constexpr lk_time_t CLOCK_STABLE_TIMEOUT = 150;
constexpr lk_time_t BUSY_TIMEOUT = 1000;
constexpr lk_time_t R1B_TIMEOUT = 3000;  // the most EXT_CSD can ask for a CMD6 is 2550
constexpr lk_time_t TUNING_BLOCK_TIMEOUT = 50;
constexpr uint32_t DEFAULT_MAX_REQUEST = 256 * 1024;
constexpr uint32_t MAX_TUNING_LOOPS = 40;

// Interrupts the driver cares about.
constexpr uint32_t IRQ_NORMAL_MASK = INT_CMD_COMPLETE | INT_TRANSFER_COMPLETE | INT_DMA |
                                     INT_BUFFER_WRITE_READY | INT_BUFFER_READ_READY;
constexpr uint32_t IRQ_ERROR_MASK = INT_ERR_CMD_TIMEOUT | INT_ERR_CMD_CRC | INT_ERR_CMD_END_BIT |
                                    INT_ERR_CMD_INDEX | INT_ERR_DATA_TIMEOUT | INT_ERR_DATA_CRC |
                                    INT_ERR_DATA_END_BIT | INT_ERR_CURRENT_LIMIT |
                                    INT_ERR_AUTO_CMD | INT_ERR_ADMA | INT_ERR_TUNING |
                                    INT_ERR_RESPONSE;

lk_time_t data_timeout_ms(const sdmmc::transfer &d) {
    if (d.timeout_ms) {
        return d.timeout_ms;
    }
    return (d.write ? 5000 : 1000) + 2 * d.blocks;
}

// every host handed to the core; they are never taken out again
lk::list<sdhci_host> hosts;
Mutex hosts_lock;

} // namespace

sdhci_host *sdhci_host_by_name(const char *name) {
    AutoLock guard(hosts_lock);
    for (auto &h : hosts) {
        if (!strcmp(h.name(), name)) {
            return &h;
        }
    }
    return nullptr;
}

sdhci_host::sdhci_host(const sdhci_config &cfg)
    : sdmmc::host(sdmmc::caps{}, cfg.name), cfg_(cfg), regs_(cfg.regs) {
    event_init(&irq_event_, false, EVENT_FLAG_AUTOUNSIGNAL);
}

sdhci_host::~sdhci_host() {
    if (desc_table_) {
        vmm_free_region(vmm_get_kernel_aspace(), (vaddr_t)desc_table_);
    }
    if (bounce_) {
        vmm_free_region(vmm_get_kernel_aspace(), (vaddr_t)bounce_);
    }
    free(runs_);
    event_destroy(&irq_event_);
}

status_t sdhci_host::reset(uint8_t mask) {
    write8(SOFTWARE_RESET, mask);
    const lk_time_t start = current_time();
    while (read8(SOFTWARE_RESET) & mask) {
        if (current_time() - start > RESET_TIMEOUT) {
            printf("sdhci: %s: reset %#x timed out\n", name(), mask);
            return ERR_TIMED_OUT;
        }
        spin(10);
    }
    if (mask & RESET_ALL) {
        // a full reset clears the interrupt enables and any vendor PHY state
        set_irq_mask(irq_mask_);
        if (cfg_.ops && cfg_.ops->post_reset) {
            cfg_.ops->post_reset(this, cfg_.cookie);
        }
    }
    return NO_ERROR;
}

void sdhci_host::reset_lines(bool cmd, bool dat) {
    uint8_t mask = (cmd ? RESET_CMD : 0) | (dat ? RESET_DAT : 0);
    if (mask) {
        reset(mask);
        if (is_dwc() && cmd) {
            // the DesignWare core leaves a stale command complete behind a CMD reset
            write32(INT_STATUS, INT_CMD_COMPLETE);
        }
    }
}

void sdhci_host::set_irq_mask(uint32_t mask) {
    irq_mask_ = mask;
    write32(INT_STATUS_ENABLE, mask);
    write32(INT_SIGNAL_ENABLE, (cfg_.flags & SDHCI_FLAG_POLL) ? 0 : mask);
}

handler_return sdhci_host::irq_handler() {
    // Until every bit is clear: an MSI is only sent when the condition goes from clear to
    // set, so a bit latched between the read and the write would otherwise be lost.
    uint32_t seen = 0;
    spin_lock(&lock_);
    for (int i = 0; i < 16; i++) {
        const uint32_t status = read32(INT_STATUS);
        if (status == 0 || status == 0xffffffff) {
            break;
        }
        write32(INT_STATUS, status);
        seen |= status;
    }
    irq_pending_ |= seen;
    spin_unlock(&lock_);

    if (seen == 0) {
        // shared line, not ours
        return INT_NO_RESCHEDULE;
    }
    event_signal(&irq_event_, false);
    return INT_RESCHEDULE;
}

// Wait until any bit of mask, or an error, shows up. Consumes what it returns.
status_t sdhci_host::wait_irq(uint32_t mask, lk_time_t timeout, uint32_t *status_out) {
    const uint32_t wanted = mask | INT_ERROR | INT_ERR_MASK;
    const lk_time_t start = current_time();
    for (;;) {
        if (cfg_.flags & SDHCI_FLAG_POLL) {
            const uint32_t s = read32(INT_STATUS);
            if (s & wanted) {
                write32(INT_STATUS, s & wanted);
                *status_out = s & wanted;
                return NO_ERROR;
            }
        } else {
            uint32_t s;
            {
                AutoSpinLock guard(&lock_);
                s = irq_pending_ & wanted;
                irq_pending_ &= ~s;
            }
            if (s) {
                *status_out = s;
                return NO_ERROR;
            }
        }

        const lk_time_t elapsed = current_time() - start;
        if (elapsed >= timeout) {
            *status_out = 0;
            return ERR_TIMED_OUT;
        }
        if (cfg_.flags & SDHCI_FLAG_POLL) {
            spin(10);
        } else {
            event_wait_timeout(&irq_event_, timeout - elapsed);
        }
    }
}

status_t sdhci_host::wait_inhibit(bool data) {
    uint32_t mask = PSTATE_CMD_INHIBIT | (data ? (uint32_t)PSTATE_DAT_INHIBIT : 0u);
    const lk_time_t start = current_time();
    while (read32(PRESENT_STATE) & mask) {
        if (current_time() - start > BUSY_TIMEOUT) {
            printf("sdhci: %s: inhibit bits %#x stuck (state %#x)\n", name(), mask,
                   read32(PRESENT_STATE));
            return ERR_TIMED_OUT;
        }
        spin(10);
    }
    return NO_ERROR;
}

// Translate the error half of INT_STATUS into a status code and say which lines need
// a reset.
status_t sdhci_host::status_to_error(uint32_t status, bool *cmd_error, bool *data_error) {
    *cmd_error = status & INT_ERR_CMD_MASK;
    *data_error = status & INT_ERR_DATA_MASK;
    if (!(status & INT_ERR_MASK)) {
        return NO_ERROR;
    }
    if (status & INT_ERR_CMD_TIMEOUT) {
        return ERR_TIMED_OUT;
    }
    if (status & (INT_ERR_CMD_CRC | INT_ERR_CMD_END_BIT | INT_ERR_CMD_INDEX)) {
        return ERR_CRC_FAIL;
    }
    if (status & INT_ERR_DATA_TIMEOUT) {
        return ERR_TIMED_OUT;
    }
    if (status & (INT_ERR_DATA_CRC | INT_ERR_DATA_END_BIT)) {
        return ERR_CRC_FAIL;
    }
    if (status & INT_ERR_ADMA) {
        printf("sdhci: %s: ADMA error, status %#x address %#llx\n", name(),
               read8(ADMA_ERROR_STATUS), (unsigned long long)read32(ADMA_ADDRESS) |
               ((unsigned long long)read32(ADMA_ADDRESS + 4) << 32));
        return ERR_IO;
    }
    if (status & INT_ERR_AUTO_CMD) {
        LTRACEF("%s: auto cmd error %#x\n", name(), read16(AUTO_CMD_ERROR_STATUS));
        return ERR_IO;
    }
    return ERR_IO;
}

// Move the blocks through the buffer data port, one block per buffer ready.
status_t sdhci_host::pio_transfer(sdmmc::transfer &d, lk_time_t timeout) {
    const uint32_t ready_bit = d.write ? INT_BUFFER_WRITE_READY : INT_BUFFER_READ_READY;
    const uint32_t enable_bit = d.write ? PSTATE_BUFFER_WRITE_ENABLE : PSTATE_BUFFER_READ_ENABLE;
    uint8_t *ptr = static_cast<uint8_t *>(d.buf);  // any alignment
    const uint32_t words = d.block_size / 4;
    const lk_time_t start = current_time();

    for (uint32_t blk = 0; blk < d.blocks; blk++) {
        while (!(read32(PRESENT_STATE) & enable_bit)) {
            uint32_t status;
            const lk_time_t elapsed = current_time() - start;
            const lk_time_t remaining = elapsed < timeout ? timeout - elapsed : 0;
            status_t err = wait_irq(ready_bit, remaining, &status);
            if (err != NO_ERROR) {
                return err;
            }
            if (status & INT_ERR_MASK) {
                bool ce, de;
                return status_to_error(status, &ce, &de);
            }
        }
        if (d.write) {
            for (uint32_t i = 0; i < words; i++) {
                uint32_t v;
                memcpy(&v, ptr, sizeof(v));
                write32(BUFFER_DATA_PORT, v);
                ptr += sizeof(v);
            }
        } else {
            for (uint32_t i = 0; i < words; i++) {
                const uint32_t v = read32(BUFFER_DATA_PORT);
                memcpy(ptr, &v, sizeof(v));
                ptr += sizeof(v);
            }
        }
    }
    return NO_ERROR;
}

// After an R1b response, wait for the busy signalling to end.
status_t sdhci_host::wait_busy_end(lk_time_t timeout) {
    uint32_t status;
    status_t err = wait_irq(INT_TRANSFER_COMPLETE, timeout, &status);
    if (err == NO_ERROR) {
        if (status & INT_ERR_MASK) {
            bool ce, de;
            return status_to_error(status, &ce, &de);
        }
        return NO_ERROR;
    }
    // no completion: fall back to watching the line
    const lk_time_t start = current_time();
    while (card_busy()) {
        if (current_time() - start > timeout) {
            return ERR_TIMED_OUT;
        }
        thread_sleep(1);
    }
    return NO_ERROR;
}

status_t sdhci_host::request(sdmmc::request &req) {
    sdmmc::command &c = req.cmd;
    sdmmc::transfer *d = req.data;

    c.error = NO_ERROR;
    memset(c.resp, 0, sizeof(c.resp));
    if (d) {
        d->error = NO_ERROR;
        d->bytes_done = 0;
        if (d->blocks == 0 || d->block_size == 0 || d->block_size > max_block_size_ ||
            (d->block_size & 3) || d->blocks > 65535) {
            return c.error = ERR_INVALID_ARGS;
        }
    }

    const bool busy_rsp = (c.flags & sdmmc::RSP_BUSY) && !(c.flags & sdmmc::CMD_ABORT);
    status_t err = wait_inhibit(d != nullptr || busy_rsp);
    if (err != NO_ERROR) {
        reset_lines(true, true);
        return c.error = ERR_BUSY;
    }

    // drop anything stale before the command goes out
    {
        AutoSpinLock guard(&lock_);
        write32(INT_STATUS, irq_mask_);
        irq_pending_ = 0;
    }

    uint16_t mode = 0;
    bool use_dma = false;
    bool bounced = false;
    if (d) {
        const size_t len = (size_t)d->block_size * d->blocks;
        if (dma_enabled()) {
            use_dma = prepare_dma(d->buf, len, d->write) == NO_ERROR;
            if (!use_dma && bounce_ && len <= bounce_size_) {
                // a buffer the engine cannot take directly goes through the aligned copy
                if (d->write) {
                    memcpy(bounce_, d->buf, len);
                }
                use_dma = prepare_dma(bounce_, len, d->write) == NO_ERROR;
                bounced = use_dma;
            }
        }
        if (use_dma) {
            mode |= XFER_DMA_EN;
        }
        // 512K SDMA boundary in the top bits, harmless for ADMA
        write16(BLOCK_SIZE, (7u << 12) | d->block_size);
        if (v4_mode_ && version_ >= VERSION_410) {
            // 32 bit block count, which 4.00 does not have yet
            write16(BLOCK_COUNT, 0);
            write32(SDMA_ADDR, d->blocks);
        } else {
            write16(BLOCK_COUNT, d->blocks);
            if (req.stop == sdmmc::stop_mode::auto_cmd23) {
                write32(SDMA_ADDR, req.sbc_count);
            }
        }
        if (d->blocks > 1) {
            mode |= XFER_MULTI_BLOCK | XFER_BLOCK_COUNT_EN;
        }
        if (!d->write) {
            mode |= XFER_READ;
        }
        if (req.stop == sdmmc::stop_mode::auto_cmd23) {
            mode |= XFER_AUTO_CMD23;
        }
    }

    uint16_t command = cmd_index(c.opcode);
    if (!(c.flags & sdmmc::RSP_PRESENT)) {
        command |= CMD_RESP_NONE;
    } else if (c.flags & sdmmc::RSP_136) {
        command |= CMD_RESP_136;
    } else if (busy_rsp) {
        command |= CMD_RESP_48_BUSY;
    } else {
        command |= CMD_RESP_48;
    }
    if (c.flags & sdmmc::RSP_CRC) {
        command |= CMD_CRC_CHECK;
    }
    if (c.flags & sdmmc::RSP_OPCODE) {
        command |= CMD_INDEX_CHECK;
    }
    if (d) {
        command |= CMD_DATA_PRESENT;
    }
    if (c.flags & sdmmc::CMD_ABORT) {
        command |= CMD_TYPE_ABORT;
    }

    LTRACEF("%s: CMD%u arg %#x cmd %#x mode %#x dma %d\n", name(), c.opcode, c.arg, command, mode,
            use_dma);

    write8(TIMEOUT_CONTROL, 0xe);
    write32(ARGUMENT, c.arg);
    write16(TRANSFER_MODE, mode);
    wmb();
    write16(COMMAND, command);

    uint32_t status;
    err = wait_irq(INT_CMD_COMPLETE, CMD_TIMEOUT, &status);
    bool cmd_error = false, data_error = false;
    if (err == NO_ERROR && (status & INT_ERR_MASK)) {
        err = status_to_error(status, &cmd_error, &data_error);
    }
    if (err != NO_ERROR) {
        if (err != ERR_TIMED_OUT || !(status & INT_ERR_CMD_TIMEOUT)) {
            LTRACEF("%s: CMD%u failed: err %d status %#x\n", name(), c.opcode, err, status);
        }
        reset_lines(true, d != nullptr || data_error || err == ERR_TIMED_OUT);
        return c.error = err;
    }

    if (c.flags & sdmmc::RSP_PRESENT) {
        if (c.flags & sdmmc::RSP_136) {
            // the controller drops the CRC byte, shift everything back up over it
            for (int i = 0; i < 4; i++) {
                c.resp[i] = read32(RESPONSE + (3 - i) * 4) << 8;
                if (i != 3) {
                    c.resp[i] |= read8(RESPONSE + (3 - i) * 4 - 1);
                }
            }
        } else {
            c.resp[0] = read32(RESPONSE);
        }
    }

    if (d) {
        const lk_time_t timeout = data_timeout_ms(*d);
        if (use_dma) {
            err = wait_irq(INT_TRANSFER_COMPLETE, timeout, &status);
        } else {
            err = pio_transfer(*d, timeout);
            if (err == NO_ERROR) {
                err = wait_irq(INT_TRANSFER_COMPLETE, timeout, &status);
            }
        }
        if (err == NO_ERROR && (status & INT_ERR_MASK)) {
            err = status_to_error(status, &cmd_error, &data_error);
        }
        if (err != NO_ERROR) {
            LTRACEF("%s: CMD%u data failed: err %d status %#x\n", name(), c.opcode, err, status);
            reset_lines(true, true);
            d->error = err;
            return NO_ERROR;
        }
        d->bytes_done = d->blocks * d->block_size;
        rmb();
        if (use_dma && !d->write) {
            uint8_t *dma_buf = bounced ? bounce_ : static_cast<uint8_t *>(d->buf);
            if (noncoherent_) {
                // drop anything the cpu pulled in while the controller was writing
                arch_invalidate_cache_range((addr_t)dma_buf, d->bytes_done);
            }
            if (bounced) {
                memcpy(d->buf, bounce_, d->bytes_done);
            }
        }
    } else if (busy_rsp) {
        err = wait_busy_end(R1B_TIMEOUT);
        if (err != NO_ERROR) {
            LTRACEF("%s: CMD%u busy wait failed (%d)\n", name(), c.opcode, err);
            reset_lines(false, true);
            return c.error = err;
        }
    } else if (c.flags & sdmmc::RSP_BUSY) {
        // an abort command goes out without the busy check, so watch the line instead
        const lk_time_t start = current_time();
        while (card_busy()) {
            if (current_time() - start > R1B_TIMEOUT) {
                return c.error = ERR_TIMED_OUT;
            }
            thread_sleep(1);
        }
    }
    return NO_ERROR;
}

status_t sdhci_host::setup_dma() {
    if (cfg_.flags & SDHCI_FLAG_NO_DMA) {
        return NO_ERROR;
    }
    if (!(caps0_ & CAP_ADMA2)) {
        return NO_ERROR;
    }

    const bool no64 = cfg_.quirks & SDHCI_QUIRK_NO_64BIT_DMA;
    if (version_ >= VERSION_400 && (caps0_ & CAP_64BIT_V4) && !no64 &&
        !(cfg_.quirks & SDHCI_QUIRK_NO_V4_MODE)) {
        dma_mode_ = dma_mode::adma2_64_v4;
        desc_size_ = sizeof(adma2_desc64_v4);
    } else if ((caps0_ & CAP_64BIT_V3) && !no64) {
        dma_mode_ = dma_mode::adma2_64_v3;
        desc_size_ = sizeof(adma2_desc64_v3);
    } else {
        dma_mode_ = dma_mode::adma2_32;
        desc_size_ = sizeof(adma2_desc32);
    }

    // worst case one run per page plus the ends, doubled for boundary splits
    const uint32_t max_request = get_caps().max_request_bytes;
    desc_count_ = (max_request / PAGE_SIZE + 2) * 2;
    runs_ = static_cast<vm_pa_run *>(malloc(desc_count_ * sizeof(vm_pa_run)));
    if (!runs_) {
        dma_mode_ = dma_mode::none;
        return ERR_NO_MEMORY;
    }

    char str[32];
    snprintf(str, sizeof(str), "sdhci %s adma", name());
    // cached on purpose: the writes are ordered with an explicit barrier before the
    // controller is pointed at the table, and a cached mapping is what a hypervisor
    // needs too
    status_t err = vmm_alloc_contiguous(vmm_get_kernel_aspace(), str,
                                        PAGE_ALIGN(desc_count_ * desc_size_),
                                        (void **)&desc_table_, 0, 0,
                                        ARCH_MMU_FLAG_PERM_READ | ARCH_MMU_FLAG_PERM_WRITE | ARCH_MMU_FLAG_CACHED);
    if (err != NO_ERROR) {
        free(runs_);
        runs_ = nullptr;
        dma_mode_ = dma_mode::none;
        return err;
    }
    desc_table_pa_ = vaddr_to_paddr(desc_table_);
    if (dma_mode_ == dma_mode::adma2_32 &&
        (uint64_t)desc_table_pa_ + desc_count_ * desc_size_ > 0x100000000ull) {
        // the controller cannot reach the table
        vmm_free_region(vmm_get_kernel_aspace(), (vaddr_t)desc_table_);
        desc_table_ = nullptr;
        free(runs_);
        runs_ = nullptr;
        dma_mode_ = dma_mode::none;
        return ERR_NO_MEMORY;
    }

    // a page aligned copy buffer for transfers the engine cannot address directly
    bounce_size_ = PAGE_ALIGN(max_request);
    snprintf(str, sizeof(str), "sdhci %s bounce", name());
    err = vmm_alloc_contiguous(vmm_get_kernel_aspace(), str, bounce_size_, (void **)&bounce_, 0, 0,
                               ARCH_MMU_FLAG_PERM_READ | ARCH_MMU_FLAG_PERM_WRITE | ARCH_MMU_FLAG_CACHED);
    if (err != NO_ERROR) {
        bounce_ = nullptr;
        bounce_size_ = 0;
    }

    uint8_t hc1 = read8(HOST_CONTROL1) & ~HC1_DMA_MASK;
    if (dma_mode_ == dma_mode::adma2_64_v4) {
        v4_mode_ = true;
        uint16_t hc2 = read16(HOST_CONTROL2);
        hc2 |= HC2_HOST_VERSION_4 | HC2_64BIT_ADDRESSING;
        write16(HOST_CONTROL2, hc2);
        hc1 |= HC1_DMA_ADMA2_32;
    } else if (dma_mode_ == dma_mode::adma2_64_v3) {
        hc1 |= HC1_DMA_ADMA2_64;
    } else {
        hc1 |= HC1_DMA_ADMA2_32;
    }
    write8(HOST_CONTROL1, hc1);

    dprintf(INFO, "sdhci: %s: ADMA2 %s, %zu descriptors at %p (pa %#lx)\n", name(),
            dma_mode_ == dma_mode::adma2_64_v4 ? "64 bit v4"
            : dma_mode_ == dma_mode::adma2_64_v3 ? "64 bit"
                                                 : "32 bit",
            desc_count_, desc_table_, desc_table_pa_);
    return NO_ERROR;
}

// Build the descriptor table for a transfer. ERR_NOT_SUPPORTED means the buffer is not
// one the engine can take (alignment, reach, too fragmented).
status_t sdhci_host::prepare_dma(void *buf, size_t len, bool write) {
    if (dma_mode_ == dma_mode::none) {
        return ERR_NOT_SUPPORTED;
    }
    if (((uintptr_t)buf & (dma_align_ - 1)) || (len & (dma_align_ - 1))) {
        return ERR_NOT_SUPPORTED;
    }

    size_t run_count = desc_count_;
    status_t err = vm_va_to_pa_runs(buf, len, ADMA2_MAX_RUN, runs_, &run_count);
    if (err != NO_ERROR) {
        return ERR_NOT_SUPPORTED;
    }

    size_t n = 0;
    for (size_t i = 0; i < run_count; i++) {
        paddr_t addr = runs_[i].address;
        size_t remaining = runs_[i].length;
        while (remaining > 0) {
            size_t chunk = remaining;
            if (is_dwc()) {
                // the DesignWare engine cannot cross a 128 MiB boundary in one descriptor
                const size_t to_boundary = DWC_ADMA_BOUNDARY - (addr & (DWC_ADMA_BOUNDARY - 1));
                chunk = MIN(chunk, to_boundary);
            }
            if (dma_mode_ == dma_mode::adma2_32 && ((uint64_t)addr + chunk) > 0x100000000ull) {
                return ERR_NOT_SUPPORTED;
            }
            if (n >= desc_count_) {
                return ERR_NOT_SUPPORTED;
            }
            uint8_t *desc = desc_table_ + n * desc_size_;
            const uint16_t attr = ADMA_VALID | ADMA_ACT_TRAN;
            switch (dma_mode_) {
                case dma_mode::adma2_32: {
                    auto *dd = reinterpret_cast<adma2_desc32 *>(desc);
                    dd->attr = attr;
                    dd->len = chunk;
                    dd->addr = addr;
                    break;
                }
                case dma_mode::adma2_64_v3: {
                    auto *dd = reinterpret_cast<adma2_desc64_v3 *>(desc);
                    dd->attr = attr;
                    dd->len = chunk;
                    dd->addr_lo = addr;
                    dd->addr_hi = (uint64_t)addr >> 32;
                    break;
                }
                case dma_mode::adma2_64_v4: {
                    auto *dd = reinterpret_cast<adma2_desc64_v4 *>(desc);
                    dd->attr = attr;
                    dd->len = chunk;
                    dd->addr_lo = addr;
                    dd->addr_hi = (uint64_t)addr >> 32;
                    dd->reserved = 0;
                    break;
                }
                default:
                    return ERR_NOT_SUPPORTED;
            }
            n++;
            addr += chunk;
            remaining -= chunk;
        }
    }
    DEBUG_ASSERT(n > 0);
    // mark the last one
    reinterpret_cast<adma2_desc32 *>(desc_table_ + (n - 1) * desc_size_)->attr |= ADMA_END;

    if (noncoherent_) {
        // the controller reads the table and the buffer straight from memory
        arch_clean_cache_range((addr_t)desc_table_, n * desc_size_);
        if (write) {
            arch_clean_cache_range((addr_t)buf, len);
        } else {
            arch_clean_invalidate_cache_range((addr_t)buf, len);
        }
    }
    wmb();
    write32(ADMA_ADDRESS, desc_table_pa_);
    write32(ADMA_ADDRESS + 4, (uint64_t)desc_table_pa_ >> 32);
    LTRACEF("%s: %zu descriptors for %zu bytes\n", name(), n, len);
    return NO_ERROR;
}

status_t sdhci_host::set_clock(uint32_t hz) {
    write16(CLOCK_CONTROL, 0);
    actual_clock_hz_ = 0;
    if (hz == 0) {
        return NO_ERROR;
    }

    uint32_t base = base_clock_hz_;
    if (cfg_.ops && cfg_.ops->set_base_clock) {
        base = cfg_.ops->set_base_clock(this, cfg_.cookie, hz);
    }
    if (base == 0) {
        return ERR_NOT_SUPPORTED;
    }

    uint32_t div;
    if (version_ >= VERSION_300) {
        if (hz >= base) {
            div = 0;
        } else {
            div = (base + 2 * hz - 1) / (2 * hz);
            if (div > 1023) {
                div = 1023;
            }
        }
    } else {
        div = 0;
        if (hz < base) {
            for (div = 1; div < 128; div <<= 1) {
                if (base / (2 * div) <= hz) {
                    break;
                }
            }
        }
    }
    if ((cfg_.quirks & SDHCI_QUIRK_CLOCK_DIV_ZERO_BROKEN) && div == 0) {
        div = 1;
    }
    actual_clock_hz_ = div ? base / (2 * div) : base;

    uint16_t clk = ((div & 0xff) << CLK_DIV_LO_SHIFT) | (((div >> 8) & 3) << CLK_DIV_HI_SHIFT) |
                   CLK_INTERNAL_EN;
    write16(CLOCK_CONTROL, clk);
    lk_time_t start = current_time();
    while (!(read16(CLOCK_CONTROL) & CLK_INTERNAL_STABLE)) {
        if (current_time() - start > CLOCK_STABLE_TIMEOUT) {
            printf("sdhci: %s: internal clock never stabilized\n", name());
            return ERR_TIMED_OUT;
        }
        spin(10);
    }
    if (version_ >= VERSION_410) {
        clk |= CLK_PLL_EN;
        write16(CLOCK_CONTROL, clk);
        start = current_time();
        while (!(read16(CLOCK_CONTROL) & CLK_INTERNAL_STABLE)) {
            if (current_time() - start > CLOCK_STABLE_TIMEOUT) {
                printf("sdhci: %s: PLL never stabilized\n", name());
                return ERR_TIMED_OUT;
            }
            spin(10);
        }
    }
    clk |= CLK_SD_EN;
    write16(CLOCK_CONTROL, clk);
    LTRACEF("%s: clock %u Hz requested, base %u div %u -> %u Hz\n", name(), hz, base, div,
            actual_clock_hz_);
    return NO_ERROR;
}

void sdhci_host::set_power(bool on, sdmmc_signal_voltage vsig) {
    if (!on) {
        write8(POWER_CONTROL, 0);
        return;
    }
    uint8_t pwr;
    if (vsig == SDMMC_SIGNAL_1V8 && (caps0_ & CAP_1V8) && !(caps0_ & CAP_3V3)) {
        pwr = PWR_1V8;
    } else if (caps0_ & CAP_3V3) {
        pwr = PWR_3V3;
    } else if (caps0_ & CAP_3V0) {
        pwr = PWR_3V0;
    } else {
        pwr = PWR_1V8;
    }
    // select the voltage, then switch it on
    write8(POWER_CONTROL, pwr);
    write8(POWER_CONTROL, pwr | PWR_ON);
}

status_t sdhci_host::set_signal_voltage(sdmmc_signal_voltage vsig) {
    if (vsig == SDMMC_SIGNAL_1V2) {
        return ERR_NOT_SUPPORTED;
    }
    if (version_ < VERSION_300) {
        return vsig == SDMMC_SIGNAL_3V3 ? NO_ERROR : ERR_NOT_SUPPORTED;
    }
    uint16_t hc2 = read16(HOST_CONTROL2);
    if (vsig == SDMMC_SIGNAL_1V8) {
        hc2 |= HC2_1V8_SIGNALING;
    } else {
        hc2 &= ~HC2_1V8_SIGNALING;
    }
    write16(HOST_CONTROL2, hc2);
    // the regulator gets 5 ms, then the bit says whether it took
    thread_sleep(5);
    const bool is_1v8 = read16(HOST_CONTROL2) & HC2_1V8_SIGNALING;
    if (is_1v8 != (vsig == SDMMC_SIGNAL_1V8) && !(cfg_.flags & SDHCI_FLAG_FIXED_1V8)) {
        LTRACEF("%s: signal voltage switch to %s did not take\n", name(),
                vsig == SDMMC_SIGNAL_1V8 ? "1.8V" : "3.3V");
        return ERR_IO;
    }
    return NO_ERROR;
}

void sdhci_host::set_bus_width(sdmmc_bus_width w) {
    uint8_t hc1 = read8(HOST_CONTROL1) & ~(HC1_4BIT | HC1_8BIT);
    if (w == SDMMC_BUS_WIDTH_8) {
        hc1 |= HC1_8BIT;
    } else if (w == SDMMC_BUS_WIDTH_4) {
        hc1 |= HC1_4BIT;
    }
    write8(HOST_CONTROL1, hc1);
}

void sdhci_host::set_uhs_mode(sdmmc_timing t) {
    if (version_ < VERSION_300) {
        return;
    }
    uint16_t mode;
    switch (t) {
        case SDMMC_TIMING_LEGACY:
        case SDMMC_TIMING_UHS_SDR12:
            mode = HC2_UHS_SDR12;
            break;
        case SDMMC_TIMING_MMC_HS:
        case SDMMC_TIMING_SD_HS:
        case SDMMC_TIMING_UHS_SDR25:
            mode = HC2_UHS_SDR25;
            break;
        case SDMMC_TIMING_UHS_SDR50:
            mode = HC2_UHS_SDR50;
            break;
        case SDMMC_TIMING_UHS_SDR104:
        case SDMMC_TIMING_MMC_HS200:
            mode = HC2_UHS_SDR104;
            break;
        case SDMMC_TIMING_UHS_DDR50:
        case SDMMC_TIMING_MMC_DDR52:
            mode = HC2_UHS_DDR50;
            break;
        case SDMMC_TIMING_MMC_HS400:
        case SDMMC_TIMING_MMC_HS400ES:
            mode = is_dwc() ? HC2_UHS_HS400_DWC : HC2_UHS_HS400;
            break;
        default:
            mode = HC2_UHS_SDR12;
            break;
    }
    uint16_t hc2 = read16(HOST_CONTROL2) & ~HC2_UHS_MASK;
    write16(HOST_CONTROL2, hc2 | mode);
}

status_t sdhci_host::set_ios(const sdmmc::ios &ios) {
    LTRACEF("%s: clock %u width %d timing %s vsig %d power %d\n", name(), ios.clock_hz, ios.width,
            sdmmc_timing_name(ios.timing), ios.vsig, ios.power_on);

    if (!ios.power_on) {
        if (ios_.power_on || !ios_applied_) {
            set_clock(0);
            set_power(false, ios.vsig);
        }
        ios_ = ios;
        ios_applied_ = true;
        return NO_ERROR;
    }

    const bool powering_up = !ios_.power_on || !ios_applied_;
    if (powering_up) {
        set_power(true, ios.vsig);
    }

    const bool clock_change = powering_up || ios.clock_hz != ios_.clock_hz ||
                              ios.timing != ios_.timing || ios.vsig != ios_.vsig;
    if (clock_change) {
        write16(CLOCK_CONTROL, read16(CLOCK_CONTROL) & ~CLK_SD_EN);
    }

    set_bus_width(ios.width);

    uint8_t hc1 = read8(HOST_CONTROL1);
    if (ios.timing != SDMMC_TIMING_LEGACY && !(cfg_.quirks & SDHCI_QUIRK_NO_HISPD_BIT)) {
        hc1 |= HC1_HIGH_SPEED;
    } else {
        hc1 &= ~HC1_HIGH_SPEED;
    }
    write8(HOST_CONTROL1, hc1);

    set_uhs_mode(ios.timing);

    if (powering_up || ios.vsig != ios_.vsig) {
        status_t err = set_signal_voltage(ios.vsig);
        if (err != NO_ERROR) {
            ios_ = ios;
            ios_.vsig = ios_.vsig == SDMMC_SIGNAL_1V8 ? SDMMC_SIGNAL_3V3 : ios_.vsig;
            return err;
        }
    }

    if (version_ >= VERSION_300) {
        uint16_t hc2 = read16(HOST_CONTROL2) & ~HC2_DRIVER_STRENGTH_MASK;
        hc2 |= (ios.drv_type & 3) << HC2_DRIVER_STRENGTH_SHIFT;
        write16(HOST_CONTROL2, hc2);
    }

    if (is_dwc()) {
        uint16_t ctrl = read16(vendor_area1_ + DWC_EMMC_CTRL);
        if (ios.timing == SDMMC_TIMING_MMC_HS400ES) {
            ctrl |= DWC_EMMC_CTRL_ENH_STROBE;
        } else {
            ctrl &= ~DWC_EMMC_CTRL_ENH_STROBE;
        }
        write16(vendor_area1_ + DWC_EMMC_CTRL, ctrl);
    }

    // what the registers hold from here on, whether or not the clock works out
    ios_ = ios;
    ios_applied_ = true;

    if (clock_change) {
        status_t err = set_clock(ios.clock_hz);
        if (err != NO_ERROR) {
            return err;
        }
        if (cfg_.ops && cfg_.ops->set_timing && ios.clock_hz != 0) {
            return cfg_.ops->set_timing(this, cfg_.cookie, ios.timing, actual_clock_hz_);
        }
    }
    return NO_ERROR;
}

bool sdhci_host::card_busy() {
    return !(read32(PRESENT_STATE) & PSTATE_DAT0);
}

bool sdhci_host::card_present() {
    if (cfg_.flags & (SDHCI_FLAG_EMMC | SDHCI_FLAG_NO_CD)) {
        return true;
    }
    return read32(PRESENT_STATE) & PSTATE_CARD_INSERTED;
}

// One tuning block read, checked against the pattern: a step of a software sweep.
status_t sdhci_host::send_tuning(uint8_t opcode) {
    size_t len;
    const uint8_t *pattern = sdmmc::tuning_block_pattern(
        opcode == sdmmc::CMD21_SEND_TUNING_BLOCK_HS200 ? ios_.width : SDMMC_BUS_WIDTH_4, &len);

    sdmmc::transfer d{};
    d.buf = tuning_buf_;
    d.block_size = len;
    d.blocks = 1;
    d.timeout_ms = TUNING_BLOCK_TIMEOUT;

    sdmmc::request req{};
    req.cmd.opcode = opcode;
    req.cmd.flags = sdmmc::RSP_R1 | sdmmc::CMD_TUNING;
    req.data = &d;

    // force PIO so nothing depends on the DMA path while sampling is off
    const dma_mode saved = dma_mode_;
    dma_mode_ = dma_mode::none;
    status_t err = request(req);
    dma_mode_ = saved;

    if (err == NO_ERROR && d.error != NO_ERROR) {
        err = d.error;
    }
    if (err == NO_ERROR && memcmp(tuning_buf_, pattern, len) != 0) {
        err = ERR_CRC_FAIL;
    }
    if (err != NO_ERROR) {
        reset_lines(true, true);
    }
    return err;
}

// The controller managed tuning procedure of the standard.
status_t sdhci_host::standard_tuning(uint8_t opcode) {
    if (version_ < VERSION_300) {
        return ERR_NOT_SUPPORTED;
    }
    const uint32_t len = (opcode == sdmmc::CMD21_SEND_TUNING_BLOCK_HS200 &&
                          ios_.width == SDMMC_BUS_WIDTH_8) ? 128 : 64;

    uint16_t hc2 = read16(HOST_CONTROL2);
    hc2 &= ~HC2_SAMPLING_CLOCK_SELECT;
    hc2 |= HC2_EXECUTE_TUNING;
    write16(HOST_CONTROL2, hc2);

    // only buffer read ready fires during tuning
    const uint32_t saved_mask = irq_mask_;
    set_irq_mask(INT_BUFFER_READ_READY | IRQ_ERROR_MASK);

    status_t result = ERR_IO;
    for (uint32_t i = 0; i < MAX_TUNING_LOOPS; i++) {
        {
            AutoSpinLock guard(&lock_);
            write32(INT_STATUS, irq_mask_);
            irq_pending_ = 0;
        }
        write16(BLOCK_SIZE, (7u << 12) | len);
        write16(BLOCK_COUNT, 1);
        write16(TRANSFER_MODE, XFER_READ);
        write32(ARGUMENT, 0);
        wmb();
        write16(COMMAND, cmd_index(opcode) | CMD_RESP_48 | CMD_CRC_CHECK | CMD_INDEX_CHECK |
                             CMD_DATA_PRESENT);

        uint32_t status;
        status_t err = wait_irq(INT_BUFFER_READ_READY, TUNING_BLOCK_TIMEOUT, &status);
        if (err != NO_ERROR || (status & INT_ERR_MASK)) {
            LTRACEF("%s: tuning block %u failed (err %d status %#x)\n", name(), i, err, status);
            result = err != NO_ERROR ? err : ERR_IO;
            break;
        }

        hc2 = read16(HOST_CONTROL2);
        if (!(hc2 & HC2_EXECUTE_TUNING)) {
            result = (hc2 & HC2_SAMPLING_CLOCK_SELECT) ? NO_ERROR : ERR_IO;
            break;
        }
    }

    if (result != NO_ERROR) {
        hc2 = read16(HOST_CONTROL2);
        hc2 &= ~(HC2_EXECUTE_TUNING | HC2_SAMPLING_CLOCK_SELECT);
        write16(HOST_CONTROL2, hc2);
        reset_lines(true, true);
    }
    set_irq_mask(saved_mask);
    if (is_dwc()) {
        // the DesignWare core leaves buffer read enable behind after tuning
        reset_lines(false, true);
    }
    return result;
}

status_t sdhci_host::execute_tuning(uint8_t opcode) {
    status_t err;
    if (cfg_.ops && cfg_.ops->execute_tuning) {
        err = cfg_.ops->execute_tuning(this, cfg_.cookie, opcode);
    } else {
        err = standard_tuning(opcode);
    }
    LTRACEF("%s: tuning with CMD%u -> %d\n", name(), opcode, err);
    return err;
}

status_t sdhci_host::init() {
    if (cfg_.ops && cfg_.ops->init) {
        status_t err = cfg_.ops->init(this, cfg_.cookie);
        if (err != NO_ERROR) {
            printf("sdhci: %s: platform init failed (%d)\n", name(), err);
            return err;
        }
    }

    version_ = read16(HOST_VERSION) & 0xff;
    if (version_ > VERSION_420) {
        printf("sdhci: %s: unknown host version %#x\n", name(), version_);
        return ERR_NOT_SUPPORTED;
    }
    if (is_dwc()) {
        vendor_area1_ = read16(DWC_VENDOR_AREA1_PTR) & 0xfff;
    }

    status_t err = reset(RESET_ALL);
    if (err != NO_ERROR) {
        return err;
    }

    caps0_ = read32(CAPABILITIES);
    caps1_ = version_ >= VERSION_300 ? read32(CAPABILITIES_1) : 0;

    if (cfg_.base_clock_hz) {
        base_clock_hz_ = cfg_.base_clock_hz;
    } else if (!(cfg_.quirks & SDHCI_QUIRK_CAP_CLOCK_BASE_BROKEN)) {
        const uint32_t mhz = (caps0_ >> CAP_BASE_CLOCK_SHIFT) &
                             (version_ >= VERSION_300 ? CAP_BASE_CLOCK_MASK_V3 : CAP_BASE_CLOCK_MASK_V2);
        base_clock_hz_ = mhz * 1000000;
    }
    if (base_clock_hz_ == 0 && !(cfg_.ops && cfg_.ops->set_base_clock)) {
        printf("sdhci: %s: no usable base clock\n", name());
        return ERR_NOT_SUPPORTED;
    }
    timeout_clock_hz_ = (caps0_ & CAP_TIMEOUT_CLOCK_MASK) *
                        ((caps0_ & CAP_TIMEOUT_CLOCK_MHZ) ? 1000000 : 1000);
    switch ((caps0_ >> CAP_MAX_BLOCK_SHIFT) & CAP_MAX_BLOCK_MASK) {
        case 0: max_block_size_ = 512; break;
        case 1: max_block_size_ = 1024; break;
        default: max_block_size_ = 2048; break;
    }

    // what the sdmmc core gets to know
    sdmmc::caps c{};
    c.flags = sdmmc::CAP_4BIT | sdmmc::CAP_WAIT_WHILE_BUSY;
    if ((caps0_ & CAP_8BIT) && !(cfg_.flags & SDHCI_FLAG_NO_8BIT)) {
        c.flags |= sdmmc::CAP_8BIT;
    }
    if (caps0_ & CAP_HIGH_SPEED) {
        c.flags |= sdmmc::CAP_SD_HS | sdmmc::CAP_MMC_HS;
    }
    if (version_ >= VERSION_300) {
        // qemu ignores the auto CMD23 bit, which would leave the card in an open ended transfer
        write16(TRANSFER_MODE, XFER_AUTO_CMD23);
        if (read16(TRANSFER_MODE) & XFER_AUTO_CMD23) {
            c.flags |= sdmmc::CAP_AUTO_CMD23;
        }
        write16(TRANSFER_MODE, 0);
        // 1.8V signalling comes with the UHS modes; CAP_1V8 is about the card's VDD
        const bool allow_1v8 = (caps1_ & (CAP1_SDR50 | CAP1_SDR104 | CAP1_DDR50)) &&
                               !(cfg_.flags & SDHCI_FLAG_NO_1V8);
        if (allow_1v8) {
            c.flags |= sdmmc::CAP_1V8_SIGNALING;
            if (caps1_ & CAP1_SDR50) c.flags |= sdmmc::CAP_SDR50;
            if (caps1_ & CAP1_SDR104) c.flags |= sdmmc::CAP_SDR104 | sdmmc::CAP_HS200;
            if (caps1_ & CAP1_DDR50) c.flags |= sdmmc::CAP_DDR50 | sdmmc::CAP_MMC_DDR52;
            if (caps1_ & CAP1_SDR50_NEEDS_TUNING) c.flags |= sdmmc::CAP_SDR50_NEEDS_TUNING;
            if (cfg_.flags & SDHCI_FLAG_HS400ES) c.flags |= sdmmc::CAP_HS400 | sdmmc::CAP_HS400ES;
        }
    }
    if (cfg_.flags & SDHCI_FLAG_FIXED_1V8) {
        c.flags |= sdmmc::CAP_FIXED_1V8 | sdmmc::CAP_1V8_SIGNALING;
    }
    if (cfg_.flags & SDHCI_FLAG_EMMC) {
        c.flags |= sdmmc::CAP_NONREMOVABLE | sdmmc::CAP_NO_SD | sdmmc::CAP_NO_SDIO;
    }
    if (cfg_.flags & SDHCI_FLAG_SD_ONLY) {
        c.flags |= sdmmc::CAP_NO_MMC | sdmmc::CAP_NO_SDIO;
    }
    if (cfg_.flags & SDHCI_FLAG_NO_POWER_CYCLE) {
        c.flags |= sdmmc::CAP_NO_POWER_CYCLE;
    }
    if (caps0_ & CAP_3V3) c.ocr_avail |= sdmmc::OCR_VDD_32_33 | sdmmc::OCR_VDD_33_34;
    if (caps0_ & CAP_3V0) c.ocr_avail |= sdmmc::OCR_VDD_29_30 | sdmmc::OCR_VDD_30_31;
    if (caps0_ & CAP_1V8) c.ocr_avail |= sdmmc::OCR_VDD_165_195;
    if (c.ocr_avail == 0) c.ocr_avail = sdmmc::OCR_VDD_32_33 | sdmmc::OCR_VDD_33_34;
    if (cfg_.ops && cfg_.ops->set_base_clock) {
        c.f_min_hz = 100000;
    } else {
        c.f_min_hz = base_clock_hz_ / (version_ >= VERSION_300 ? 2046 : 256);
    }
    c.f_max_hz = cfg_.max_clock_hz ? cfg_.max_clock_hz : base_clock_hz_;
    c.max_request_bytes = cfg_.max_request_bytes ? cfg_.max_request_bytes : DEFAULT_MAX_REQUEST;
    c.max_block_size = 512;
    noncoherent_ = cfg_.flags & SDHCI_FLAG_NONCOHERENT_DMA;
    dma_align_ = cfg_.dma_align ? cfg_.dma_align : 4;
    if (noncoherent_ && dma_align_ < CACHE_LINE) {
        dma_align_ = CACHE_LINE;
    }
    c.dma_align = dma_align_;
    set_caps(c);

    err = setup_dma();
    if (err != NO_ERROR) {
        printf("sdhci: %s: DMA setup failed (%d), using PIO\n", name(), err);
    }

    // interrupts
    write32(INT_STATUS, 0xffffffff);
    if (!(cfg_.flags & SDHCI_FLAG_POLL)) {
        static auto irq_wrapper = [](void *arg) -> handler_return {
            return static_cast<sdhci_host *>(arg)->irq_handler();
        };
        if (cfg_.flags & SDHCI_FLAG_IRQ_MSI) {
            register_int_handler_msi(cfg_.irq, irq_wrapper, this, true);
        } else {
            register_int_handler(cfg_.irq, irq_wrapper, this);
        }
    }
    set_irq_mask(IRQ_NORMAL_MASK | IRQ_ERROR_MASK);
    if (!(cfg_.flags & SDHCI_FLAG_POLL)) {
        unmask_interrupt(cfg_.irq);
    }

    dprintf(INFO, "sdhci: %s: version %u caps %#x/%#x base clock %u Hz, max %u Hz, %s\n", name(),
            version_, caps0_, caps1_, base_clock_hz_, c.f_max_hz,
            (cfg_.flags & SDHCI_FLAG_POLL) ? "polled" : "irq");

    return NO_ERROR;
}

void sdhci_host::quiesce() {
    set_irq_mask(0);
}

void sdhci_host::dump_regs() {
    printf("sdhci %s @ %#lx: version %u\n", name(), regs_, version_);
    printf("  PRESENT_STATE %#x HC1 %#x POWER %#x CLOCK %#x TIMEOUT %#x\n", read32(PRESENT_STATE),
           read8(HOST_CONTROL1), read8(POWER_CONTROL), read16(CLOCK_CONTROL), read8(TIMEOUT_CONTROL));
    printf("  INT_STATUS %#x ENABLE %#x SIGNAL %#x HC2 %#x AUTO_CMD_ERR %#x\n", read32(INT_STATUS),
           read32(INT_STATUS_ENABLE), read32(INT_SIGNAL_ENABLE), read16(HOST_CONTROL2),
           read16(AUTO_CMD_ERROR_STATUS));
    printf("  CAPS %#x/%#x MAX_CURRENT %#x ADMA_ERR %#x ADMA_ADDR %#x%08x\n", read32(CAPABILITIES),
           read32(CAPABILITIES_1), read32(MAX_CURRENT), read8(ADMA_ERROR_STATUS),
           read32(ADMA_ADDRESS + 4), read32(ADMA_ADDRESS));
    printf("  BLOCK_SIZE %#x BLOCK_COUNT %#x ARG %#x MODE %#x CMD %#x RESP %08x %08x %08x %08x\n",
           read16(BLOCK_SIZE), read16(BLOCK_COUNT), read32(ARGUMENT), read16(TRANSFER_MODE),
           read16(COMMAND), read32(RESPONSE), read32(RESPONSE + 4), read32(RESPONSE + 8),
           read32(RESPONSE + 12));
    if (is_dwc()) {
        printf("  vendor area %#x: EMMC_CTRL %#x AT_CTRL %#x AT_STAT %#x\n", vendor_area1_,
               read16(vendor_area1_ + DWC_EMMC_CTRL), read32(vendor_area1_ + DWC_AT_CTRL),
               read32(vendor_area1_ + DWC_AT_STAT));
        printf("  PHY_CNFG %#x CMDPAD %#x DATPAD %#x CLKPAD %#x STBPAD %#x RSTNPAD %#x\n",
               read32(DWC_PHY_CNFG), read16(DWC_PHY_CMDPAD_CNFG), read16(DWC_PHY_DATPAD_CNFG),
               read16(DWC_PHY_CLKPAD_CNFG), read16(DWC_PHY_STBPAD_CNFG), read16(DWC_PHY_RSTNPAD_CNFG));
        printf("  SDCLKDL_CNFG %#x SDCLKDL_DC %#x SMPLDL %#x ATDL %#x DLL_CTRL %#x DLL_STATUS %#x\n",
               read8(DWC_PHY_SDCLKDL_CNFG), read8(DWC_PHY_SDCLKDL_DC), read8(DWC_PHY_SMPLDL_CNFG),
               read8(DWC_PHY_ATDL_CNFG), read8(DWC_PHY_DLL_CTRL), read8(DWC_PHY_DLL_STATUS));
    }
}

// C interface

status_t sdhci_create(const struct sdhci_config *config, struct sdhci_host **out) {
    DEBUG_ASSERT(config && config->regs && config->name);
    sdhci_host *h = new (std::nothrow) sdhci_host(*config);
    if (!h) {
        return ERR_NO_MEMORY;
    }
    status_t err = h->init();
    if (err != NO_ERROR) {
        delete h;
        return err;
    }
    err = sdmmc::register_host(h);
    if (err != NO_ERROR && err != ERR_NOT_FOUND) {
        // not freed: the interrupt handler cannot be taken out again
        h->quiesce();
        return err;
    }
    {
        AutoLock guard(hosts_lock);
        hosts.push_back(h);
    }
    if (out) {
        *out = h;
    }
    return NO_ERROR;
}

uint8_t sdhci_read8(struct sdhci_host *h, uint32_t off) { return h->read8(off); }
uint16_t sdhci_read16(struct sdhci_host *h, uint32_t off) { return h->read16(off); }
uint32_t sdhci_read32(struct sdhci_host *h, uint32_t off) { return h->read32(off); }
void sdhci_write8(struct sdhci_host *h, uint32_t off, uint8_t val) { h->write8(off, val); }
void sdhci_write16(struct sdhci_host *h, uint32_t off, uint16_t val) { h->write16(off, val); }
void sdhci_write32(struct sdhci_host *h, uint32_t off, uint32_t val) { h->write32(off, val); }
status_t sdhci_send_tuning(struct sdhci_host *h, uint8_t opcode) { return h->send_tuning(opcode); }
void sdhci_reset_lines(struct sdhci_host *h, bool cmd, bool dat) { h->reset_lines(cmd, dat); }
uint8_t sdhci_version(struct sdhci_host *h) { return h->version(); }
bool sdhci_is_emmc(struct sdhci_host *h) { return h->is_emmc(); }
enum sdmmc_bus_width sdhci_bus_width(struct sdhci_host *h) { return h->bus_width(); }
void sdhci_dump_regs(struct sdhci_host *h) { h->dump_regs(); }
