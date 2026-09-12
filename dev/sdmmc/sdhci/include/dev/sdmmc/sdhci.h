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
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

// Generic SD Host Controller (SDHCI 2.00 .. 4.20) driver. Platform code supplies the
// register window, the interrupt and a table of hooks for what the standard leaves to
// the vendor (clock tree, PHY, tuning); the driver registers itself with the sdmmc
// core, which identifies the card and publishes it through lib/bio.
//
//     static const struct sdhci_config sd_config = {
//         .regs = MSHC1_BASE_VIRT,
//         .irq = IRQ_MSHC1,
//         .name = "sd0",
//         .flags = SDHCI_FLAG_SD_ONLY | SDHCI_FLAG_DWC_MSHC,
//         .quirks = SDHCI_QUIRK_CAP_CLOCK_BASE_BROKEN | SDHCI_QUIRK_BROKEN_TIMEOUT_VAL,
//         .max_clock_hz = 208000000,
//         .ops = &my_mshc_ops,
//         .cookie = &sd_private,
//     };
//
//     static void platform_sdhci_init(uint level) {
//         sdhci_create(&sd_config, NULL);
//     }
//     LK_INIT_HOOK(platform_sdhci, platform_sdhci_init, LK_INIT_LEVEL_PLATFORM + 1);
//
// The hooks are optional. A vendor hook that needs to touch the controller's own
// registers, the PHY block or issue a tuning command uses the sdhci_* helpers below.

__BEGIN_CDECLS

struct sdhci_host;

// sdhci_config.flags
#define SDHCI_FLAG_EMMC       (1u << 0)  // soldered eMMC: non removable, no SD probe, 8 bit ok
#define SDHCI_FLAG_SD_ONLY    (1u << 1)  // removable SD slot: no MMC probe
#define SDHCI_FLAG_FIXED_1V8  (1u << 2)  // I/O lines wired at 1.8V, never switch
#define SDHCI_FLAG_NO_1V8     (1u << 3)  // never use 1.8V signalling (no UHS/HS200/HS400)
#define SDHCI_FLAG_NO_DMA     (1u << 4)  // programmed I/O only
#define SDHCI_FLAG_NO_8BIT    (1u << 5)  // only 4 data lines wired
#define SDHCI_FLAG_DWC_MSHC   (1u << 6)  // Synopsys DWC_mshc: vendor area, HS400 mode 7, 128M boundary
#define SDHCI_FLAG_HS400ES    (1u << 7)  // strobe line wired for HS400 enhanced strobe
#define SDHCI_FLAG_POLL       (1u << 8)  // no interrupt: poll the status register
#define SDHCI_FLAG_IRQ_MSI    (1u << 9)  // irq is an MSI vector (PCI)
#define SDHCI_FLAG_NO_CD      (1u << 10) // card detect not wired: assume a card is present
#define SDHCI_FLAG_NO_POWER_CYCLE (1u << 12) // the bus power bit does not cut the slot's VDD, so a
                                             // card keeps its 1.8V signalling across a re-probe
#define SDHCI_FLAG_NONCOHERENT_DMA (1u << 11) // the controller does not snoop the cpu caches:
                                             // the driver flushes around every transfer and
                                             // only DMAs buffers aligned to dma_align

// sdhci_config.quirks
#define SDHCI_QUIRK_CAP_CLOCK_BASE_BROKEN (1u << 0)  // CAPABILITIES base clock is wrong
#define SDHCI_QUIRK_BROKEN_TIMEOUT_VAL    (1u << 1)  // always use the largest data timeout
#define SDHCI_QUIRK_CLOCK_DIV_ZERO_BROKEN (1u << 2)  // never run the SD clock undivided
#define SDHCI_QUIRK_NO_HISPD_BIT          (1u << 3)  // don't set HOST_CONTROL1.HIGH_SPEED
#define SDHCI_QUIRK_NO_64BIT_DMA          (1u << 4)  // ignore the 64 bit capability bits
#define SDHCI_QUIRK_NO_V4_MODE            (1u << 5)  // don't enable host version 4 mode

struct sdhci_platform_ops {
    // Before the first controller reset: releases resets, ungates clocks, syscon setup.
    status_t (*init)(struct sdhci_host *h, void *cookie);

    // After every full controller reset, which on some parts also clears PHY state.
    void (*post_reset)(struct sdhci_host *h, void *cookie);

    // Change the clock feeding the controller to no more than hz and return what it
    // became. The driver then divides that down to hz. NULL = fixed base clock.
    uint32_t (*set_base_clock)(struct sdhci_host *h, void *cookie, uint32_t hz);

    // After the driver has programmed a new timing and clock, with the SD clock running: per
    // mode PHY delays, DLL locking. An error makes the core give up on the timing.
    status_t (*set_timing)(struct sdhci_host *h, void *cookie, enum sdmmc_timing t, uint32_t hz);

    // Replace the standard execute tuning loop. NULL = standard.
    status_t (*execute_tuning)(struct sdhci_host *h, void *cookie, uint8_t opcode);
};

struct sdhci_config {
    uintptr_t regs;            // virtual address of the register block
    unsigned irq;
    const char *name;          // bio device name, e.g. "sd0"
    uint32_t flags;            // SDHCI_FLAG_*
    uint32_t quirks;           // SDHCI_QUIRK_*
    uint32_t base_clock_hz;    // 0 = from CAPABILITIES (unless CAP_CLOCK_BASE_BROKEN)
    uint32_t max_clock_hz;     // 0 = the base clock
    uint32_t max_request_bytes; // 0 = 256 KiB
    uint32_t dma_align;        // buffer alignment and size granule for DMA, 0 = 4; a cache
                               // line for SDHCI_FLAG_NONCOHERENT_DMA
    const struct sdhci_platform_ops *ops;  // may be NULL
    void *cookie;
};

// Bring up a controller and hand it to the sdmmc core. Blocks for the card probe.
status_t sdhci_create(const struct sdhci_config *config, struct sdhci_host **out);

// Register access for platform hooks; off is a byte offset into the register block.
uint8_t sdhci_read8(struct sdhci_host *h, uint32_t off);
uint16_t sdhci_read16(struct sdhci_host *h, uint32_t off);
uint32_t sdhci_read32(struct sdhci_host *h, uint32_t off);
void sdhci_write8(struct sdhci_host *h, uint32_t off, uint8_t val);
void sdhci_write16(struct sdhci_host *h, uint32_t off, uint16_t val);
void sdhci_write32(struct sdhci_host *h, uint32_t off, uint32_t val);

// Send one tuning block (CMD19 or CMD21) at the current bus width and compare it with
// the expected pattern; resets the command and data lines on failure. One step of a
// software managed tuning sweep.
status_t sdhci_send_tuning(struct sdhci_host *h, uint8_t opcode);
void sdhci_reset_lines(struct sdhci_host *h, bool cmd, bool dat);

uint8_t sdhci_version(struct sdhci_host *h);  // HOST_VERSION [7:0]: 1 = 2.00, 2 = 3.00, 5 = 4.20
bool sdhci_is_emmc(struct sdhci_host *h);
enum sdmmc_bus_width sdhci_bus_width(struct sdhci_host *h);
void sdhci_dump_regs(struct sdhci_host *h);

__END_CDECLS
