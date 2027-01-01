/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

// Registers of the DesignWare USB 2.0 OTG core, under the names Synopsys gives them. The best
// public description is the OTG_FS/OTG_HS chapter of the stm32 reference manuals (RM0385 chapter
// 37), which puts OTG_ in front of them and renames some of the bits.

namespace dwc2 {

using reg32 = volatile uint32_t;

// One direction of one endpoint. The layout is the same for both.
struct endpoint_regs {
    reg32 ctl;
    uint32_t reserved_04;
    reg32 intr;
    uint32_t reserved_0c;
    reg32 tsiz;
    reg32 dma;
    reg32 txfsts; // in only
    uint32_t reserved_1c;
};

struct core_regs {
    // global
    reg32 gotgctl;
    reg32 gotgint;
    reg32 gahbcfg;
    reg32 gusbcfg;
    reg32 grstctl;
    reg32 gintsts;
    reg32 gintmsk;
    reg32 grxstsr;
    reg32 grxstsp;
    reg32 grxfsiz;
    reg32 gnptxfsiz; // in device mode the fifo of endpoint 0
    reg32 gnptxsts;
    uint32_t reserved_030[2];
    reg32 ggpio; // up to the chip: GCCFG on an stm32
    reg32 guid;
    reg32 gsnpsid;
    reg32 ghwcfg[4];
    reg32 glpmcfg;
    uint32_t reserved_058[42];
    reg32 hptxfsiz;
    reg32 dieptxf[15]; // endpoint 1 and up
    uint32_t reserved_140[432];

    // device mode
    reg32 dcfg;
    reg32 dctl;
    reg32 dsts;
    uint32_t reserved_80c;
    reg32 diepmsk;
    reg32 doepmsk;
    reg32 daint;
    reg32 daintmsk;
    uint32_t reserved_820[5];
    reg32 diepempmsk;
    uint32_t reserved_838[50];
    endpoint_regs in[16];
    endpoint_regs out[16];
    uint32_t reserved_d00[64];

    reg32 pcgctl;
    uint32_t reserved_e04[127];

    // A page for each endpoint: writes push into its tx fifo, and reads of any of them pop the
    // one rx fifo.
    reg32 fifo[16][1024];
};

static_assert(offsetof(core_regs, gsnpsid) == 0x40);
static_assert(offsetof(core_regs, hptxfsiz) == 0x100);
static_assert(offsetof(core_regs, dcfg) == 0x800);
static_assert(offsetof(core_regs, diepempmsk) == 0x834);
static_assert(offsetof(core_regs, in) == 0x900);
static_assert(offsetof(core_regs, out) == 0xb00);
static_assert(offsetof(core_regs, pcgctl) == 0xe00);
static_assert(offsetof(core_regs, fifo) == 0x1000);

constexpr uint32_t GOTGCTL_BVALOEN = 1u << 6;
constexpr uint32_t GOTGCTL_BVALOVAL = 1u << 7;

constexpr uint32_t GAHBCFG_GINT = 1u << 0;

constexpr uint32_t GUSBCFG_PHYSEL = 1u << 6;
constexpr uint32_t GUSBCFG_TRDT_SHIFT = 10;
constexpr uint32_t GUSBCFG_TRDT_MASK = 0xfu << GUSBCFG_TRDT_SHIFT;
constexpr uint32_t GUSBCFG_FHMOD = 1u << 29;
constexpr uint32_t GUSBCFG_FDMOD = 1u << 30;

constexpr uint32_t GRSTCTL_CSRST = 1u << 0;
constexpr uint32_t GRSTCTL_RXFFLSH = 1u << 4;
constexpr uint32_t GRSTCTL_TXFFLSH = 1u << 5;
constexpr uint32_t GRSTCTL_TXFNUM_SHIFT = 6;
constexpr uint32_t GRSTCTL_TXFNUM_ALL = 0x10;
constexpr uint32_t GRSTCTL_AHBIDL = 1u << 31;

// GINTSTS and GINTMSK
constexpr uint32_t GINT_CMOD = 1u << 0; // not an interrupt: set in host mode
constexpr uint32_t GINT_RXFLVL = 1u << 4;
constexpr uint32_t GINT_GONAKEFF = 1u << 7;
constexpr uint32_t GINT_USBSUSP = 1u << 11;
constexpr uint32_t GINT_USBRST = 1u << 12;
constexpr uint32_t GINT_ENUMDNE = 1u << 13;
constexpr uint32_t GINT_IEPINT = 1u << 18;
constexpr uint32_t GINT_OEPINT = 1u << 19;
constexpr uint32_t GINT_WKUP = 1u << 31;

// GRXSTSP
constexpr uint32_t rxsts_endpoint(uint32_t v) { return v & 0xf; }
constexpr uint32_t rxsts_bytes(uint32_t v) { return (v >> 4) & 0x7ff; }
constexpr uint32_t rxsts_status(uint32_t v) { return (v >> 17) & 0xf; }
constexpr uint32_t RXSTS_OUT_DATA = 2;
constexpr uint32_t RXSTS_SETUP_DONE = 4;
constexpr uint32_t RXSTS_SETUP_DATA = 6;

constexpr uint32_t DCFG_DSPD_FS_PHY = 3u << 0; // full speed on the full speed phy
constexpr uint32_t DCFG_DAD_SHIFT = 4;
constexpr uint32_t DCFG_DAD_MASK = 0x7fu << DCFG_DAD_SHIFT;

constexpr uint32_t DCTL_RWUSIG = 1u << 0;
constexpr uint32_t DCTL_SDIS = 1u << 1;
constexpr uint32_t DCTL_CGINAK = 1u << 8;
constexpr uint32_t DCTL_SGONAK = 1u << 9;
constexpr uint32_t DCTL_CGONAK = 1u << 10;

constexpr uint32_t dsts_speed(uint32_t v) { return (v >> 1) & 0x3; }
constexpr uint32_t DSTS_SPEED_HIGH = 0;

// endpoint ctl
constexpr uint32_t EPCTL_USBAEP = 1u << 15;
constexpr uint32_t EPCTL_TYPE_SHIFT = 18; // encoded as in an endpoint descriptor
constexpr uint32_t EPCTL_STALL = 1u << 21;
constexpr uint32_t EPCTL_TXFNUM_SHIFT = 22;
constexpr uint32_t EPCTL_CNAK = 1u << 26;
constexpr uint32_t EPCTL_SNAK = 1u << 27;
constexpr uint32_t EPCTL_SD0PID = 1u << 28;
constexpr uint32_t EPCTL_EPDIS = 1u << 30;
constexpr uint32_t EPCTL_EPENA = 1u << 31;

// endpoint intr
constexpr uint32_t EPINT_XFRC = 1u << 0;
constexpr uint32_t EPINT_STUP = 1u << 3;   // out only
constexpr uint32_t EPINT_INEPNE = 1u << 6; // in only
constexpr uint32_t EPINT_TXFE = 1u << 7;   // in only

// endpoint tsiz
constexpr uint32_t EPTSIZ_PKTCNT_SHIFT = 19;
constexpr uint32_t EPTSIZ_STUPCNT_SHIFT = 29;

} // namespace dwc2
