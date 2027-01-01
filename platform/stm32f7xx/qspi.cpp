/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// Driver for the stm32f7 QUADSPI controller (RM0385 chapter 14) with a Micron N25Q flash on it.
//
// Block reads go by DMA into buffers that cover whole cache lines, and through the fifo by cpu
// otherwise. Writes always use the fifo: a page is 5us of bus time in front of half a
// millisecond of programming, and the source can be anywhere, including the ITCM alias of the
// internal flash that const data is linked at and that no DMA engine can reach.

#include <platform/qspi.h>

#include <arch/arm/cm.h>
#include <arch/interrupts.h>
#include <arch/ops.h>
#include <assert.h>
#include <kernel/event.h>
#include <kernel/mutex.h>
#include <lib/bio.h>
#include <lk/cpp.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/pow2.h>
#include <lk/trace.h>
#include <platform.h>
#include <platform/dma.h>
#include <platform/n25q512a.h>
#include <platform/n25qxxa.h>
#include <platform/stm32.h>
#include <platform/time.h>
#include <stdlib.h>
#include <string.h>

#define LOCAL_TRACE 0

namespace {

enum class lines : uint32_t { none = 0, one = 1, two = 2, four = 3 };

// One transaction on the bus. The instruction always goes out on one line.
struct command {
    uint8_t instruction;
    lines address_lines = lines::none;
    lines data_lines = lines::none;
    uint8_t dummy_cycles = 0;
    bool four_byte_address = false;
    uint32_t address = 0;
};

class controller {
  public:
    constexpr controller() = default;
    DISALLOW_COPY_ASSIGN_AND_MOVE(controller);

    void init(size_t flash_size);

    // All of these wait for the transaction to end, and expect one caller at a time.
    status_t execute(const command &cmd);
    status_t read(const command &cmd, void *buf, size_t len);
    status_t read_dma(const command &cmd, void *buf, size_t len);
    status_t write(const command &cmd, const void *buf, size_t len);

    // Have the controller read a status byte over and over until (status & mask) == match.
    status_t poll(const command &cmd, uint8_t mask, uint8_t match, lk_time_t timeout);

    // Make the flash appear at QSPI_BASE, read with cmd. Nothing else works until unmap().
    status_t map(const command &cmd);
    status_t unmap();

    bool qspi_irq();
    bool dma_irq();

    // longest read_dma(), from the 16 bit transfer count
    static constexpr size_t MAX_DMA = 128 * 1024;

  private:
    enum class mode : uint32_t { write = 0, read = 1, poll = 2, mapped = 3 };

    status_t start(const command &cmd, mode m, size_t len);
    status_t finish();
    status_t abort();
    status_t wait_for(uint32_t flags, bool set);

    event_t match_event_ = EVENT_INITIAL_VALUE(match_event_, false, EVENT_FLAG_AUTOUNSIGNAL);
    event_t dma_event_ = EVENT_INITIAL_VALUE(dma_event_, false, EVENT_FLAG_AUTOUNSIGNAL);
    volatile bool dma_error_ = false;
    size_t flash_size_ = 0;
};

// The one DMA stream and channel QUADSPI is wired to.
DMA_Stream_TypeDef *const dma_stream = DMA2_Stream7;
constexpr uint32_t DMA_CHANNEL = 3;
constexpr uint32_t DMA_ALL_FLAGS = DMA_HIFCR_CTCIF7 | DMA_HIFCR_CHTIF7 | DMA_HIFCR_CTEIF7 |
                                   DMA_HIFCR_CDMEIF7 | DMA_HIFCR_CFEIF7;

// The memory window of the controller is open to speculation, like all normal memory, and a read
// of it outside of memory mapped mode does not just fail: it starts a transfer of its own, with
// whatever command was last set up. All it takes is a mispredicted branch in front of a load. So
// the mpu keeps the cpu away from the 256MB of it, except for the flash itself while that is
// mapped. The last two regions, which take priority over the ones set up in init.c.
constexpr uint32_t MPU_REGION_BLOCK = 6;
constexpr uint32_t MPU_REGION_FLASH = 7;

constexpr uint32_t mpu_size(uint log2_size) { return (log2_size - 1) << MPU_RASR_SIZE_Pos; }

void set_mpu_region(uint32_t region, uint32_t attributes) {
    __DMB();
    const arch_interrupt_saved_state_t state = arch_interrupt_save();
    MPU->RNR = region;
    MPU->RBAR = QSPI_BASE;
    MPU->RASR = attributes;
    arch_interrupt_restore(state);
    __DSB();
    __ISB();
}

void block_window() {
    set_mpu_region(MPU_REGION_BLOCK, MPU_RASR_XN_Msk | mpu_size(28) | MPU_RASR_ENABLE_Msk);
    set_mpu_region(MPU_REGION_FLASH, 0);
}

// Read only, and write back like everything else (see platform/dma.h).
void open_window(size_t size) {
    set_mpu_region(MPU_REGION_FLASH, 6u << MPU_RASR_AP_Pos | 1u << MPU_RASR_TEX_Pos | MPU_RASR_C_Msk |
                                         MPU_RASR_B_Msk | mpu_size(log2_uint(size)) |
                                         MPU_RASR_ENABLE_Msk);
}

// for the parts of a transaction that only depend on the controller
constexpr lk_bigtime_t BUS_TIMEOUT_US = 10000;

void controller::init(size_t flash_size) {
    flash_size_ = flash_size;
    block_window();

    RCC->AHB3ENR |= RCC_AHB3ENR_QSPIEN;
    RCC->AHB1ENR |= RCC_AHB1ENR_DMA2EN;
    (void)RCC->AHB3ENR;
    RCC->AHB3RSTR |= RCC_AHB3RSTR_QSPIRST;
    RCC->AHB3RSTR &= ~RCC_AHB3RSTR_QSPIRST;

    // half of hclk, 108MHz, sampling half a clock late to allow for the delay on the board,
    // and chip select high for 2 clocks between commands
    QUADSPI->DCR = (log2_uint(flash_size) - 1) << QUADSPI_DCR_FSIZE_Pos | QUADSPI_DCR_CSHT_0;
    QUADSPI->CR = 1u << QUADSPI_CR_PRESCALER_Pos | (sizeof(uint32_t) - 1) << QUADSPI_CR_FTHRES_Pos |
                  QUADSPI_CR_SSHIFT | QUADSPI_CR_APMS | QUADSPI_CR_EN;

    NVIC_EnableIRQ(QUADSPI_IRQn);
    NVIC_EnableIRQ(DMA2_Stream7_IRQn);
}

// Spin until done() or the timeout. It gets another look after the time is up, since a thread
// that was preempted in between may find both to be true.
template <typename Done>
status_t spin_until(Done done) {
    // the usual case for the fifo loops, and much cheaper than the clock
    if (done()) {
        return NO_ERROR;
    }
    const lk_bigtime_t start = current_time_hires();
    while (current_time_hires() - start <= BUS_TIMEOUT_US) {
        if (done()) {
            return NO_ERROR;
        }
    }
    return done() ? NO_ERROR : ERR_TIMED_OUT;
}

status_t controller::wait_for(uint32_t flags, bool set) {
    const status_t err = spin_until([=] { return ((QUADSPI->SR & flags) != 0) == set; });
    if (err < 0) {
        dprintf(INFO, "qspi: timed out, SR %#x CCR %#x\n", QUADSPI->SR, QUADSPI->CCR);
    }
    return err;
}

status_t controller::abort() {
    QUADSPI->CR |= QUADSPI_CR_ABORT;
    status_t err = spin_until([] { return (QUADSPI->CR & QUADSPI_CR_ABORT) == 0; });
    if (err == NO_ERROR) {
        err = wait_for(QUADSPI_SR_BUSY, false);
    }
    QUADSPI->FCR = QUADSPI_FCR_CTCF | QUADSPI_FCR_CTEF | QUADSPI_FCR_CSMF;
    return err;
}

// The transaction starts with the write of the address, of the instruction if there is no
// address, or of the first data for a write without one.
status_t controller::start(const command &cmd, mode m, size_t len) {
    const status_t err = wait_for(QUADSPI_SR_BUSY, false);
    if (err < 0) {
        return err;
    }

    QUADSPI->FCR = QUADSPI_FCR_CTCF | QUADSPI_FCR_CTEF | QUADSPI_FCR_CSMF;
    if (len > 0) {
        QUADSPI->DLR = len - 1;
    }
    QUADSPI->CCR = static_cast<uint32_t>(m) << QUADSPI_CCR_FMODE_Pos |
                   static_cast<uint32_t>(cmd.data_lines) << QUADSPI_CCR_DMODE_Pos |
                   static_cast<uint32_t>(cmd.dummy_cycles) << QUADSPI_CCR_DCYC_Pos |
                   (cmd.four_byte_address ? 3u : 2u) << QUADSPI_CCR_ADSIZE_Pos |
                   static_cast<uint32_t>(cmd.address_lines) << QUADSPI_CCR_ADMODE_Pos |
                   static_cast<uint32_t>(lines::one) << QUADSPI_CCR_IMODE_Pos | cmd.instruction;
    if (cmd.address_lines != lines::none && m != mode::mapped) {
        QUADSPI->AR = cmd.address;
    }
    return NO_ERROR;
}

// Wait for the last bit to be on the bus, and clean up whatever state an error left.
status_t controller::finish() {
    const bool reading = (QUADSPI->CCR & QUADSPI_CCR_FMODE) == QUADSPI_CCR_FMODE_0;
    status_t err = wait_for(QUADSPI_SR_TCF | QUADSPI_SR_TEF, true);
    if (err == NO_ERROR && (QUADSPI->SR & QUADSPI_SR_TEF)) {
        err = ERR_IO;
    }
    // anything left behind by a read means that the data is not what it should be
    if (err == NO_ERROR && (QUADSPI->SR & QUADSPI_SR_FLEVEL) && reading) {
        err = ERR_IO;
    }
    if (err < 0) {
        dprintf(INFO, "qspi: transfer error %d, SR %#x CCR %#x\n", err, QUADSPI->SR, QUADSPI->CCR);
        abort();
        return err;
    }
    QUADSPI->FCR = QUADSPI_FCR_CTCF;
    return NO_ERROR;
}

status_t controller::execute(const command &cmd) {
    DEBUG_ASSERT(cmd.data_lines == lines::none);

    const status_t err = start(cmd, mode::write, 0);
    return err < 0 ? err : finish();
}

status_t controller::read(const command &cmd, void *_buf, size_t len) {
    uint8_t *buf = static_cast<uint8_t *>(_buf);

    status_t err = start(cmd, mode::read, len);
    while (err == NO_ERROR && len > 0) {
        // the threshold flag stands for a whole word, and for anything at all at the end
        err = wait_for(QUADSPI_SR_FTF | QUADSPI_SR_TCF | QUADSPI_SR_TEF, true);
        if (err < 0 || (QUADSPI->SR & QUADSPI_SR_TEF)) {
            abort();
            return err < 0 ? err : ERR_IO;
        }
        if (len >= sizeof(uint32_t)) {
            const uint32_t word = QUADSPI->DR;
            memcpy(buf, &word, sizeof(word));
            buf += sizeof(word);
            len -= sizeof(word);
        } else {
            *buf++ = *reinterpret_cast<volatile uint8_t *>(&QUADSPI->DR);
            len--;
        }
    }
    return err < 0 ? err : finish();
}

status_t controller::write(const command &cmd, const void *_buf, size_t len) {
    const uint8_t *buf = static_cast<const uint8_t *>(_buf);

    status_t err = start(cmd, mode::write, len);
    while (err == NO_ERROR && len > 0) {
        // set while there is room for a word
        err = wait_for(QUADSPI_SR_FTF | QUADSPI_SR_TEF, true);
        if (err < 0 || (QUADSPI->SR & QUADSPI_SR_TEF)) {
            abort();
            return err < 0 ? err : ERR_IO;
        }
        if (len >= sizeof(uint32_t)) {
            uint32_t word;
            memcpy(&word, buf, sizeof(word));
            QUADSPI->DR = word;
            buf += sizeof(word);
            len -= sizeof(word);
        } else {
            *reinterpret_cast<volatile uint8_t *>(&QUADSPI->DR) = *buf++;
            len--;
        }
    }
    return err < 0 ? err : finish();
}

status_t controller::read_dma(const command &cmd, void *buf, size_t len) {
    DEBUG_ASSERT(len > 0 && len <= MAX_DMA);

    stm32_dma_prepare_rx(buf, len);

    dma_stream->CR = 0;
    while (dma_stream->CR & DMA_SxCR_EN)
        ;
    DMA2->HIFCR = DMA_ALL_FLAGS;
    dma_error_ = false;
    event_unsignal(&dma_event_);

    // single words out of the controller, bursts of four into memory
    dma_stream->PAR = reinterpret_cast<uintptr_t>(&QUADSPI->DR);
    dma_stream->M0AR = reinterpret_cast<uintptr_t>(buf);
    dma_stream->NDTR = len / sizeof(uint32_t);
    dma_stream->FCR = DMA_SxFCR_DMDIS | DMA_SxFCR_FTH;
    dma_stream->CR = DMA_CHANNEL << DMA_SxCR_CHSEL_Pos | DMA_SxCR_MBURST_0 | DMA_SxCR_PL_1 |
                     DMA_SxCR_MSIZE_1 | DMA_SxCR_PSIZE_1 | DMA_SxCR_MINC | DMA_SxCR_TCIE |
                     DMA_SxCR_TEIE;
    dma_stream->CR |= DMA_SxCR_EN;

    status_t err = start(cmd, mode::read, len);
    if (err == NO_ERROR) {
        // Only now that the controller is in read mode. In the modes that write and poll, the
        // fifo having room is a request too, and the stream would answer it by reading a word
        // that is not there, which puts all of the data off by that much.
        QUADSPI->CR |= QUADSPI_CR_DMAEN;

        // even at a tenth of the speed this is 5 bytes per microsecond
        err = event_wait_timeout(&dma_event_, 10 + len / 5000);
        if (err == NO_ERROR && dma_error_) {
            err = ERR_IO;
        }
    }
    if (err == NO_ERROR) {
        err = finish();
    } else {
        dprintf(INFO, "qspi: dma error %d, SR %#x\n", err, QUADSPI->SR);
        abort();
    }

    QUADSPI->CR &= ~QUADSPI_CR_DMAEN;
    dma_stream->CR &= ~DMA_SxCR_EN;
    while (dma_stream->CR & DMA_SxCR_EN)
        ;
    stm32_dma_finish_rx(buf, len);

    return err;
}

status_t controller::poll(const command &cmd, uint8_t mask, uint8_t match, lk_time_t timeout) {
    status_t err = wait_for(QUADSPI_SR_BUSY, false);
    if (err < 0) {
        return err;
    }

    event_unsignal(&match_event_);
    QUADSPI->PSMKR = mask;
    QUADSPI->PSMAR = match;
    QUADSPI->PIR = 0x10;
    QUADSPI->FCR = QUADSPI_FCR_CSMF;
    QUADSPI->CR |= QUADSPI_CR_SMIE;

    err = start(cmd, mode::poll, 1);
    if (err == NO_ERROR) {
        err = event_wait_timeout(&match_event_, timeout);
    }
    QUADSPI->CR &= ~QUADSPI_CR_SMIE;
    if (err < 0) {
        abort();
    }
    return err;
}

status_t controller::map(const command &cmd) {
    // The first mapped read returns garbage if the low address bits are left set from before
    // (ES0290 2.4.3). The command before this one must not have had an address, or writing the
    // register would run it again.
    DEBUG_ASSERT((QUADSPI->CCR & QUADSPI_CCR_ADMODE) == 0);
    status_t err = wait_for(QUADSPI_SR_BUSY, false);
    if (err < 0) {
        return err;
    }
    QUADSPI->AR = 0;
    err = abort();
    if (err < 0) {
        return err;
    }

    err = start(cmd, mode::mapped, 0);
    if (err < 0) {
        return err;
    }
    open_window(flash_size_);
    // there may be lines left in the cache from the last time, older than what is in the flash
    arch_invalidate_cache_range(QSPI_BASE, flash_size_);
    return NO_ERROR;
}

status_t controller::unmap() {
    block_window();
    return abort();
}

bool controller::qspi_irq() {
    if (QUADSPI->SR & QUADSPI_SR_SMF) {
        QUADSPI->FCR = QUADSPI_FCR_CSMF;
        event_signal(&match_event_, false);
        return true;
    }
    return false;
}

bool controller::dma_irq() {
    const uint32_t status = DMA2->HISR;
    DMA2->HIFCR = DMA_ALL_FLAGS;
    if (status & DMA_HISR_TEIF7) {
        dma_error_ = true;
    }
    if (status & (DMA_HISR_TCIF7 | DMA_HISR_TEIF7)) {
        event_signal(&dma_event_, false);
        return true;
    }
    return false;
}

class flash {
  public:
    constexpr flash() = default;
    DISALLOW_COPY_ASSIGN_AND_MOVE(flash);

    status_t init(size_t size);

    controller &ctrl() { return ctrl_; }

  private:
    static constexpr size_t PAGE = N25QXXA_PAGE_SIZE;
    static constexpr size_t SUBSECTOR = N25QXXA_SUBSECTOR_SIZE;
    static constexpr size_t SECTOR = N25QXXA_SECTOR_SIZE;

    // the longest the data sheets allow, with something to spare
    static constexpr lk_time_t READY_TIMEOUT_MS = 100;
    static constexpr lk_time_t SUBSECTOR_TIMEOUT_MS = 2 * N25QXXA_SUBSECTOR_ERASE_MAX_TIME;
    static constexpr lk_time_t SECTOR_TIMEOUT_MS = 2 * N25QXXA_SECTOR_ERASE_MAX_TIME;
    static constexpr lk_time_t BULK_TIMEOUT_MS = N25Q512A_BULK_ERASE_MAX_TIME;

    // Addresses past 16MB need four bytes, and instructions of their own to go with them.
    static constexpr bool is_far(uint32_t last_address) { return last_address >= (1u << 24); }

    command read_command(uint32_t address, size_t len) const {
        const bool far = is_far(address + len - 1);
        return {static_cast<uint8_t>(far ? QUAD_OUT_FAST_READ_4_BYTE_ADDR_CMD : QUAD_OUT_FAST_READ_CMD),
                lines::one, lines::four, N25QXXA_DUMMY_CYCLES_READ_QUAD, far, address};
    }

    status_t identify();
    status_t set_dummy_cycles();
    status_t write_enable();
    status_t wait_ready(lk_time_t timeout);
    status_t check_result();
    status_t program_page(uint32_t address, const uint8_t *data);
    status_t erase_unit(uint32_t address, size_t unit);

    ssize_t read_block(void *buf, bnum_t block, uint count);
    ssize_t write_block(const void *buf, bnum_t block, uint count);
    ssize_t erase(off_t offset, size_t len);
    status_t set_mapped(bool mapped);
    int ioctl(int request, void *argp);

    static flash &from(bdev_t *dev) { return *containerof(dev, flash, dev_); }

    // first, and the class has no base or virtuals, for containerof
    bdev_t dev_ = {};
    bio_erase_geometry_info_t geometry_ = {};
    size_t size_ = 0;
    bool mapped_ = false;
    mutex_t lock_ = MUTEX_INITIAL_VALUE(lock_);
    controller ctrl_;
};

flash qspi_flash;

struct auto_lock {
    explicit auto_lock(mutex_t &m) : mutex(m) { mutex_acquire(&mutex); }
    ~auto_lock() { mutex_release(&mutex); }
    DISALLOW_COPY_ASSIGN_AND_MOVE(auto_lock);
    mutex_t &mutex;
};

status_t flash::wait_ready(lk_time_t timeout) {
    return ctrl_.poll({READ_STATUS_REG_CMD, lines::none, lines::one}, N25QXXA_SR_WIP, 0, timeout);
}

status_t flash::write_enable() {
    const status_t err = ctrl_.execute({WRITE_ENABLE_CMD});
    if (err < 0) {
        return err;
    }
    return ctrl_.poll({READ_STATUS_REG_CMD, lines::none, lines::one}, N25QXXA_SR_WREN,
                      N25QXXA_SR_WREN, READY_TIMEOUT_MS);
}

// An erase or program that failed, or hit a protected sector, ends like one that worked. Only
// the flag status register tells.
status_t flash::check_result() {
    uint8_t status;
    status_t err = ctrl_.read({READ_FLAG_STATUS_REG_CMD, lines::none, lines::one}, &status, 1);
    if (err < 0) {
        return err;
    }
    if (status & (N25QXXA_FSR_PRERR | N25QXXA_FSR_VPPERR | N25QXXA_FSR_PGERR | N25QXXA_FSR_ERERR)) {
        dprintf(INFO, "qspi: erase or program failed, flag status %#x\n", status);
        err = ctrl_.execute({CLEAR_FLAG_STATUS_REG_CMD});
        return err < 0 ? err : ERR_IO;
    }
    return NO_ERROR;
}

status_t flash::identify() {
    uint8_t id[3];
    const status_t err = ctrl_.read({READ_ID_CMD2, lines::none, lines::one}, id, sizeof(id));
    if (err < 0) {
        return err;
    }
    if (id[0] != 0x20) { // Micron
        dprintf(INFO, "qspi: no known flash, id %02x %02x %02x\n", id[0], id[1], id[2]);
        return ERR_NOT_FOUND;
    }
    return NO_ERROR;
}

// The chip has to be told how many cycles to wait before it answers a read at this speed.
status_t flash::set_dummy_cycles() {
    uint8_t config;
    status_t err = ctrl_.read({READ_VOL_CFG_REG_CMD, lines::none, lines::one}, &config, 1);
    if (err < 0) {
        return err;
    }
    config = static_cast<uint8_t>((config & ~N25QXXA_VCR_NB_DUMMY) |
                                  (N25QXXA_DUMMY_CYCLES_READ_QUAD << 4));
    err = write_enable();
    if (err < 0) {
        return err;
    }
    err = ctrl_.write({WRITE_VOL_CFG_REG_CMD, lines::none, lines::one}, &config, 1);
    if (err < 0) {
        return err;
    }
    return wait_ready(READY_TIMEOUT_MS);
}

status_t flash::program_page(uint32_t address, const uint8_t *data) {
    status_t err = write_enable();
    if (err < 0) {
        return err;
    }
    const bool far = is_far(address);
    err = ctrl_.write({static_cast<uint8_t>(far ? QUAD_IN_FAST_PROG_4_BYTE_ADDR_CMD
                                                : QUAD_IN_FAST_PROG_CMD),
                       lines::one, lines::four, 0, far, address},
                      data, PAGE);
    if (err < 0) {
        return err;
    }
    err = wait_ready(READY_TIMEOUT_MS);
    return err < 0 ? err : check_result();
}

// Erase one naturally aligned unit: a subsector, a sector, or the whole chip.
status_t flash::erase_unit(uint32_t address, size_t unit) {
    DEBUG_ASSERT(address % unit == 0);

    status_t err = write_enable();
    if (err < 0) {
        return err;
    }

    const bool far = is_far(address);
    lk_time_t timeout;
    if (unit == size_) {
        err = ctrl_.execute({BULK_ERASE_CMD});
        timeout = BULK_TIMEOUT_MS;
    } else if (unit == SECTOR) {
        err = ctrl_.execute({static_cast<uint8_t>(far ? SECTOR_ERASE_4_BYTE_ADDR_CMD : SECTOR_ERASE_CMD),
                             lines::one, lines::none, 0, far, address});
        timeout = SECTOR_TIMEOUT_MS;
    } else {
        err = ctrl_.execute({static_cast<uint8_t>(far ? SUBSECTOR_ERASE_4_BYTE_ADDR_CMD
                                                      : SUBSECTOR_ERASE_CMD),
                             lines::one, lines::none, 0, far, address});
        timeout = SUBSECTOR_TIMEOUT_MS;
    }
    if (err < 0) {
        return err;
    }
    err = wait_ready(timeout);
    return err < 0 ? err : check_result();
}

ssize_t flash::read_block(void *_buf, bnum_t block, uint count) {
    uint8_t *buf = static_cast<uint8_t *>(_buf);

    count = bio_trim_block_range(&dev_, block, count);
    uint32_t address = block * PAGE;
    const size_t len = count * PAGE;

    auto_lock guard(lock_);

    if (mapped_) {
        memcpy(buf, reinterpret_cast<const void *>(QSPI_BASE + address), len);
        return len;
    }

    const bool use_dma = IS_ALIGNED(reinterpret_cast<uintptr_t>(buf), CACHE_LINE);
    for (size_t left = len; left > 0;) {
        const size_t chunk = MIN(left, controller::MAX_DMA);
        const command cmd = read_command(address, chunk);
        const status_t err = use_dma ? ctrl_.read_dma(cmd, buf, chunk) : ctrl_.read(cmd, buf, chunk);
        if (err < 0) {
            return err;
        }
        buf += chunk;
        address += chunk;
        left -= chunk;
    }
    return len;
}

ssize_t flash::write_block(const void *_buf, bnum_t block, uint count) {
    const uint8_t *buf = static_cast<const uint8_t *>(_buf);

    count = bio_trim_block_range(&dev_, block, count);

    auto_lock guard(lock_);

    if (mapped_) {
        return ERR_BUSY;
    }
    for (uint i = 0; i < count; i++) {
        const status_t err = program_page((block + i) * PAGE, buf + i * PAGE);
        if (err < 0) {
            return err;
        }
    }
    return count * PAGE;
}

// Erases every subsector that the range touches, and returns how much that was.
ssize_t flash::erase(off_t offset, size_t len) {
    len = bio_trim_range(&dev_, offset, len);
    if (len == 0) {
        return 0;
    }
    const uint32_t first = ROUNDDOWN(static_cast<uint32_t>(offset), SUBSECTOR);
    len = ROUNDUP(static_cast<uint32_t>(offset) + len, SUBSECTOR) - first;

    auto_lock guard(lock_);

    if (mapped_) {
        return ERR_BUSY;
    }
    for (size_t done = 0; done < len;) {
        // the largest unit that starts here and does not reach past the end
        const uint32_t address = first + done;
        size_t unit = SUBSECTOR;
        if (len == size_) {
            unit = size_;
        } else if (IS_ALIGNED(address, SECTOR) && len - done >= SECTOR) {
            unit = SECTOR;
        }
        const status_t err = erase_unit(address, unit);
        if (err < 0) {
            return err;
        }
        done += unit;
    }
    return len;
}

status_t flash::set_mapped(bool mapped) {
    auto_lock guard(lock_);

    if (mapped == mapped_) {
        return NO_ERROR;
    }

    status_t err;
    if (mapped) {
        // a command without an address, which map() needs to come after
        err = wait_ready(READY_TIMEOUT_MS);
        if (err == NO_ERROR) {
            err = ctrl_.map(read_command(0, size_));
        }
    } else {
        // the window is closed from here on, whatever becomes of the rest
        mapped_ = false;
        return ctrl_.unmap();
    }
    if (err == NO_ERROR) {
        mapped_ = true;
    }
    return err;
}

int flash::ioctl(int request, void *argp) {
    status_t err = NO_ERROR;

    switch (request) {
        case BIO_IOCTL_GET_MEM_MAP:
            err = set_mapped(true);
            if (err < 0) {
                return err;
            }
            [[fallthrough]];
        case BIO_IOCTL_GET_MAP_ADDR:
            if (argp) {
                *static_cast<void **>(argp) = reinterpret_cast<void *>(QSPI_BASE);
            }
            return NO_ERROR;
        case BIO_IOCTL_PUT_MEM_MAP:
            return set_mapped(false);
        case BIO_IOCTL_IS_MAPPED: {
            auto_lock guard(lock_);
            if (argp) {
                *static_cast<bool *>(argp) = mapped_;
            }
            return NO_ERROR;
        }
        default:
            return ERR_NOT_SUPPORTED;
    }
}

status_t flash::init(size_t size) {
    DEBUG_ASSERT(ispow2(size));
    size_ = size;

    target_qspi_gpio_init();
    ctrl_.init(size);

    // the chip may be in the middle of anything, if only the cpu was reset
    status_t err = ctrl_.execute({RESET_ENABLE_CMD});
    if (err == NO_ERROR) err = ctrl_.execute({RESET_MEMORY_CMD});
    if (err == NO_ERROR) err = wait_ready(SECTOR_TIMEOUT_MS);
    if (err == NO_ERROR) err = identify();
    if (err == NO_ERROR) err = set_dummy_cycles();
    if (err < 0) {
        dprintf(INFO, "qspi: failed to initialize the flash, error %d\n", err);
        return err;
    }

    geometry_.start = 0;
    geometry_.size = size;
    geometry_.erase_size = SUBSECTOR;
    geometry_.erase_shift = log2_uint(SUBSECTOR);

    bio_initialize_bdev(&dev_, "qspi-flash", PAGE, size / PAGE, 1, &geometry_, BIO_FLAGS_NONE);
    dev_.erase_byte = 0xff;
    dev_.read_block = [](bdev_t *dev, void *buf, bnum_t block, uint count) {
        return from(dev).read_block(buf, block, count);
    };
    dev_.write_block = [](bdev_t *dev, const void *buf, bnum_t block, uint count) {
        return from(dev).write_block(buf, block, count);
    };
    dev_.erase = [](bdev_t *dev, off_t offset, size_t len) { return from(dev).erase(offset, len); };
    dev_.ioctl = [](bdev_t *dev, int request, void *argp) { return from(dev).ioctl(request, argp); };
    bio_register_device(&dev_);

    return NO_ERROR;
}

} // namespace

void stm32_QUADSPI_IRQ(void) {
    arm_cm_irq_entry();
    const bool resched = qspi_flash.ctrl().qspi_irq();
    arm_cm_irq_exit(resched);
}

void stm32_DMA2_Stream7_IRQ(void) {
    arm_cm_irq_entry();
    const bool resched = qspi_flash.ctrl().dma_irq();
    arm_cm_irq_exit(resched);
}

status_t qspi_flash_init(size_t flash_size) { return qspi_flash.init(flash_size); }
