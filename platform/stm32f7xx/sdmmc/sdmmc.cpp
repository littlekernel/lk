/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// Host driver for the stm32f7 SDMMC controller (RM0385 chapter 35), which is not an SDHCI one.
//
// It does SD cards at 3.3V, up to high speed on 4 lines, from a 48MHz clock. A command is a
// few microseconds and is polled for. Data goes by DMA if the buffer is made of whole cache lines
// that the DMA controller can get to, and through the fifo by cpu if not. The latter can take
// its time, since the controller stops the clock to the card instead of overrunning the fifo.

#include <platform/sdmmc.h>

#include <arch/arm/cm.h>
#include <arch/ops.h>
#include <assert.h>
#include <dev/gpio.h>
#include <dev/sdmmc/host.h>
#include <kernel/event.h>
#include <kernel/thread.h>
#include <lk/cpp.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/pow2.h>
#include <lk/trace.h>
#include <platform/dma.h>
#include <platform/stm32.h>
#include <platform/time.h>
#include <string.h>

#include <algorithm>
#include <new>

#define LOCAL_TRACE 0

namespace {

// From the 48MHz output of the main PLL, the reset state of the mux
constexpr uint32_t SDMMCCLK_HZ = 48000000;
constexpr uint32_t MAX_DIVIDER = 256;

// The peripheral paces the DMA stream, which then counts 65535 words at most.
constexpr uint32_t MAX_REQUEST = 128 * 1024;

// The longest a card may take to start sending a block, and to get done with one it was sent. The
// latter is far more than the spec allows, but worn cards need it.
constexpr lk_time_t READ_TIMEOUT_MS = 1000;
constexpr lk_time_t WRITE_TIMEOUT_MS = 10000;
// For the software to notice that the controller is stuck, on top of the above
constexpr lk_time_t DATA_TIMEOUT_SLACK_MS = 500;
// The slowest command is 400 clocks at 187kHz
constexpr lk_bigtime_t CMD_TIMEOUT_US = 10000;
// How long to poll for something before sleeping on the interrupt
constexpr lk_bigtime_t SPIN_US = 20;

constexpr uint32_t STA_CMD_DONE =
    SDMMC_STA_CMDREND | SDMMC_STA_CMDSENT | SDMMC_STA_CCRCFAIL | SDMMC_STA_CTIMEOUT;
constexpr uint32_t STA_DATA_ERRORS =
    SDMMC_STA_DCRCFAIL | SDMMC_STA_DTIMEOUT | SDMMC_STA_TXUNDERR | SDMMC_STA_RXOVERR;
constexpr uint32_t STA_DATA_FLAGS = STA_DATA_ERRORS | SDMMC_STA_DATAEND | SDMMC_STA_DBCKEND;

// what there is room for, or data, at the half full and half empty flags, in words
constexpr uint FIFO_BURST = 8;

// One of the two DMA streams that SDMMC1 is wired to
DMA_Stream_TypeDef *const dma_stream = DMA2_Stream3;
constexpr uint32_t DMA_CHANNEL = 4;
constexpr uint32_t DMA_ALL_FLAGS = DMA_LIFCR_CTCIF3 | DMA_LIFCR_CHTIF3 | DMA_LIFCR_CTEIF3 |
                                   DMA_LIFCR_CDMEIF3 | DMA_LIFCR_CFEIF3;

// Check the condition once more when the time is up, in case all of it went to other threads.
template <typename F>
bool spin_until(F &&condition, lk_bigtime_t timeout_us) {
    // the usual case when moving data, and much cheaper than the clock
    if (likely(condition())) return true;

    const lk_bigtime_t start = current_time_hires();
    for (;;) {
        const bool expired = current_time_hires() - start > timeout_us;
        if (condition()) return true;
        if (expired) return false;
    }
}

// A flag is still up in the first read of the status after the write that clears it, so wait for
// it to go, or the next command is over before it started. They have the same bits in both.
void clear_flags(uint32_t flags) {
    SDMMC1->ICR = flags;
    while (SDMMC1->STA & flags)
        ;
}

lk_time_t data_timeout(const sdmmc::transfer &data) {
    if (data.timeout_ms) return data.timeout_ms;
    return data.write ? WRITE_TIMEOUT_MS : READ_TIMEOUT_MS;
}

constexpr sdmmc::caps host_caps = {
    .flags = sdmmc::CAP_4BIT | sdmmc::CAP_SD_HS | sdmmc::CAP_NO_MMC | sdmmc::CAP_NO_SDIO |
             sdmmc::CAP_WAIT_WHILE_BUSY | sdmmc::CAP_NEEDS_POLL,
    .f_min_hz = SDMMCCLK_HZ / MAX_DIVIDER,
    .f_max_hz = SDMMCCLK_HZ,
    .ocr_avail = 0x00300000, // 3.2V to 3.4V
    .max_request_bytes = MAX_REQUEST,
    .max_block_size = 512,
    .dma_align = CACHE_LINE,
};

class stm32_host final : public sdmmc::host {
  public:
    explicit stm32_host(int detect_gpio) : host(host_caps, "sd0"), detect_gpio_(detect_gpio) {}

    void init();
    bool irq();

    status_t request(sdmmc::request &req) override;
    status_t set_ios(const sdmmc::ios &ios) override;
    status_t execute_tuning(uint8_t opcode) override { return ERR_NOT_SUPPORTED; }
    bool card_busy() override;
    bool card_present() override { return detect_gpio_ < 0 || gpio_get(detect_gpio_) == 0; }

  private:
    status_t send_command(sdmmc::command &cmd);
    void start_data(const sdmmc::transfer &data);
    status_t finish_data(sdmmc::transfer &data);
    status_t move_by_cpu(sdmmc::transfer &data, lk_time_t timeout);
    void stop_data();
    void start_dma(const sdmmc::transfer &data);
    void stop_dma();
    uint32_t wait_for(uint32_t flags, lk_time_t timeout);

    const int detect_gpio_;
    uint32_t clock_hz_ = 0;
    bool using_dma_ = false;
    event_t event_ = EVENT_INITIAL_VALUE(event_, false, EVENT_FLAG_AUTOUNSIGNAL);
};

stm32_host *the_host;

void stm32_host::init() {
    target_sdmmc_gpio_init();
    if (detect_gpio_ >= 0) {
        gpio_config(detect_gpio_, GPIO_INPUT | GPIO_PULLUP);
    }

    RCC->DCKCFGR2 &= ~(RCC_DCKCFGR2_SDMMC1SEL | RCC_DCKCFGR2_CK48MSEL);
    RCC->APB2ENR |= RCC_APB2ENR_SDMMC1EN;
    RCC->AHB1ENR |= RCC_AHB1ENR_DMA2EN;
    (void)RCC->APB2ENR;
    RCC->APB2RSTR |= RCC_APB2RSTR_SDMMC1RST;
    RCC->APB2RSTR &= ~RCC_APB2RSTR_SDMMC1RST;

    SDMMC1->MASK = 0;
    NVIC_EnableIRQ(SDMMC1_IRQn);
}

status_t stm32_host::set_ios(const sdmmc::ios &ios) {
    if (ios.vsig != SDMMC_SIGNAL_3V3 || ios.width == SDMMC_BUS_WIDTH_8) return ERR_NOT_SUPPORTED;

    // SDMMCCLK undivided, or divided by an even number
    uint32_t clkcr = SDMMC_CLKCR_HWFC_EN;
    uint32_t hz = 0;
    if (ios.clock_hz >= SDMMCCLK_HZ) {
        clkcr |= SDMMC_CLKCR_CLKEN | SDMMC_CLKCR_BYPASS;
        hz = SDMMCCLK_HZ;
    } else if (ios.clock_hz > 0) {
        const uint32_t divider = ROUNDUP((SDMMCCLK_HZ + ios.clock_hz - 1) / ios.clock_hz, 2);
        if (divider > MAX_DIVIDER) return ERR_INVALID_ARGS;
        clkcr |= SDMMC_CLKCR_CLKEN | (divider - 2) << SDMMC_CLKCR_CLKDIV_Pos;
        hz = SDMMCCLK_HZ / divider;
    }
    if (ios.width == SDMMC_BUS_WIDTH_4) clkcr |= SDMMC_CLKCR_WIDBUS_0;
    LTRACEF("clock %u -> %u, CLKCR %#x, power %d\n", ios.clock_hz, hz, clkcr, ios.power_on);

    // The supply of the slot is not under control of this, only the lines are.
    SDMMC1->POWER = ios.power_on ? SDMMC_POWER_PWRCTRL : 0;
    SDMMC1->CLKCR = clkcr;
    clock_hz_ = hz;
    // writes to either register need a few clocks in between
    thread_sleep(1);
    return NO_ERROR;
}

// D0 is readable as a pin while the controller is using it. There is no other way to see it.
bool stm32_host::card_busy() { return (GPIOC->IDR & GPIO_IDR_ID8) == 0; }

// -------- commands --------

status_t stm32_host::send_command(sdmmc::command &cmd) {
    uint32_t reg = cmd.opcode | SDMMC_CMD_CPSMEN;
    if (cmd.flags & sdmmc::RSP_136) {
        reg |= SDMMC_CMD_WAITRESP_0 | SDMMC_CMD_WAITRESP_1;
    } else if (cmd.flags & sdmmc::RSP_PRESENT) {
        reg |= SDMMC_CMD_WAITRESP_0;
    }

    clear_flags(STA_CMD_DONE);
    SDMMC1->ARG = cmd.arg;
    SDMMC1->CMD = reg;

    uint32_t status;
    if (!spin_until([&] { return (status = SDMMC1->STA) & STA_CMD_DONE; }, CMD_TIMEOUT_US)) {
        dprintf(INFO, "stm32 sdmmc: CMD%u does not finish, STA %#x\n", cmd.opcode, status);
        SDMMC1->CMD = 0;
        return ERR_IO;
    }

    if (status & SDMMC_STA_CTIMEOUT) return ERR_TIMED_OUT;
    // also set for the responses that have no CRC
    if ((status & SDMMC_STA_CCRCFAIL) && (cmd.flags & sdmmc::RSP_CRC)) return ERR_CRC_FAIL;
    if ((cmd.flags & sdmmc::RSP_OPCODE) && SDMMC1->RESPCMD != cmd.opcode) return ERR_IO;

    cmd.resp[0] = SDMMC1->RESP1;
    if (cmd.flags & sdmmc::RSP_136) {
        cmd.resp[1] = SDMMC1->RESP2;
        cmd.resp[2] = SDMMC1->RESP3;
        cmd.resp[3] = SDMMC1->RESP4 & ~0xffu;
    }
    return NO_ERROR;
}

status_t stm32_host::request(sdmmc::request &req) {
    sdmmc::command &cmd = req.cmd;
    sdmmc::transfer *data = req.data;

    if (data) {
        const size_t len = data->block_size * data->blocks;
        if (len == 0 || len > MAX_REQUEST || !ispow2(data->block_size) ||
                data->block_size < sizeof(uint32_t) || data->block_size > 512) {
            return cmd.error = ERR_INVALID_ARGS;
        }
        data->bytes_done = 0;
        data->error = NO_ERROR;
        // A card may send data right behind its response, but it takes none before it.
        if (!data->write) start_data(*data);
    }

    cmd.error = send_command(cmd);
    if (cmd.error != NO_ERROR) {
        if (data && !data->write) stop_data();
        return cmd.error;
    }

    if (data) {
        if (data->write) start_data(*data);
        data->error = finish_data(*data);
        if (data->error == NO_ERROR) data->bytes_done = data->block_size * data->blocks;
    } else if (cmd.flags & sdmmc::RSP_BUSY) {
        const lk_time_t start = current_time();
        while (!spin_until([this] { return !card_busy(); }, SPIN_US)) {
            if (current_time() - start > WRITE_TIMEOUT_MS && card_busy()) {
                return cmd.error = ERR_TIMED_OUT;
            }
            thread_sleep(1);
        }
    }
    return NO_ERROR;
}

// -------- data --------

// The DMA controller sees the internal flash only at its AXI address, not at the ITCM one where
// const data is linked.
bool can_dma(const sdmmc::transfer &data) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(data.buf);
    return IS_ALIGNED(addr, CACHE_LINE) &&
           IS_ALIGNED(data.block_size * data.blocks, CACHE_LINE) && addr >= FLASHAXI_BASE;
}

void stm32_host::start_dma(const sdmmc::transfer &data) {
    const size_t len = data.block_size * data.blocks;
    if (data.write) {
        stm32_dma_prepare_tx(data.buf, len);
    } else {
        stm32_dma_prepare_rx(data.buf, len);
    }

    stop_dma();
    DMA2->LIFCR = DMA_ALL_FLAGS;
    dma_stream->PAR = reinterpret_cast<uintptr_t>(&SDMMC1->FIFO);
    dma_stream->M0AR = reinterpret_cast<uintptr_t>(data.buf);
    dma_stream->NDTR = 0; // it goes by what the peripheral asks for
    dma_stream->FCR = DMA_SxFCR_DMDIS | DMA_SxFCR_FTH;
    dma_stream->CR = DMA_CHANNEL << DMA_SxCR_CHSEL_Pos | DMA_SxCR_MBURST_0 | DMA_SxCR_PBURST_0 |
                     DMA_SxCR_PL_1 | DMA_SxCR_PL_0 | DMA_SxCR_MSIZE_1 | DMA_SxCR_PSIZE_1 |
                     DMA_SxCR_MINC | DMA_SxCR_PFCTRL | (data.write ? DMA_SxCR_DIR_0 : 0);
    dma_stream->CR |= DMA_SxCR_EN;
}

void stm32_host::stop_dma() {
    dma_stream->CR &= ~DMA_SxCR_EN;
    while (dma_stream->CR & DMA_SxCR_EN)
        ;
}

void stm32_host::start_data(const sdmmc::transfer &data) {
    using_dma_ = can_dma(data);
    if (using_dma_) start_dma(data);

    clear_flags(STA_DATA_FLAGS);
    SDMMC1->DTIMER = clock_hz_ / 1000 * data_timeout(data);
    SDMMC1->DLEN = data.block_size * data.blocks;
    SDMMC1->DCTRL = log2_uint(data.block_size) << SDMMC_DCTRL_DBLOCKSIZE_Pos |
                    (using_dma_ ? SDMMC_DCTRL_DMAEN : 0) | (data.write ? 0 : SDMMC_DCTRL_DTDIR) |
                    SDMMC_DCTRL_DTEN;
}

void stm32_host::stop_data() {
    SDMMC1->DCTRL = 0;
    if (using_dma_) stop_dma();
    // a few clocks until the register can be written again, and for the fifo to be let go of
    thread_sleep(1);
    for (uint i = 0; i < 64 && (SDMMC1->STA & SDMMC_STA_RXDAVL); i++) {
        (void)SDMMC1->FIFO;
    }
}

// Wait for any of the flags or an error, and return the status. 0 is a timeout.
uint32_t stm32_host::wait_for(uint32_t flags, lk_time_t timeout) {
    flags |= STA_DATA_ERRORS;

    uint32_t status;
    const auto done = [&] { return (status = SDMMC1->STA) & flags; };
    if (spin_until(done, SPIN_US)) return status;

    // The mask has the bits in the same places. The handler clears it when one of them is up.
    event_unsignal(&event_);
    SDMMC1->MASK = flags;
    event_wait_timeout(&event_, timeout);
    SDMMC1->MASK = 0;
    return done() ? status : 0;
}

bool stm32_host::irq() {
    SDMMC1->MASK = 0;
    (void)SDMMC1->MASK;
    event_signal(&event_, false);
    return true;
}

status_t stm32_host::move_by_cpu(sdmmc::transfer &data, lk_time_t timeout) {
    uint8_t *buf = static_cast<uint8_t *>(data.buf);
    uint32_t words = data.block_size * data.blocks / sizeof(uint32_t);

    while (words > 0) {
        // Up to the last few words there is always a burst to be had.
        const uint32_t count = std::min<uint32_t>(words, FIFO_BURST);
        uint32_t flag = data.write ? SDMMC_STA_TXFIFOHE : SDMMC_STA_RXFIFOHF;
        if (!data.write && words < FIFO_BURST) flag = SDMMC_STA_DATAEND;

        const uint32_t status = wait_for(flag, timeout);
        if (status == 0) return ERR_TIMED_OUT;
        if (status & STA_DATA_ERRORS) return NO_ERROR; // for finish_data() to find

        for (uint32_t i = 0; i < count; i++) {
            uint32_t word;
            if (data.write) {
                memcpy(&word, buf, sizeof(word));
                SDMMC1->FIFO = word;
            } else {
                word = SDMMC1->FIFO;
                memcpy(buf, &word, sizeof(word));
            }
            buf += sizeof(word);
        }
        words -= count;
    }
    return NO_ERROR;
}

status_t stm32_host::finish_data(sdmmc::transfer &data) {
    const size_t len = data.block_size * data.blocks;
    // The data timer stops along with the clock if the fifo does not get served, so this cannot
    // rely on it alone. 8 clocks per byte is as slow as the bus gets.
    const lk_time_t timeout =
        data_timeout(data) + DATA_TIMEOUT_SLACK_MS + len * 8 / (clock_hz_ / 1000);

    status_t err = NO_ERROR;
    uint32_t status = 0;
    if (!using_dma_) err = move_by_cpu(data, timeout);
    if (err == NO_ERROR) {
        status = wait_for(SDMMC_STA_DATAEND, timeout);
        // The last words still have to get through the fifo of the stream, which then turns itself
        // off.
        if (using_dma_ && !data.write && (status & SDMMC_STA_DATAEND) &&
                !spin_until([] { return !(dma_stream->CR & DMA_SxCR_EN); }, CMD_TIMEOUT_US)) {
            status = 0;
        }
        // All of the data being out does not mean that the card took the last block. What it has
        // to say to that comes after, and then it is busy, and TXACT is up through both.
        if (data.write && (status & SDMMC_STA_DATAEND)) {
            const auto idle = [] { return !(SDMMC1->STA & SDMMC_STA_TXACT); };
            const lk_time_t start = current_time();
            while (!spin_until(idle, SPIN_US)) {
                if (current_time() - start > timeout && !idle()) {
                    status = 0;
                    break;
                }
                thread_sleep(1);
            }
        }
        // those errors, and an overrun in the last word of a read, show up this late
        if (status) status = SDMMC1->STA;

        if (status & SDMMC_STA_DCRCFAIL) {
            err = ERR_CRC_FAIL;
        } else if (status == 0 || (status & SDMMC_STA_DTIMEOUT)) {
            err = ERR_TIMED_OUT;
        } else if (status & STA_DATA_ERRORS) {
            err = ERR_IO;
        } else if (using_dma_ && (DMA2->LISR & DMA_LISR_TEIF3)) {
            err = ERR_IO;
        }
    }

    if (err != NO_ERROR) {
        dprintf(INFO, "stm32 sdmmc: %s of %zu bytes failed %d, STA %#x DCOUNT %u\n",
                data.write ? "write" : "read", len, err, SDMMC1->STA, SDMMC1->DCOUNT);
        stop_data();
    }
    if (using_dma_ && !data.write) stm32_dma_finish_rx(data.buf, len);
    return err;
}

// What identifying a card and looking for partitions on it takes
constexpr size_t PROBE_STACK_SIZE = 4096;

} // namespace

status_t stm32_sdmmc_init(int detect_gpio) {
    DEBUG_ASSERT(!the_host);

    the_host = new (std::nothrow) stm32_host(detect_gpio);
    if (!the_host) return ERR_NO_MEMORY;
    the_host->init();

    // not on the stack of the caller, which is likely the small one of the boot thread
    thread_t *t = thread_create(
        "sdmmc probe", [](void *) -> int { return sdmmc::register_host(the_host); }, nullptr,
        DEFAULT_PRIORITY, PROBE_STACK_SIZE);
    if (!t) return ERR_NO_MEMORY;
    thread_resume(t);

    int err;
    thread_join(t, &err, INFINITE_TIME);
    return err;
}

void stm32_SDMMC1_IRQ(void) {
    arm_cm_irq_entry();
    const bool resched = the_host->irq();
    arm_cm_irq_exit(resched);
}
