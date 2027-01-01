/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// Driver for the stm32f7 ethernet controller, a Synopsys 10/100 MAC with its own DMA engine
// (RM0385 chapter 38).
//
// Descriptors and frame buffers live in the uncached DTCM, and frames are copied between
// there and pktbufs. At 100Mbit a full sized frame takes 120us on the wire and a couple to
// copy, and in exchange the receive ring does not tie up the small pktbuf pool of these
// boards and nothing needs cache maintenance.
//
// The phy has no interrupt line on any of the boards, so a thread polls it for link changes.

#include <platform/eth.h>

#include <arch/arm/cm.h>
#include <assert.h>
#include <kernel/event.h>
#include <kernel/mutex.h>
#include <kernel/thread.h>
#include <lk/console_cmd.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <platform/dma.h>
#include <platform/stm32.h>
#include <platform/time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if WITH_LIB_MINIP
#include <lib/minip.h>
#include <lib/minip/netif.h>
#include <lib/pktbuf.h>
#endif

#define LOCAL_TRACE 0

namespace {

constexpr uint RX_COUNT = 16;
constexpr uint TX_COUNT = 8;
constexpr size_t BUF_SIZE = 1536;
constexpr size_t FCS_LEN = 4;

constexpr lk_time_t LINK_POLL_MS = 250;
constexpr lk_time_t TX_TIMEOUT_MS = 100;

// DMA descriptor, in the normal (not enhanced) layout with the second address as the link to
// the next one.
struct descriptor {
    volatile uint32_t status;
    volatile uint32_t control;
    volatile uint32_t buffer;
    volatile uint32_t next;
};
static_assert(sizeof(descriptor) == 16, "");

constexpr uint32_t DESC_OWN = 1u << 31; // both directions, set while the engine has it

// transmit status
constexpr uint32_t TDES0_IC = 1u << 30;
constexpr uint32_t TDES0_LS = 1u << 29;
constexpr uint32_t TDES0_FS = 1u << 28;
constexpr uint32_t TDES0_TCH = 1u << 20;
constexpr uint32_t TDES0_ES = 1u << 15;

// receive status and control
constexpr uint32_t RDES0_ES = 1u << 15;
constexpr uint32_t RDES0_FS = 1u << 9;
constexpr uint32_t RDES0_LS = 1u << 8;
constexpr uint32_t rdes0_frame_len(uint32_t status) { return (status >> 16) & 0x3fff; }
constexpr uint32_t RDES1_RCH = 1u << 14;

// IEEE 802.3 clause 22 phy registers
enum phy_reg : uint8_t {
    PHY_BMCR = 0,
    PHY_BMSR = 1,
    PHY_ID1 = 2,
    PHY_ID2 = 3,
    PHY_ANAR = 4,
    PHY_ANLPAR = 5,
};
constexpr uint16_t BMCR_RESET = 1u << 15;
constexpr uint16_t BMCR_LOOPBACK = 1u << 14;
constexpr uint16_t BMCR_SPEED_100 = 1u << 13;
constexpr uint16_t BMCR_FULL_DUPLEX = 1u << 8;
constexpr uint16_t BMCR_AUTONEG_ENABLE = 1u << 12;
constexpr uint16_t BMCR_AUTONEG_RESTART = 1u << 9;
constexpr uint16_t BMSR_AUTONEG_COMPLETE = 1u << 5;
constexpr uint16_t BMSR_LINK = 1u << 2;
constexpr uint16_t AN_100_FULL = 1u << 8;
constexpr uint16_t AN_100_HALF = 1u << 7;
constexpr uint16_t AN_10_FULL = 1u << 6;

struct phy_config {
    uint8_t address;
    bool rmii;
};

phy_config config_for(eth_phy_itf phy) {
    switch (phy) {
        case PHY_DP83848:
            return {1, false};
        case PHY_KSZ8721:
            return {1, true};
        case PHY_LAN8742A:
        default:
            return {0, true};
    }
}

class stm32_eth {
  public:
    constexpr stm32_eth() = default;
    DISALLOW_COPY_ASSIGN_AND_MOVE(stm32_eth);

    status_t init(const uint8_t mac_addr[6], eth_phy_itf phy);
    bool irq();
    void dump();
    status_t loopback_test(uint count);
    status_t phy_read(uint8_t reg, uint16_t *val);

  private:
    status_t init_rings();
    status_t phy_write(uint8_t reg, uint16_t val);
    status_t mdio_wait();
    status_t phy_start();
    void link_changed(bool up);
    void link_worker();
    void rx_worker();
    void receive(const descriptor &d);
    status_t send(const void *frame, size_t len);
    void configure_mac(bool fast, bool full_duplex);

    template <void (stm32_eth::*Worker)()>
    static int thread_entry(void *arg) {
        (static_cast<stm32_eth *>(arg)->*Worker)();
        return 0;
    }

#if WITH_LIB_MINIP
    static status_t tx_hook(void *arg, pktbuf_t *p);
    netif_t netif_ = {};
#endif

    bool initialized_ = false;
    phy_config phy_ = {};
    mutex_t mdio_lock_ = MUTEX_INITIAL_VALUE(mdio_lock_);
    volatile bool link_up_ = false;
    uint link_speed_ = 0;
    bool link_full_duplex_ = false;

    descriptor *rx_ring_ = nullptr;
    descriptor *tx_ring_ = nullptr;
    uint8_t *rx_buffers_ = nullptr;
    uint8_t *tx_buffers_ = nullptr;
    uint rx_head_ = 0; // next to be filled by the engine
    uint tx_head_ = 0; // next to be filled by us, guarded by the netif tx lock

    event_t rx_event_ = EVENT_INITIAL_VALUE(rx_event_, false, EVENT_FLAG_AUTOUNSIGNAL);
    // while a loopback test runs, received frames are checked instead of handed to minip
    struct loopback {
        event_t received = EVENT_INITIAL_VALUE(received, false, EVENT_FLAG_AUTOUNSIGNAL);
        const uint8_t *expected = nullptr;
        size_t len = 0;
        bool good = false;
    };
    loopback *volatile loopback_ = nullptr;

    event_t tx_event_ = EVENT_INITIAL_VALUE(tx_event_, false, EVENT_FLAG_AUTOUNSIGNAL);

    struct {
        uint32_t rx_frames;
        uint32_t rx_errors;
        uint32_t rx_no_buffer; // dropped for want of a pktbuf
        uint32_t rx_stalls;    // the engine ran out of descriptors
        uint32_t tx_frames;
        uint32_t tx_errors;
        uint32_t tx_timeouts;
        uint32_t tx_no_link;
        uint32_t bus_errors;
    } stats_ = {};
};

stm32_eth eth;

// The MAC samples its configuration registers in the receive and transmit clock domains, and
// misses a write that follows another to the same register within four of their cycles
// (ES0290 2.14.5). That is 1.6us at 10Mbit.
void write_mac_reg(volatile uint32_t &reg, uint32_t val) {
    reg = val;
    [[maybe_unused]] const uint32_t flush = reg;
    spin(2);
}

uint32_t mdio_clock_range() {
    const uint32_t hclk = HAL_RCC_GetHCLKFreq();
    if (hclk < 35000000) return ETH_MACMIIAR_CR_Div16;
    if (hclk < 60000000) return ETH_MACMIIAR_CR_Div26;
    if (hclk < 100000000) return 0; // divide by 42
    if (hclk < 150000000) return ETH_MACMIIAR_CR_Div62;
    return ETH_MACMIIAR_CR_Div102;
}

status_t stm32_eth::mdio_wait() {
    // a transaction is 64 bits at 2.5MHz or less, so about 30us
    for (uint i = 0; i < 100; i++) {
        if (!(ETH->MACMIIAR & ETH_MACMIIAR_MB)) {
            return NO_ERROR;
        }
        spin(5);
    }
    return ERR_TIMED_OUT;
}

status_t stm32_eth::phy_read(uint8_t reg, uint16_t *val) {
    mutex_acquire(&mdio_lock_);
    ETH->MACMIIAR = (static_cast<uint32_t>(phy_.address) << 11) |
                    (static_cast<uint32_t>(reg & 0x1f) << 6) | mdio_clock_range() |
                    ETH_MACMIIAR_MB;
    const status_t err = mdio_wait();
    *val = static_cast<uint16_t>(ETH->MACMIIDR);
    mutex_release(&mdio_lock_);
    return err;
}

status_t stm32_eth::phy_write(uint8_t reg, uint16_t val) {
    mutex_acquire(&mdio_lock_);
    ETH->MACMIIDR = val;
    ETH->MACMIIAR = (static_cast<uint32_t>(phy_.address) << 11) |
                    (static_cast<uint32_t>(reg & 0x1f) << 6) | mdio_clock_range() |
                    ETH_MACMIIAR_MW | ETH_MACMIIAR_MB;
    const status_t err = mdio_wait();
    mutex_release(&mdio_lock_);
    return err;
}

status_t stm32_eth::init_rings() {
    rx_ring_ = static_cast<descriptor *>(stm32_dma_alloc(sizeof(descriptor) * RX_COUNT, 16));
    tx_ring_ = static_cast<descriptor *>(stm32_dma_alloc(sizeof(descriptor) * TX_COUNT, 16));
    rx_buffers_ = static_cast<uint8_t *>(stm32_dma_alloc(BUF_SIZE * RX_COUNT, 4));
    tx_buffers_ = static_cast<uint8_t *>(stm32_dma_alloc(BUF_SIZE * TX_COUNT, 4));
    if (!rx_ring_ || !tx_ring_ || !rx_buffers_ || !tx_buffers_) {
        return ERR_NO_MEMORY;
    }

    for (uint i = 0; i < RX_COUNT; i++) {
        descriptor &d = rx_ring_[i];
        d.control = RDES1_RCH | BUF_SIZE;
        d.buffer = reinterpret_cast<uintptr_t>(rx_buffers_ + i * BUF_SIZE);
        d.next = reinterpret_cast<uintptr_t>(&rx_ring_[(i + 1) % RX_COUNT]);
        d.status = DESC_OWN;
    }
    for (uint i = 0; i < TX_COUNT; i++) {
        descriptor &d = tx_ring_[i];
        d.status = 0;
        d.control = 0;
        d.buffer = reinterpret_cast<uintptr_t>(tx_buffers_ + i * BUF_SIZE);
        d.next = reinterpret_cast<uintptr_t>(&tx_ring_[(i + 1) % TX_COUNT]);
    }
    __DSB();

    return NO_ERROR;
}

status_t stm32_eth::init(const uint8_t mac_addr[6], eth_phy_itf phy) {
    DEBUG_ASSERT(mac_addr);
    DEBUG_ASSERT(!initialized_);

    phy_ = config_for(phy);

    target_eth_gpio_init();

    // the interface to the phy is latched while the MAC is in reset with its clocks off
    RCC->APB2ENR |= RCC_APB2ENR_SYSCFGEN;
    (void)RCC->APB2ENR;
    RCC->AHB1ENR &= ~(RCC_AHB1ENR_ETHMACEN | RCC_AHB1ENR_ETHMACTXEN | RCC_AHB1ENR_ETHMACRXEN);
    RCC->AHB1RSTR |= RCC_AHB1RSTR_ETHMACRST;
    if (phy_.rmii) {
        SYSCFG->PMC |= SYSCFG_PMC_MII_RMII_SEL;
    } else {
        SYSCFG->PMC &= ~SYSCFG_PMC_MII_RMII_SEL;
    }
    (void)SYSCFG->PMC;
    RCC->AHB1RSTR &= ~RCC_AHB1RSTR_ETHMACRST;
    RCC->AHB1ENR |= RCC_AHB1ENR_ETHMACEN | RCC_AHB1ENR_ETHMACTXEN | RCC_AHB1ENR_ETHMACRXEN;
    (void)RCC->AHB1ENR;

    // only completes if the phy is supplying its clock
    ETH->DMABMR |= ETH_DMABMR_SR;
    for (uint i = 0; ETH->DMABMR & ETH_DMABMR_SR; i++) {
        if (i == 1000) {
            dprintf(INFO, "eth: no clock from the phy\n");
            return ERR_TIMED_OUT;
        }
        spin(10);
    }

    status_t err = init_rings();
    if (err < 0) {
        return err;
    }
    thread_t *const rx_thread = thread_create("eth_rx", &thread_entry<&stm32_eth::rx_worker>, this,
                                              HIGH_PRIORITY, DEFAULT_STACK_SIZE);
    thread_t *const link_thread = thread_create("eth_link", &thread_entry<&stm32_eth::link_worker>,
                                                this, DEFAULT_PRIORITY, DEFAULT_STACK_SIZE);
    if (!rx_thread || !link_thread) {
        return ERR_NO_MEMORY;
    }

    // accept our address and broadcasts; the write to the low half loads both
    ETH->MACFFR = 0;
    ETH->MACA0HR = (mac_addr[5] << 8) | mac_addr[4];
    ETH->MACA0LR = (static_cast<uint32_t>(mac_addr[3]) << 24) | (mac_addr[2] << 16) |
                   (mac_addr[1] << 8) | mac_addr[0];

    // the statistics counters interrupt when they are half full, unless told not to
    ETH->MMCRIMR = ETH_MMCRIMR_RGUFM | ETH_MMCRIMR_RFAEM | ETH_MMCRIMR_RFCEM;
    ETH->MMCTIMR = ETH_MMCTIMR_TGFM | ETH_MMCTIMR_TGFMSCM | ETH_MMCTIMR_TGFSCM;

    ETH->DMABMR = ETH_DMABMR_AAB | ETH_DMABMR_FB | ETH_DMABMR_USP | ETH_DMABMR_RDP_32Beat |
                  ETH_DMABMR_PBL_32Beat;
    ETH->DMARDLAR = reinterpret_cast<uintptr_t>(rx_ring_);
    ETH->DMATDLAR = reinterpret_cast<uintptr_t>(tx_ring_);
    ETH->DMASR = ETH->DMASR;
    ETH->DMAIER = ETH_DMAIER_NISE | ETH_DMAIER_RIE | ETH_DMAIER_TIE | ETH_DMAIER_AISE |
                  ETH_DMAIER_RBUIE | ETH_DMAIER_FBEIE;

    // Store and forward in both directions. For transmit it is required: the fifo corrupts
    // frames when it drains as fast as it fills (ES0290 2.14.4).
    write_mac_reg(ETH->DMAOMR, ETH_DMAOMR_TSF | ETH_DMAOMR_RSF | ETH_DMAOMR_ST | ETH_DMAOMR_SR);

    initialized_ = true;

    thread_resume(rx_thread);
    thread_resume(link_thread);

    NVIC_EnableIRQ(ETH_IRQn);

#if WITH_LIB_MINIP
    netif_create(&netif_, "eth0");
    netif_set_eth(&netif_, &tx_hook, this, mac_addr);
    netif_register(&netif_);
#endif

    return NO_ERROR;
}

bool stm32_eth::irq() {
    const uint32_t status = ETH->DMASR;
    // the event bits clear by writing 1, the state fields above them are read only
    ETH->DMASR = status & 0x1ffff;

    bool resched = false;
    if (status & (ETH_DMASR_RS | ETH_DMASR_RBUS)) {
        if (status & ETH_DMASR_RBUS) {
            stats_.rx_stalls++;
        }
        event_signal(&rx_event_, false);
        resched = true;
    }
    if (status & ETH_DMASR_TS) {
        event_signal(&tx_event_, false);
        resched = true;
    }
    if (status & ETH_DMASR_FBES) {
        // The engine has stopped, and takes a reset of everything to start again. All that it
        // accesses is in the DTCM, so this is not expected to ever happen: the link worker shuts
        // the interface down.
        stats_.bus_errors++;
    }
    return resched;
}

void stm32_eth::receive(const descriptor &d) {
    const uint32_t status = d.status;
    const uint32_t len = rdes0_frame_len(status);

    // a frame too long for one buffer spills into the next descriptor
    const bool whole = (status & (RDES0_FS | RDES0_LS)) == (RDES0_FS | RDES0_LS);
    if (!whole || (status & RDES0_ES) || len <= FCS_LEN || len > BUF_SIZE) {
        stats_.rx_errors++;
        return;
    }
    stats_.rx_frames++;

    if (loopback *const lb = loopback_) {
        lb->good = len - FCS_LEN == lb->len &&
                   !memcmp(reinterpret_cast<const void *>(d.buffer), lb->expected, lb->len);
        event_signal(&lb->received, true);
        return;
    }

#if WITH_LIB_MINIP
    if (minip_rx_driver_callback_copy(&netif_, reinterpret_cast<const void *>(d.buffer),
                                      len - FCS_LEN) < 0) {
        stats_.rx_no_buffer++;
    }
#endif
}

void stm32_eth::rx_worker() {
    for (;;) {
        event_wait(&rx_event_);

        for (;;) {
            descriptor &d = rx_ring_[rx_head_];
            if (d.status & DESC_OWN) {
                break;
            }
            __DMB(); // the rest of the descriptor and the frame after the own bit
            receive(d);
            __DMB();
            d.status = DESC_OWN;
            rx_head_ = (rx_head_ + 1) % RX_COUNT;

            // get the engine going again in case it had run out
            __DSB();
            ETH->DMARPDR = 0;
        }
    }
}

// Called with the netif tx lock held, or from the loopback test, which keeps minip out by
// reporting no link.
status_t stm32_eth::send(const void *frame, size_t len) {
    if (len == 0 || len > BUF_SIZE) {
        return ERR_INVALID_ARGS;
    }

    // The oldest descriptor is the one to reuse, and every frame interrupts when it is done.
    descriptor &d = tx_ring_[tx_head_];
    while (d.status & DESC_OWN) {
        if (event_wait_timeout(&tx_event_, TX_TIMEOUT_MS) == ERR_TIMED_OUT &&
            (d.status & DESC_OWN)) {
            stats_.tx_timeouts++;
            return ERR_TIMED_OUT;
        }
    }
    if (d.status & TDES0_ES) {
        stats_.tx_errors++; // of the frame that was here before
    }

    memcpy(reinterpret_cast<void *>(d.buffer), frame, len);
    d.control = len;
    __DMB(); // the frame before the own bit
    d.status = DESC_OWN | TDES0_IC | TDES0_LS | TDES0_FS | TDES0_TCH;
    tx_head_ = (tx_head_ + 1) % TX_COUNT;
    stats_.tx_frames++;

    __DSB(); // the own bit before the doorbell
    ETH->DMATPDR = 0;

    return NO_ERROR;
}

#if WITH_LIB_MINIP

status_t stm32_eth::tx_hook(void *arg, pktbuf_t *p) {
    stm32_eth *const self = static_cast<stm32_eth *>(arg);

    status_t err = NO_ERROR;
    if (!self->link_up_) {
        // lost, like on a wire that leads nowhere, which the protocols above know to retry
        self->stats_.tx_no_link++;
    } else if (!(p->flags & PKTBUF_FLAG_EOF)) {
        err = ERR_NOT_SUPPORTED; // no frames in pieces
    } else {
        err = self->send(p->data, p->dlen);
    }
    pktbuf_free(p, true);
    return err;
}

#endif // WITH_LIB_MINIP

status_t stm32_eth::phy_start() {
    uint16_t id1, id2;
    status_t err = phy_read(PHY_ID1, &id1);
    if (err < 0) return err;
    err = phy_read(PHY_ID2, &id2);
    if (err < 0) return err;
    if (id1 == 0xffff && id2 == 0xffff) {
        return ERR_NOT_FOUND;
    }
    dprintf(INFO, "eth: phy id %04x:%04x at address %u\n", id1, id2, phy_.address);

    // 802.3 gives a phy half a second to come out of reset
    err = phy_write(PHY_BMCR, BMCR_RESET);
    if (err < 0) return err;
    uint16_t bmcr = BMCR_RESET;
    for (uint i = 0; i < 50 && (bmcr & BMCR_RESET); i++) {
        thread_sleep(10);
        err = phy_read(PHY_BMCR, &bmcr);
        if (err < 0) return err;
    }
    if (bmcr & BMCR_RESET) {
        return ERR_TIMED_OUT;
    }

    return phy_write(PHY_BMCR, BMCR_AUTONEG_ENABLE | BMCR_AUTONEG_RESTART);
}

void stm32_eth::configure_mac(bool fast, bool full_duplex) {
    constexpr uint32_t MACCR_RESERVED = 1u << 15; // has to stay set
    write_mac_reg(ETH->MACCR, MACCR_RESERVED | (fast ? ETH_MACCR_FES : 0) |
                                  (full_duplex ? ETH_MACCR_DM : ETH_MACCR_ROD) | ETH_MACCR_TE |
                                  ETH_MACCR_RE);
}

void stm32_eth::link_changed(bool up) {
    if (!up) {
        link_up_ = false;
        dprintf(INFO, "eth: link down\n");
        return;
    }

    // the best mode both ends offer
    uint16_t ours = 0, theirs = 0;
    phy_read(PHY_ANAR, &ours);
    phy_read(PHY_ANLPAR, &theirs);
    const uint16_t common = ours & theirs;
    const bool fast = common & (AN_100_FULL | AN_100_HALF);
    link_speed_ = fast ? 100 : 10;
    link_full_duplex_ = common & (fast ? AN_100_FULL : AN_10_FULL);

    configure_mac(fast, link_full_duplex_);
    link_up_ = true;
    dprintf(INFO, "eth: link up, %uMbit %s duplex\n", link_speed_, link_full_duplex_ ? "full" : "half");
}

void stm32_eth::link_worker() {
    const status_t err = phy_start();
    if (err < 0) {
        dprintf(INFO, "eth: no phy, error %d\n", err);
        return;
    }

    for (;;) {
        if (stats_.bus_errors > 0) {
            link_up_ = false;
            dprintf(ALWAYS, "eth: bus error, giving up\n");
            return;
        }

        // The link bit latches low, so even a drop between two polls is seen here and the
        // mode gets looked at again.
        uint16_t bmsr;
        if (!loopback_ && phy_read(PHY_BMSR, &bmsr) == NO_ERROR) {
            const bool up = (bmsr & BMSR_LINK) && (bmsr & BMSR_AUTONEG_COMPLETE);
            if (up != link_up_) {
                link_changed(up);
            }
        }
        thread_sleep(LINK_POLL_MS);
    }
}

void stm32_eth::dump() {
    if (!initialized_) {
        printf("not initialized\n");
        return;
    }
    if (link_up_) {
        printf("link up, %uMbit %s duplex\n", link_speed_, link_full_duplex_ ? "full" : "half");
    } else {
        printf("link down\n");
    }
    printf("rx: %u frames, %u errors, %u no pktbuf, %u stalls\n", stats_.rx_frames, stats_.rx_errors,
           stats_.rx_no_buffer, stats_.rx_stalls);
    printf("tx: %u frames, %u errors, %u timeouts, %u without a link\n", stats_.tx_frames,
           stats_.tx_errors, stats_.tx_timeouts, stats_.tx_no_link);
    printf("bus errors: %u, DMASR %#x, MACCR %#x\n", stats_.bus_errors, ETH->DMASR, ETH->MACCR);
}

// Send frames around through the phy's internal loopback, which takes in everything but the
// magnetics and the cable.
status_t stm32_eth::loopback_test(uint count) {
    if (!initialized_) {
        return ERR_NOT_READY;
    }
    if (link_up_) {
        printf("unplug the cable first\n");
        return ERR_BUSY;
    }

    constexpr size_t MIN_FRAME = 60;
    constexpr size_t MAX_FRAME = 1514;
    uint8_t *const frame = static_cast<uint8_t *>(malloc(MAX_FRAME));
    if (!frame) {
        return ERR_NO_MEMORY;
    }

    loopback lb;
    lb.expected = frame;
    loopback_ = &lb;

    // let a poll of the phy that is under way finish, then loop at 100Mbit full duplex
    thread_sleep(2);
    status_t err = phy_write(PHY_BMCR, BMCR_LOOPBACK | BMCR_SPEED_100 | BMCR_FULL_DUPLEX);
    configure_mac(true, true);
    thread_sleep(100);

    uint good = 0, bad = 0, lost = 0;
    size_t bytes = 0;
    const lk_bigtime_t start = current_time_hires();
    for (uint i = 0; err == NO_ERROR && i < count; i++) {
        // broadcast, from nobody, with the ethertype set aside for local experiments
        lb.len = MIN_FRAME + (i * 31) % (MAX_FRAME - MIN_FRAME + 1);
        memset(frame, 0xff, 6);
        memset(frame + 6, 0, 6);
        frame[12] = 0x88;
        frame[13] = 0xb5;
        for (size_t j = 14; j < lb.len; j++) {
            frame[j] = static_cast<uint8_t>(i + j * 7 + (j >> 8));
        }
        lb.good = false;

        err = send(frame, lb.len);
        if (err < 0) {
            break;
        }
        if (event_wait_timeout(&lb.received, 20) < 0) {
            lost++;
        } else if (lb.good) {
            good++;
            bytes += lb.len;
        } else {
            bad++;
        }
    }
    const lk_bigtime_t elapsed = current_time_hires() - start;

    phy_write(PHY_BMCR, BMCR_AUTONEG_ENABLE | BMCR_AUTONEG_RESTART);
    thread_sleep(2);
    loopback_ = nullptr;
    // a frame that came in just before that may still be in receive()
    thread_sleep(2);
    free(frame);

    printf("%u good, %u bad, %u lost, %zu bytes in %llu usecs\n", good, bad, lost, bytes, elapsed);
    if (err < 0) {
        printf("error %d\n", err);
        return err;
    }
    return (bad || lost) ? ERR_IO : NO_ERROR;
}

int cmd_eth(int argc, const console_cmd_args *argv) {
    if (argc == 1) {
        eth.dump();
        return NO_ERROR;
    }
    if (argc == 2 && !strcmp(argv[1].str, "phy")) {
        for (uint8_t reg = 0; reg < 32; reg++) {
            uint16_t val;
            const status_t err = eth.phy_read(reg, &val);
            if (err < 0) {
                printf("error %d\n", err);
                return err;
            }
            printf("%2u: %04x%s", reg, val, (reg % 8) == 7 ? "\n" : "  ");
        }
        return NO_ERROR;
    }
    if (argc >= 2 && !strcmp(argv[1].str, "loopback")) {
        return eth.loopback_test(argc > 2 ? argv[2].u : 1000);
    }
    printf("usage:\n");
    printf("%s       : show the link state and counters\n", argv[0].str);
    printf("%s phy   : dump the phy registers\n", argv[0].str);
    printf("%s loopback [count] : check frames sent through the phy's loopback\n", argv[0].str);
    return ERR_INVALID_ARGS;
}

} // namespace

STATIC_COMMAND_START
STATIC_COMMAND("eth", "ethernet controller status", &cmd_eth)
STATIC_COMMAND_END(stm32_eth);

void stm32_ETH_IRQ(void) {
    arm_cm_irq_entry();
    const bool resched = eth.irq();
    arm_cm_irq_exit(resched);
}

status_t eth_init(const uint8_t mac_addr[6], eth_phy_itf eth_phy) {
    return eth.init(mac_addr, eth_phy);
}

void eth_get_unique_mac_address(uint8_t mac_addr[6]) {
    // The id is lot, wafer and die position, which differ in few bits between two boards, so
    // spread them (FNV-1a).
    uint64_t hash = 0xcbf29ce484222325;
    for (uint32_t word : stm32_unique_id) {
        for (uint i = 0; i < 4; i++) {
            hash = (hash ^ ((word >> (i * 8)) & 0xff)) * 0x100000001b3;
        }
    }
    for (uint i = 0; i < 6; i++) {
        mac_addr[i] = static_cast<uint8_t>(hash >> (i * 8));
    }
    mac_addr[0] = (mac_addr[0] & ~0x01) | 0x02; // unicast, locally administered
}
