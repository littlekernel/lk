/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <dev/sdmmc/sdhci.h>
#include <dev/sdmmc/sdhci/dwcmshc.h>
#include <kernel/thread.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/init.h>
#include <lk/reg.h>
#include <lk/trace.h>
#include <platform/eic7700.h>
#include <platform/time.h>
#include <stdio.h>

#define LOCAL_TRACE 0

// The two DWC_mshc controllers with something attached: mshc0 with the eMMC soldered
// to the SOM and mshc1 with the microSD slot. The generic SDHCI driver does the work;
// this file owns the SoC side of it: the SYSCRG resets and core clock, the HSP
// handshake registers, and the PHY pad and delay line settings that Linux carries in
// the device tree (drive impedance and delay_code from the P550 DT, pad slew and the
// tuning procedure from the mainline dwcmshc driver).

// Bits a build can add to both controllers' flags, e.g. SDHCI_FLAG_POLL | SDHCI_FLAG_NO_DMA
// for a first bring-up, via EXTERNAL_DEFINES.
#ifndef EIC7700_MSHC_EXTRA_FLAGS
#define EIC7700_MSHC_EXTRA_FLAGS 0
#endif

struct eic7700_mshc {
    unsigned index;             // 0 = eMMC, 1 = SD slot
    uint32_t reset_bits;        // in SYSCRG_HSPDMA_RST_CTRL, active low
    struct dwcmshc_phy_config phy;
};

// PHY_CNFG PAD_SP/PAD_SN codes for the drive impedances the P550 DT asks for
#define PHY_PAD_DRIVE_33_OHM 0xe
#define PHY_PAD_DRIVE_50_OHM 0x8
#define PHY_PAD_TXSLEW 0x2

static struct eic7700_mshc mshc_emmc = {
    .index = 0,
    .reset_bits = SYSCRG_HSP_EMMC_ARSTN | SYSCRG_HSP_EMMC_PRSTN | SYSCRG_MSHC_TXRX_RSTN(0) |
                  SYSCRG_MSHC_PHY_RSTN(0),
    .phy = {
        .pad_sp = PHY_PAD_DRIVE_50_OHM,
        .pad_sn = PHY_PAD_DRIVE_50_OHM,
        .txslew_p = PHY_PAD_TXSLEW,
        .txslew_n = PHY_PAD_TXSLEW,
        .delay_code = 0x17,
        .rx_1v8 = true,
        .strobe_pad = true,
    },
};

static struct eic7700_mshc mshc_sd = {
    .index = 1,
    .reset_bits = SYSCRG_HSP_SD0_ARSTN | SYSCRG_HSP_SD0_PRSTN | SYSCRG_MSHC_TXRX_RSTN(1) |
                  SYSCRG_MSHC_PHY_RSTN(1),
    .phy = {
        .pad_sp = PHY_PAD_DRIVE_33_OHM,
        .pad_sn = PHY_PAD_DRIVE_33_OHM,
        .txslew_p = PHY_PAD_TXSLEW,
        .txslew_n = PHY_PAD_TXSLEW,
        .delay_code = 0x29,
        .rx_1v8 = true,
        .strobe_pad = false,
    },
};

static inline uint32_t syscrg_read(uint32_t off) {
    return mmio_read32(REG32(SYSCRG_BASE_VIRT + off));
}

static inline void syscrg_write(uint32_t off, uint32_t val) {
    mmio_write32(REG32(SYSCRG_BASE_VIRT + off), val);
}

static inline void hsp_write(uint32_t off, uint32_t val) {
    mmio_write32(REG32(HSP_CSR_BASE_VIRT + off), val);
}

static inline uint32_t hsp_read(uint32_t off) {
    return mmio_read32(REG32(HSP_CSR_BASE_VIRT + off));
}

// Run the core clock at root / div, gating it around the change.
static uint32_t mshc_program_core_clock(const struct eic7700_mshc *m, uint32_t hz) {
    uint32_t root = SYSCRG_MSHC_ROOT0_HZ;
    uint32_t sel = 0;
    if (hz > SYSCRG_MSHC_ROOT0_HZ / 2) {
        // only the 416 MHz root reaches the 208 MHz of SDR104
        root = SYSCRG_MSHC_ROOT1_HZ;
        sel = SYSCRG_MSHC_CORECLK_SEL_416M;
    }
    uint32_t div = (root + hz - 1) / hz;
    if (div < 1) {
        div = 1;
    }
    if (div > 0xfff) {
        div = 0xfff;
    }

    const uint32_t off = SYSCRG_MSHC_CORECLK_CTRL(m->index);
    uint32_t val = syscrg_read(off) & ~SYSCRG_MSHC_CORECLK_EN;
    syscrg_write(off, val);
    val = (div << SYSCRG_MSHC_CORECLK_DIV_SHIFT) | sel;
    syscrg_write(off, val);
    syscrg_write(off, val | SYSCRG_MSHC_CORECLK_EN);

    LTRACEF("mshc%u: core clock %u Hz requested, root %u div %u -> %u Hz\n", m->index, hz, root,
            div, root / div);
    return root / div;
}

static status_t mshc_init(struct sdhci_host *h, void *cookie) {
    struct eic7700_mshc *m = cookie;

    dprintf(INFO, "mshc%u: before init: coreclk %#x rst %#x hsp int %#x pwr %#x clksel %#x\n",
            m->index, syscrg_read(SYSCRG_MSHC_CORECLK_CTRL(m->index)),
            syscrg_read(SYSCRG_HSPDMA_RST_CTRL), hsp_read(HSP_MSHC_INT_STATUS(m->index)),
            hsp_read(HSP_MSHC_PWR_CTRL(m->index)), hsp_read(HSP_MSHC_CLK_SEL(m->index)));
    dprintf(INFO, "mshc%u: sdhci pstate %#x hc1 %#x pwr %#x clk %#x hc2 %#x\n", m->index,
            sdhci_read32(h, 0x24), sdhci_read8(h, 0x28), sdhci_read8(h, 0x29), sdhci_read16(h, 0x2c),
            sdhci_read16(h, 0x3e));

    // pulse the block's resets: they are active low
    uint32_t rst = syscrg_read(SYSCRG_HSPDMA_RST_CTRL);
    syscrg_write(SYSCRG_HSPDMA_RST_CTRL, rst & ~m->reset_bits);
    spin(2000);
    syscrg_write(SYSCRG_HSPDMA_RST_CTRL, rst | m->reset_bits);
    spin(100);

    // a slow core clock for identification; the driver asks for more later
    mshc_program_core_clock(m, 400000);

    // tell the controller its clocks and the regulator are stable
    hsp_write(HSP_MSHC_INT_STATUS(m->index), (1u << 28) | (1u << 16) | (1u << 8) | (1u << 0));
    hsp_write(HSP_MSHC_PWR_CTRL(m->index), 1u << 0);

    return NO_ERROR;
}

static void mshc_post_reset(struct sdhci_host *h, void *cookie) {
    struct eic7700_mshc *m = cookie;
    if (m->index == 0) {
        sdhci_dwcmshc_set_card_is_emmc(h, true);
    }
    sdhci_dwcmshc_phy_config(h, &m->phy);
}

static uint32_t mshc_set_base_clock(struct sdhci_host *h, void *cookie, uint32_t hz) {
    return mshc_program_core_clock(cookie, hz);
}

static status_t mshc_set_timing(struct sdhci_host *h, void *cookie, enum sdmmc_timing t, uint32_t hz) {
    if ((t == SDMMC_TIMING_MMC_HS400 || t == SDMMC_TIMING_MMC_HS400ES) && hz >= 190000000) {
        return sdhci_dwcmshc_hs400_dll_lock(h);
    }
    return NO_ERROR;
}

static status_t mshc_execute_tuning(struct sdhci_host *h, void *cookie, uint8_t opcode) {
    struct eic7700_mshc *m = cookie;
    return sdhci_dwcmshc_execute_tuning(h, opcode, m->phy.delay_code);
}

static const struct sdhci_platform_ops mshc_ops = {
    .init = mshc_init,
    .post_reset = mshc_post_reset,
    .set_base_clock = mshc_set_base_clock,
    .set_timing = mshc_set_timing,
    .execute_tuning = mshc_execute_tuning,
};

static const struct sdhci_config emmc_config = {
    .regs = MSHC_BASE_VIRT(0),
    .irq = IRQ_MSHC0,
    .name = "mmc0",
    .flags = SDHCI_FLAG_EMMC | SDHCI_FLAG_FIXED_1V8 | SDHCI_FLAG_DWC_MSHC | SDHCI_FLAG_HS400ES |
             SDHCI_FLAG_NONCOHERENT_DMA | EIC7700_MSHC_EXTRA_FLAGS,
    .quirks = SDHCI_QUIRK_CAP_CLOCK_BASE_BROKEN | SDHCI_QUIRK_BROKEN_TIMEOUT_VAL,
    .max_clock_hz = 200000000,
    .dma_align = CCACHE_LINE_SIZE,
    .ops = &mshc_ops,
    .cookie = &mshc_emmc,
};

static const struct sdhci_config sd_config = {
    .regs = MSHC_BASE_VIRT(1),
    .irq = IRQ_MSHC1,
    .name = "sd0",
    // the slot's VDD is not switched, so a card at 1.8V stays there across a re-probe
    .flags = SDHCI_FLAG_SD_ONLY | SDHCI_FLAG_DWC_MSHC | SDHCI_FLAG_NO_POWER_CYCLE |
             SDHCI_FLAG_NONCOHERENT_DMA | EIC7700_MSHC_EXTRA_FLAGS,
    .quirks = SDHCI_QUIRK_CAP_CLOCK_BASE_BROKEN | SDHCI_QUIRK_BROKEN_TIMEOUT_VAL,
    .max_clock_hz = 208000000,
    .dma_align = CCACHE_LINE_SIZE,
    .ops = &mshc_ops,
    .cookie = &mshc_sd,
};

static void eic7700_mmc_init(uint level) {
    status_t err = sdhci_create(&sd_config, NULL);
    if (err != NO_ERROR) {
        printf("eic7700: sd controller failed to initialize (%d)\n", err);
    }
    err = sdhci_create(&emmc_config, NULL);
    if (err != NO_ERROR) {
        printf("eic7700: emmc controller failed to initialize (%d)\n", err);
    }
}

LK_INIT_HOOK(eic7700_mmc, &eic7700_mmc_init, LK_INIT_LEVEL_PLATFORM + 1);
