/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// DesignWare USB 2.0 OTG controller in device mode, moving the data through its fifos by cpu:
// some of the cores (OTG_FS on the stm32s) have no DMA.
//
// How a transfer goes:
//  in:  program the size, enable the endpoint, and push packets into its tx fifo while they fit.
//       TXFE asks for more when half of the fifo is empty, XFRC comes when all of it was acked.
//  out: program the size and enable the endpoint. Packets for every endpoint and the SETUP
//       packets come out of the one rx fifo in the order they arrived, each behind a status word.
//       Popping the status word that ends a transfer or a setup stage raises XFRC or STUP.
// A transfer may take more than one round of this, since the size registers are limited, those of
// endpoint 0 to a single packet.
//
// Everything in here runs under one spinlock, but not the callbacks into the stack above, which
// call back in to queue the next transfer.

#include <dev/usb/dwc2.h>

#include <assert.h>
#include <dev/usb.h>
#include <dev/usbc.h>
#include <hw/usb.h>
#include <kernel/spinlock.h>
#include <kernel/thread.h>
#include <lk/cpp.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <platform/time.h>
#include <string.h>

#include <algorithm>

#include "regs.h"

#define LOCAL_TRACE 0

namespace dwc2 {
namespace {

constexpr uint MAX_ENDPOINTS = 16;
constexpr uint EP0_MPS = 64;

// What PKTCNT holds, in the size register of endpoint 0 and of the others.
constexpr uint EP0_MAX_PACKETS = 1;
constexpr uint MAX_PACKETS = 1023;

// 5 words per control endpoint plus 8 for SETUP packets, 1 for the global NAK status, 2 for each
// out endpoint, and then whole packets with their status word.
constexpr uint rx_fifo_words(uint endpoints, uint mps, uint packets) {
    return 5 + 8 + 1 + 2 * endpoints + packets * (mps / 4 + 1);
}
constexpr uint RX_FIFO_PACKETS = 5;
constexpr uint EP0_TX_FIFO_WORDS = EP0_MPS / 4;
constexpr uint MIN_TX_FIFO_WORDS = 16;

constexpr uint words(size_t bytes) { return (bytes + 3) / 4; }

// The deadline is checked before the condition, so that being preempted in here is not a timeout.
template <typename F>
bool wait_for(F &&condition, lk_bigtime_t timeout_us) {
    const lk_bigtime_t start = current_time_hires();
    for (;;) {
        const bool expired = current_time_hires() - start > timeout_us;
        if (condition()) return true;
        if (expired) return false;
    }
}

// for things the core does by itself within a few clocks
constexpr lk_bigtime_t CORE_TIMEOUT_US = 1000;

struct endpoint {
    usbc_transfer_t *transfer = nullptr;
    size_t pos = 0;        // in the transfer, of what went through the fifo
    size_t round_end = 0;  // in: pos at the end of this round
    size_t round_left = 0; // out: bytes this round still has room for
    uint16_t mps = 0;
    uint16_t fifo_words = 0; // in
    bool overflow = false;   // out: the host sent more than the transfer had room for
};

class device {
  public:
    constexpr device() = default;
    DISALLOW_COPY_ASSIGN_AND_MOVE(device);

    status_t init(const dwc2_config_t &config);
    bool irq();

    void set_active(bool active);
    void set_address(uint8_t address);
    bool is_highspeed() const { return highspeed_; }

    void ep0_ack();
    void ep0_stall();
    void ep0_send(const void *buf, size_t len, size_t maxlen);
    void ep0_recv(void *buf, size_t len, ep_callback callback);

    status_t setup_endpoint(ep_t ep, ep_dir_t dir, uint width, ep_type_t type);
    status_t queue(ep_t ep, ep_dir_t dir, usbc_transfer_t *transfer);
    status_t flush(ep_t ep, ep_dir_t dir);

  private:
    // Where the control transfer on endpoint 0 is.
    enum class control : uint8_t {
        idle,       // nothing going on, or stalled until the next SETUP
        setup,      // the stack has not said what to do with the request yet
        data_in,    //
        status_out, // all sent, waiting for the empty packet that acks it
        data_out,   //
        wait_ack,   // got the data, the stack has not acked it yet
        status_in,  // sending the empty packet that ends a request
    };

    bool valid(ep_t ep) const { return ep > 0 && ep < num_endpoints_; }

    void handle_reset();
    void handle_enumeration_done();
    void handle_setup();
    void handle_in(uint n);
    void handle_out(uint n);
    void cancel_all();
    void complete(uint n, usbc_transfer_t *transfer, size_t len, status_t result);

    // with the lock held
    void start_in(uint n);
    void start_out(uint n);
    void fill_fifo(uint n);
    void drain_rx_fifo();
    void stop_in(uint n);
    void stop_out(uint32_t mask);
    void flush_tx_fifo(uint32_t n);
    void arm_setup();
    void send_status();
    status_t alloc_tx_fifo(uint n, uint mps);

    core_regs *regs_ = nullptr;
    SpinLock lock_;
    uint num_endpoints_ = 0; // including endpoint 0
    uint fifo_words_ = 0;
    uint rx_fifo_words_ = 0;
    uint fifo_used_ = 0;
    bool highspeed_ = false;
    bool resched_ = false;

    endpoint in_[MAX_ENDPOINTS] = {};
    endpoint out_[MAX_ENDPOINTS] = {};

    control control_ = control::idle;
    bool control_ack_ = false; // acked ahead of the data, or of the end of the callback
    bool control_zlp_ = false; // data_in has to end with an empty packet
    usbc_transfer_t ep0_in_ = {};
    usbc_transfer_t ep0_out_ = {};
    uint32_t setup_fifo_[2] = {}; // as it came out of the fifo
    usb_setup_packet setup_ = {}; // the last one that is complete
};

device the_device;

// -------- setting up --------

status_t device::init(const dwc2_config_t &config) {
    regs_ = reinterpret_cast<core_regs *>(config.base);

    const uint32_t id = regs_->gsnpsid;
    if ((id >> 16) != 0x4f54) { // 'OT'
        dprintf(INFO, "dwc2: no core at %#lx, id %#x\n", static_cast<ulong>(config.base), id);
        return ERR_NOT_FOUND;
    }
    num_endpoints_ = std::min<uint>(((regs_->ghwcfg[1] >> 10) & 0xf) + 1, MAX_ENDPOINTS);
    fifo_words_ = config.fifo_words;
    rx_fifo_words_ = rx_fifo_words(num_endpoints_ - 1, EP0_MPS, RX_FIFO_PACKETS);
    dprintf(INFO, "dwc2: core %x.%03x, %u endpoints, %u words of fifo\n", (id >> 12) & 0xf,
            id & 0xfff, num_endpoints_, fifo_words_);

    // The phy has to be picked before the reset, which needs its clock.
    regs_->gahbcfg = 0;
    regs_->gusbcfg |= GUSBCFG_PHYSEL;
    if (!wait_for([&] { return regs_->grstctl & GRSTCTL_AHBIDL; }, CORE_TIMEOUT_US)) {
        return ERR_TIMED_OUT;
    }
    regs_->grstctl = GRSTCTL_CSRST;
    if (!wait_for([&] { return !(regs_->grstctl & GRSTCTL_CSRST); }, CORE_TIMEOUT_US) ||
            !wait_for([&] { return regs_->grstctl & GRSTCTL_AHBIDL; }, CORE_TIMEOUT_US)) {
        return ERR_TIMED_OUT;
    }

    // Device mode no matter what the ID pin says, which takes up to 25ms to come into effect.
    regs_->gusbcfg = (regs_->gusbcfg & ~(GUSBCFG_FHMOD | GUSBCFG_TRDT_MASK)) | GUSBCFG_FDMOD |
                     GUSBCFG_PHYSEL | config.turnaround << GUSBCFG_TRDT_SHIFT;
    for (uint ms = 0; regs_->gintsts & GINT_CMOD; ms++) {
        if (ms > 50) return ERR_TIMED_OUT;
        thread_sleep(1);
    }

    regs_->pcgctl = 0;
    regs_->dctl |= DCTL_SDIS;
    regs_->dcfg = DCFG_DSPD_FS_PHY;

    // Take the bus for powered without looking at VBUS.
    regs_->gotgctl |= GOTGCTL_BVALOEN | GOTGCTL_BVALOVAL;

    fifo_used_ = rx_fifo_words_ + EP0_TX_FIFO_WORDS;
    DEBUG_ASSERT(fifo_used_ <= fifo_words_);
    regs_->grxfsiz = rx_fifo_words_;
    regs_->gnptxfsiz = EP0_TX_FIFO_WORDS << 16 | rx_fifo_words_;
    flush_tx_fifo(GRSTCTL_TXFNUM_ALL);

    in_[0].mps = out_[0].mps = EP0_MPS;

    regs_->diepmsk = EPINT_XFRC;
    regs_->doepmsk = EPINT_XFRC | EPINT_STUP;
    regs_->diepempmsk = 0;
    regs_->daintmsk = 1u << 16 | 1u << 0;
    regs_->gintsts = ~0u;
    regs_->gintmsk = GINT_USBRST | GINT_ENUMDNE | GINT_USBSUSP | GINT_WKUP | GINT_RXFLVL |
                     GINT_IEPINT | GINT_OEPINT;
    regs_->gahbcfg = GAHBCFG_GINT;

    return NO_ERROR;
}

void device::set_active(bool active) {
    {
        AutoSpinLock guard(&lock_);
        if (active) {
            regs_->dctl &= ~DCTL_SDIS;
        } else {
            regs_->dctl |= DCTL_SDIS;
        }
    }
    if (!active) cancel_all();
}

void device::set_address(uint8_t address) {
    // The core keeps answering to the old one until the status stage of this request is over.
    AutoSpinLock guard(&lock_);
    regs_->dcfg = (regs_->dcfg & ~DCFG_DAD_MASK) | static_cast<uint32_t>(address) << DCFG_DAD_SHIFT;
}

// Fifos are handed out in order and stay with their endpoint until the next bus reset.
status_t device::alloc_tx_fifo(uint n, uint mps) {
    // Two packets, so that there is room for one when TXFE reports half of it empty.
    const uint size = std::max(2 * words(mps), MIN_TX_FIFO_WORDS);
    if (in_[n].fifo_words >= size) return NO_ERROR;
    if (in_[n].fifo_words > 0 || fifo_used_ + size > fifo_words_) return ERR_NO_MEMORY;

    regs_->dieptxf[n - 1] = size << 16 | fifo_used_;
    fifo_used_ += size;
    in_[n].fifo_words = size;
    return NO_ERROR;
}

status_t device::setup_endpoint(ep_t ep, ep_dir_t dir, uint width, ep_type_t type) {
    LTRACEF("ep %u dir %u width %u type %u\n", ep, dir, width, type);

    if (ep == 0) return NO_ERROR; // always set up
    if (!valid(ep) || width == 0 || width > 512) return ERR_INVALID_ARGS;
    if (type != USB_BULK && type != USB_INTR) return ERR_NOT_SUPPORTED;

    // Whatever is still queued from a previous configuration goes back to its owner.
    // The endpoint is off in the meantime, so that it takes no new one from the callback.
    endpoint &e = (dir == USB_IN) ? in_[ep] : out_[ep];
    endpoint_regs &r = (dir == USB_IN) ? regs_->in[ep] : regs_->out[ep];
    usbc_transfer_t *old;
    {
        AutoSpinLock guard(&lock_);
        old = e.transfer;
        e.transfer = nullptr;
        if (dir == USB_IN) {
            stop_in(ep);
        } else {
            stop_out(1u << ep);
        }
        r.ctl = 0;
    }
    if (old) complete(ep, old, 0, ERR_CANCELLED);

    AutoSpinLock guard(&lock_);
    uint32_t ctl = EPCTL_USBAEP | EPCTL_SD0PID | EPCTL_SNAK | width |
                   static_cast<uint32_t>(type) << EPCTL_TYPE_SHIFT;
    if (dir == USB_IN) {
        const status_t err = alloc_tx_fifo(ep, width);
        if (err != NO_ERROR) return err;
        ctl |= ep << EPCTL_TXFNUM_SHIFT;
    }
    e.mps = width;
    r.ctl = ctl;
    regs_->daintmsk |= 1u << (dir == USB_IN ? ep : ep + 16);
    return NO_ERROR;
}

// -------- moving data --------

status_t device::queue(ep_t ep, ep_dir_t dir, usbc_transfer_t *transfer) {
    LTRACEF("ep %u dir %u transfer %p buf %p len %zu\n", ep, dir, transfer, transfer->buf,
            transfer->buflen);

    if (!valid(ep)) return ERR_INVALID_ARGS;

    AutoSpinLock guard(&lock_);
    endpoint &e = (dir == USB_IN) ? in_[ep] : out_[ep];
    endpoint_regs &r = (dir == USB_IN) ? regs_->in[ep] : regs_->out[ep];
    if (!(r.ctl & EPCTL_USBAEP)) return ERR_NOT_READY;
    DEBUG_ASSERT(!e.transfer);

    e.transfer = transfer;
    e.pos = 0;
    if (dir == USB_IN) {
        start_in(ep);
    } else {
        e.overflow = false;
        start_out(ep);
    }
    return NO_ERROR;
}

status_t device::flush(ep_t ep, ep_dir_t dir) {
    if (!valid(ep)) return ERR_INVALID_ARGS;

    AutoSpinLock guard(&lock_);
    if (dir == USB_IN) {
        in_[ep].transfer = nullptr;
        stop_in(ep);
    } else {
        out_[ep].transfer = nullptr;
        stop_out(1u << ep);
    }
    return NO_ERROR;
}

void device::start_in(uint n) {
    endpoint &e = in_[n];
    endpoint_regs &r = regs_->in[n];
    const size_t len = std::min<size_t>(e.transfer->buflen - e.pos,
                                        (n == 0 ? EP0_MAX_PACKETS : MAX_PACKETS) * e.mps);
    const uint32_t packets = len ? (len + e.mps - 1) / e.mps : 1;

    e.round_end = e.pos + len;
    r.tsiz = packets << EPTSIZ_PKTCNT_SHIFT | len;
    r.ctl |= EPCTL_EPENA | EPCTL_CNAK;
    fill_fifo(n);
}

// Push the packets there is room for, and have TXFE ask for the rest. Nothing else may touch the
// core in the middle of a packet, which holding the lock sees to.
void device::fill_fifo(uint n) {
    endpoint &e = in_[n];
    const auto *buf = static_cast<const uint8_t *>(e.transfer->buf);
    reg32 &fifo = regs_->fifo[n][0];

    while (e.pos < e.round_end) {
        size_t len = std::min<size_t>(e.round_end - e.pos, e.mps);
        if ((regs_->in[n].txfsts & 0xffff) < words(len)) {
            regs_->diepempmsk |= 1u << n;
            return;
        }
        while (len > 0) {
            uint32_t word = 0;
            const size_t bytes = std::min(len, sizeof(word));
            if (likely(bytes == sizeof(word))) {
                memcpy(&word, buf + e.pos, sizeof(word));
            } else {
                memcpy(&word, buf + e.pos, bytes);
            }
            fifo = word;
            e.pos += bytes;
            len -= bytes;
        }
    }
    regs_->diepempmsk &= ~(1u << n);
}

void device::start_out(uint n) {
    endpoint &e = out_[n];
    endpoint_regs &r = regs_->out[n];
    // Always whole packets: what the host sends past the end of the buffer is dropped.
    const size_t len = std::min<size_t>(e.transfer->buflen - e.pos,
                                        (n == 0 ? EP0_MAX_PACKETS : MAX_PACKETS) * e.mps);
    const uint32_t packets = len ? (len + e.mps - 1) / e.mps : 1;

    e.round_left = packets * e.mps;
    uint32_t tsiz = packets << EPTSIZ_PKTCNT_SHIFT | packets * words(e.mps) * 4;
    if (n == 0) tsiz |= 3u << EPTSIZ_STUPCNT_SHIFT;
    r.tsiz = tsiz;
    r.ctl |= EPCTL_EPENA | EPCTL_CNAK;
}

void device::drain_rx_fifo() {
    while (regs_->gintsts & GINT_RXFLVL) {
        const uint32_t status = regs_->grxstsp;
        const size_t len = rxsts_bytes(status);
        size_t pos = 0;

        switch (rxsts_status(status)) {
            case RXSTS_SETUP_DATA:
                // If there is more than one, the last one counts.
                DEBUG_ASSERT(len == sizeof(setup_fifo_));
                setup_fifo_[0] = regs_->fifo[0][0];
                setup_fifo_[1] = regs_->fifo[0][0];
                pos = sizeof(setup_fifo_);
                break;
            case RXSTS_SETUP_DONE:
                // This raises STUP. The one after it may get here before that is handled.
                static_assert(sizeof(setup_) == sizeof(setup_fifo_));
                memcpy(&setup_, setup_fifo_, sizeof(setup_));
                break;
            case RXSTS_OUT_DATA: {
                endpoint &e = out_[rxsts_endpoint(status)];
                e.round_left -= std::min(e.round_left, len);
                if (!e.transfer) break;
                const size_t room = std::min(len, e.transfer->buflen - e.pos);
                uint8_t *buf = static_cast<uint8_t *>(e.transfer->buf) + e.pos;
                for (; pos + 4 <= room; pos += 4) {
                    const uint32_t word = regs_->fifo[0][0];
                    memcpy(buf + pos, &word, sizeof(word));
                }
                if (pos < room) {
                    const uint32_t word = regs_->fifo[0][0];
                    memcpy(buf + pos, &word, room - pos);
                    pos += 4;
                }
                e.pos += room;
                if (len > room) e.overflow = true;
                break;
            }
            default: // the ends of things, which raise an interrupt of their own
                break;
        }

        // whatever had no place to go
        for (; pos < len; pos += 4) {
            (void)regs_->fifo[0][0];
        }
    }
}

// -------- stopping --------

void device::flush_tx_fifo(uint32_t n) {
    wait_for([&] { return regs_->grstctl & GRSTCTL_AHBIDL; }, CORE_TIMEOUT_US);
    regs_->grstctl = GRSTCTL_TXFFLSH | n << GRSTCTL_TXFNUM_SHIFT;
    if (!wait_for([&] { return !(regs_->grstctl & GRSTCTL_TXFFLSH); }, CORE_TIMEOUT_US)) {
        dprintf(INFO, "dwc2: tx fifo %u does not flush\n", n);
    }
}

// Disable an in endpoint if it is in the middle of something, and drop what is in its fifo.
void device::stop_in(uint n) {
    endpoint_regs &r = regs_->in[n];

    regs_->diepempmsk &= ~(1u << n);
    if (r.ctl & EPCTL_EPENA) {
        r.ctl |= EPCTL_SNAK;
        wait_for([&] { return r.intr & EPINT_INEPNE; }, CORE_TIMEOUT_US);
        r.ctl |= EPCTL_SNAK | EPCTL_EPDIS;
        if (!wait_for([&] { return !(r.ctl & EPCTL_EPENA); }, CORE_TIMEOUT_US)) {
            dprintf(INFO, "dwc2: in endpoint %u does not stop, ctl %#x\n", n, r.ctl);
        }
        flush_tx_fifo(n);
    }
    r.intr = ~0u;
}

// The same for a set of out endpoints. They can only be disabled while the core refuses data on
// all of them, and it says that it does by way of the rx fifo.
void device::stop_out(uint32_t mask) {
    uint32_t enabled = 0;
    for (uint n = 1; n < num_endpoints_; n++) {
        if ((mask & (1u << n)) && (regs_->out[n].ctl & EPCTL_EPENA)) enabled |= 1u << n;
    }

    if (enabled) {
        regs_->dctl |= DCTL_SGONAK;
        wait_for([&] {
            drain_rx_fifo();
            return regs_->gintsts & GINT_GONAKEFF;
        }, CORE_TIMEOUT_US);

        for (uint n = 1; n < num_endpoints_; n++) {
            if (!(enabled & (1u << n))) continue;
            endpoint_regs &r = regs_->out[n];
            r.ctl |= EPCTL_SNAK | EPCTL_EPDIS;
            if (!wait_for([&] { return !(r.ctl & EPCTL_EPENA); }, CORE_TIMEOUT_US)) {
                dprintf(INFO, "dwc2: out endpoint %u does not stop, ctl %#x\n", n, r.ctl);
            }
        }
        // and out of that state again before anybody else can ask for it
        regs_->dctl |= DCTL_CGONAK;
        wait_for([&] { return !(regs_->gintsts & GINT_GONAKEFF); }, CORE_TIMEOUT_US);
    }

    for (uint n = 1; n < num_endpoints_; n++) {
        if (mask & (1u << n)) regs_->out[n].intr = ~0u;
    }
}

// Back to the state after a bus reset: no endpoints but 0, no address, and every transfer
// returned.
void device::cancel_all() {
    usbc_transfer_t *in[MAX_ENDPOINTS] = {};
    usbc_transfer_t *out[MAX_ENDPOINTS] = {};
    {
        AutoSpinLock guard(&lock_);

        for (uint n = 0; n < num_endpoints_; n++) {
            stop_in(n);
        }
        stop_out(~0u);
        drain_rx_fifo();
        regs_->out[0].intr = ~0u;

        for (uint n = 1; n < num_endpoints_; n++) {
            in[n] = in_[n].transfer;
            out[n] = out_[n].transfer;
            regs_->in[n].ctl = 0;
            regs_->out[n].ctl = 0;
            in_[n].fifo_words = 0;
        }
        for (uint n = 0; n < num_endpoints_; n++) {
            in_[n].transfer = nullptr;
            out_[n].transfer = nullptr;
        }
        control_ = control::idle;
        fifo_used_ = rx_fifo_words_ + EP0_TX_FIFO_WORDS;
        regs_->daintmsk = 1u << 16 | 1u << 0;
        regs_->dcfg &= ~DCFG_DAD_MASK;
    }

    for (uint n = 1; n < num_endpoints_; n++) {
        if (in[n]) complete(n, in[n], 0, ERR_CANCELLED);
        if (out[n]) complete(n, out[n], 0, ERR_CANCELLED);
    }
}

// -------- control transfers --------

void device::arm_setup() {
    regs_->out[0].tsiz = 3u << EPTSIZ_STUPCNT_SHIFT | 1u << EPTSIZ_PKTCNT_SHIFT |
                         3 * sizeof(usb_setup_packet);
}

void device::send_status() {
    control_ = control::status_in;
    control_zlp_ = false;
    ep0_in_ = {};
    in_[0].transfer = &ep0_in_;
    in_[0].pos = 0;
    start_in(0);
}

void device::ep0_ack() {
    AutoSpinLock guard(&lock_);
    switch (control_) {
        case control::setup:
            // Once the stack is done with the request: the ack of SET_CONFIGURATION says that the
            // endpoints are ready.
        case control::data_out:
            control_ack_ = true;
            break;
        case control::wait_ack:
            send_status();
            break;
        default:
            break;
    }
}

void device::ep0_stall() {
    // The core drops the stall by itself when the next SETUP comes in.
    AutoSpinLock guard(&lock_);
    control_ = control::idle;
    regs_->in[0].ctl |= EPCTL_STALL;
    regs_->out[0].ctl |= EPCTL_STALL;
}

void device::ep0_send(const void *buf, size_t len, size_t maxlen) {
    LTRACEF("buf %p len %zu maxlen %zu\n", buf, len, maxlen);

    AutoSpinLock guard(&lock_);
    if (control_ != control::setup) return;
    if (maxlen == 0) {
        // without a data stage, an empty packet is the ack
        control_ack_ = true;
        return;
    }

    // The host knows the data is over when it got all it asked for, or from a short packet. Be
    // ready for its ack of all of it right away: it can come in place of the one for the last
    // packet, if that gets lost.
    control_ = control::data_in;
    ep0_out_ = {};
    out_[0].transfer = &ep0_out_;
    out_[0].pos = 0;
    start_out(0);
    control_zlp_ = len > 0 && len < maxlen && len % EP0_MPS == 0;
    ep0_in_ = {};
    ep0_in_.buf = const_cast<void *>(buf);
    ep0_in_.buflen = std::min(len, maxlen);
    in_[0].transfer = &ep0_in_;
    in_[0].pos = 0;
    start_in(0);
}

void device::ep0_recv(void *buf, size_t len, ep_callback callback) {
    LTRACEF("buf %p len %zu\n", buf, len);

    AutoSpinLock guard(&lock_);
    if (control_ != control::setup) return;

    control_ = control::data_out;
    control_ack_ = false;
    ep0_out_ = {};
    ep0_out_.callback = callback;
    ep0_out_.buf = buf;
    ep0_out_.buflen = len;
    out_[0].transfer = &ep0_out_;
    out_[0].pos = 0;
    out_[0].overflow = false;
    start_out(0);
}

void device::handle_setup() {
    usb_setup_packet setup;
    {
        AutoSpinLock guard(&lock_);
        // The host may have given up on the last request halfway.
        stop_in(0);
        in_[0].transfer = nullptr;
        out_[0].transfer = nullptr;
        control_ = control::setup;
        control_ack_ = false;
        arm_setup();
        setup = setup_;
    }

    LTRACEF("type %#x request %#x value %#x index %#x length %u\n", setup.request_type,
            setup.request, setup.value, setup.index, setup.length);
    usb_callback_args args;
    args.setup = &setup;
    usbc_callback(USB_CB_SETUP_MSG, &args);

    // Refuse what nobody answered, instead of leaving the host to time out on it.
    {
        AutoSpinLock guard(&lock_);
        if (control_ != control::setup) return;
        if (control_ack_) {
            send_status();
            return;
        }
    }
    ep0_stall();
}

// -------- interrupts --------

void device::complete(uint n, usbc_transfer_t *transfer, size_t len, status_t result) {
    LTRACEF("ep %u transfer %p len %zu result %d\n", n, transfer, len, result);
    transfer->bufpos = len;
    transfer->result = result;
    if (transfer->callback) transfer->callback(n, transfer);
    resched_ = true;
}

void device::handle_in(uint n) {
    endpoint &e = in_[n];
    usbc_transfer_t *done;
    {
        AutoSpinLock guard(&lock_);
        const uint32_t intr = regs_->in[n].intr;
        if (!(intr & EPINT_XFRC)) {
            if ((intr & EPINT_TXFE) && (regs_->diepempmsk & (1u << n)) && e.transfer) fill_fifo(n);
            return;
        }
        regs_->in[n].intr = EPINT_XFRC;
        if (!e.transfer) return;

        if (e.pos < e.transfer->buflen || (n == 0 && control_zlp_)) {
            if (e.pos == e.transfer->buflen) control_zlp_ = false;
            start_in(n);
            return;
        }

        done = e.transfer;
        e.transfer = nullptr;
        if (n == 0) {
            control_ = (control_ == control::data_in) ? control::status_out : control::idle;
            return;
        }
    }
    complete(n, done, e.pos, NO_ERROR);
}

void device::handle_out(uint n) {
    endpoint &e = out_[n];
    usbc_transfer_t *done = nullptr;
    size_t len = 0;
    status_t result = NO_ERROR;
    uint32_t intr;
    {
        AutoSpinLock guard(&lock_);
        intr = regs_->out[n].intr;
        regs_->out[n].intr = intr;

        if ((intr & EPINT_XFRC) && e.transfer) {
            if (e.round_left == 0 && e.pos < e.transfer->buflen) {
                start_out(n);
            } else {
                done = e.transfer;
                len = e.pos;
                if (e.overflow) result = ERR_TOO_BIG;
                e.transfer = nullptr;
                if (n == 0) {
                    if (control_ == control::data_out && !(intr & EPINT_STUP)) {
                        control_ = control::wait_ack;
                    } else {
                        // The ack of the data, or the host has moved on to another request.
                        if (control_ == control::data_in) {
                            stop_in(0);
                            in_[0].transfer = nullptr;
                        }
                        control_ = control::idle;
                        done = nullptr;
                    }
                }
            }
        }
    }

    if (done) {
        complete(n, done, len, result);
        if (n == 0 && control_ack_) ep0_ack();
    }
    if (intr & EPINT_STUP) handle_setup();
}

void device::handle_reset() {
    LTRACEF("bus reset\n");
    cancel_all();
    usbc_callback(USB_CB_RESET, nullptr);
    resched_ = true;
}

void device::handle_enumeration_done() {
    AutoSpinLock guard(&lock_);
    highspeed_ = dsts_speed(regs_->dsts) == DSTS_SPEED_HIGH;
    regs_->in[0].ctl = 0; // 64 byte packets
    regs_->dctl |= DCTL_CGINAK;
    arm_setup();
}

bool device::irq() {
    const uint32_t ints = regs_->gintsts & regs_->gintmsk;
    resched_ = false;

    // The others are levels that go away with their cause.
    regs_->gintsts = ints & (GINT_USBRST | GINT_ENUMDNE | GINT_USBSUSP | GINT_WKUP);

    if (ints & GINT_USBSUSP) {
        usbc_callback(USB_CB_SUSPEND, nullptr);
        resched_ = true;
    }
    if (ints & GINT_WKUP) {
        usbc_callback(USB_CB_RESUME, nullptr);
        resched_ = true;
    }
    if (ints & GINT_USBRST) handle_reset();
    if (ints & GINT_ENUMDNE) handle_enumeration_done();

    if (ints & (GINT_RXFLVL | GINT_IEPINT | GINT_OEPINT)) {
        uint32_t pending;
        {
            AutoSpinLock guard(&lock_);
            drain_rx_fifo();
            pending = regs_->daint & regs_->daintmsk;
        }
        // In before out: the end of one control transfer can be pending along with the SETUP of
        // the next one. handle_out() sees to the same in its own direction.
        for (uint n = 0; n < num_endpoints_; n++) {
            if (pending & (1u << n)) handle_in(n);
        }
        for (uint n = 0; n < num_endpoints_; n++) {
            if (pending & (1u << (n + 16))) handle_out(n);
        }
    }

    return resched_;
}

} // namespace
} // namespace dwc2

using dwc2::the_device;

status_t dwc2_device_init(const dwc2_config_t *config) { return the_device.init(*config); }
bool dwc2_device_irq(void) { return the_device.irq(); }

// -------- dev/usbc.h --------

status_t usbc_set_active(bool active) {
    the_device.set_active(active);
    return NO_ERROR;
}

void usbc_set_address(uint8_t address) { the_device.set_address(address); }
bool usbc_is_highspeed(void) { return the_device.is_highspeed(); }

void usbc_ep0_ack(void) { the_device.ep0_ack(); }
void usbc_ep0_stall(void) { the_device.ep0_stall(); }

void usbc_ep0_send(const void *buf, size_t len, size_t maxlen) {
    the_device.ep0_send(buf, len, maxlen);
}

void usbc_ep0_recv(void *buf, size_t len, ep_callback cb) { the_device.ep0_recv(buf, len, cb); }

status_t usbc_setup_endpoint(ep_t ep, ep_dir_t dir, uint width, ep_type_t type) {
    return the_device.setup_endpoint(ep, dir, width, type);
}

status_t usbc_queue_rx(ep_t ep, usbc_transfer_t *transfer) {
    return the_device.queue(ep, USB_OUT, transfer);
}

status_t usbc_queue_tx(ep_t ep, usbc_transfer_t *transfer) {
    return the_device.queue(ep, USB_IN, transfer);
}

status_t usbc_flush_ep(ep_t ep) {
    return the_device.flush(ep & 0x7f, (ep & 0x80) ? USB_IN : USB_OUT);
}
