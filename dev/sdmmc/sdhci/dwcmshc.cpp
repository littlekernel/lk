/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <dev/sdmmc/sdhci/dwcmshc.h>

#include <kernel/thread.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <platform.h>
#include <platform/time.h>
#include <stdio.h>

#include "sdhci.h"

#define LOCAL_TRACE 0

using namespace sdhci_reg;

namespace {

constexpr uint8_t PHY_DELAY_CODE_MAX = 0x7f;
constexpr uint32_t MAX_PHASE_CODE = 0xff;
constexpr int PHASE_RANGE_THRESHOLD = 40;
constexpr lk_time_t DLL_LOCK_TIMEOUT = 1000;

uint16_t pad_config(const dwcmshc_phy_config *cfg, bool rx_1v8, bool pull_up) {
    uint16_t v = 0;
    v |= (rx_1v8 ? 1u : 0u) << DWC_PHY_PAD_RXSEL_SHIFT;
    v |= (pull_up ? 1u : 0u) << DWC_PHY_PAD_WEAKPULL_SHIFT;
    v |= (cfg->txslew_p & 0xf) << DWC_PHY_PAD_TXSLEW_P_SHIFT;
    v |= (cfg->txslew_n & 0xf) << DWC_PHY_PAD_TXSLEW_N_SHIFT;
    return v;
}

} // namespace

void sdhci_dwcmshc_set_delay_code(struct sdhci_host *h, uint8_t code) {
    code &= PHY_DELAY_CODE_MAX;
    h->write8(DWC_PHY_SDCLKDL_CNFG, DWC_PHY_SDCLKDL_CNFG_UPDATE);
    h->write8(DWC_PHY_SDCLKDL_DC, code);
    h->write8(DWC_PHY_SDCLKDL_CNFG, 0);
}

void sdhci_dwcmshc_set_card_is_emmc(struct sdhci_host *h, bool emmc) {
    const uint32_t reg = h->vendor_area() + DWC_EMMC_CTRL;
    uint16_t v = h->read16(reg);
    if (emmc) {
        v |= DWC_EMMC_CTRL_CARD_IS_EMMC;
    } else {
        v &= ~DWC_EMMC_CTRL_CARD_IS_EMMC;
    }
    h->write16(reg, v);
}

void sdhci_dwcmshc_set_enhanced_strobe(struct sdhci_host *h, bool on) {
    const uint32_t reg = h->vendor_area() + DWC_EMMC_CTRL;
    uint16_t v = h->read16(reg);
    if (on) {
        v |= DWC_EMMC_CTRL_ENH_STROBE;
    } else {
        v &= ~DWC_EMMC_CTRL_ENH_STROBE;
    }
    h->write16(reg, v);
}

void sdhci_dwcmshc_phy_config(struct sdhci_host *h, const struct dwcmshc_phy_config *cfg) {
    const uint32_t drive = ((uint32_t)(cfg->pad_sp & 0xf) << DWC_PHY_CNFG_PAD_SP_SHIFT) |
                           ((uint32_t)(cfg->pad_sn & 0xf) << DWC_PHY_CNFG_PAD_SN_SHIFT);

    // hold the PHY in reset while the pads are configured
    h->write32(DWC_PHY_CNFG, drive);

    const uint16_t sig = pad_config(cfg, cfg->rx_1v8, true);
    h->write16(DWC_PHY_CMDPAD_CNFG, sig);
    h->write16(DWC_PHY_DATPAD_CNFG, sig);
    h->write16(DWC_PHY_RSTNPAD_CNFG, sig);
    h->write16(DWC_PHY_CLKPAD_CNFG, pad_config(cfg, false, false));
    if (cfg->strobe_pad) {
        h->write16(DWC_PHY_STBPAD_CNFG, pad_config(cfg, cfg->rx_1v8, false));
    }

    thread_sleep(3);
    h->write32(DWC_PHY_CNFG, drive | DWC_PHY_CNFG_RSTN);
    sdhci_dwcmshc_set_delay_code(h, cfg->delay_code);
}

status_t sdhci_dwcmshc_tune_delay_code(struct sdhci_host *h, uint8_t opcode, uint8_t fallback) {
    int first = -1, last = -1;
    for (int code = 0; code <= PHY_DELAY_CODE_MAX; code++) {
        sdhci_dwcmshc_set_delay_code(h, code);
        status_t err = h->send_tuning(opcode);
        if (err != NO_ERROR) {
            spin(200);
            if (first >= 0) {
                break;
            }
        } else if (first < 0) {
            first = code;
        } else {
            last = code;
        }
    }
    if (first < 0) {
        printf("sdhci: %s: delay code tuning found no window\n", h->name());
        sdhci_dwcmshc_set_delay_code(h, fallback);
        return ERR_IO;
    }
    if (last < 0) {
        last = first;
    }
    const uint8_t code = (first + last) / 2;
    LTRACEF("%s: delay code window %d..%d, using %u\n", h->name(), first, last, code);
    sdhci_dwcmshc_set_delay_code(h, code);
    return NO_ERROR;
}

status_t sdhci_dwcmshc_tune_phase_code(struct sdhci_host *h, uint8_t opcode, bool emmc) {
    const uint32_t at_stat = h->vendor_area() + DWC_AT_STAT;
    int best_code = -1, best_range = -1;
    int first = -1, last = -1;

    for (uint32_t code = 0; code <= MAX_PHASE_CODE; code++) {
        h->write32(at_stat, code);
        status_t err = h->send_tuning(opcode);
        h->reset_lines(true, true);

        if (err == NO_ERROR) {
            if (first < 0) {
                first = code;
            }
            last = code;
            if (code == MAX_PHASE_CODE && !emmc && last - first > best_range) {
                best_range = last - first;
                best_code = (first + last) / 2;
            }
            continue;
        }

        if (first < 0) {
            continue;
        }
        if (emmc) {
            // the first window is the one
            break;
        }
        if (last - first > best_range) {
            best_range = last - first;
            best_code = (first + last) / 2;
            if (best_range > PHASE_RANGE_THRESHOLD) {
                break;
            }
        }
        first = -1;
        last = -1;
    }

    if (emmc && first >= 0) {
        best_code = (first + last) / 2;
        best_range = last - first;
    }
    if (best_code < 0) {
        printf("sdhci: %s: phase code tuning found no window\n", h->name());
        h->write32(at_stat, 0);
        return ERR_IO;
    }
    LTRACEF("%s: phase code window of %d, using %d\n", h->name(), best_range, best_code);
    h->write32(at_stat, best_code);

    if (!emmc) {
        status_t err = h->send_tuning(opcode);
        h->reset_lines(true, true);
        if (err != NO_ERROR) {
            printf("sdhci: %s: phase code %d failed verification\n", h->name(), best_code);
            return err;
        }
    }
    return NO_ERROR;
}

status_t sdhci_dwcmshc_execute_tuning(struct sdhci_host *h, uint8_t opcode, uint8_t delay_fallback) {
    const uint32_t at_ctrl = h->vendor_area() + DWC_AT_CTRL;
    const uint32_t at_stat = h->vendor_area() + DWC_AT_STAT;

    uint16_t hc2 = h->read16(HOST_CONTROL2);
    hc2 &= ~HC2_SAMPLING_CLOCK_SELECT;
    h->write16(HOST_CONTROL2, hc2);

    uint32_t ctrl = h->read32(at_ctrl);
    ctrl |= DWC_AT_CTRL_SW_TUNE_EN;
    h->write32(at_ctrl, ctrl);
    h->write32(at_stat, 0);

    if (h->is_emmc()) {
        status_t err = sdhci_dwcmshc_tune_delay_code(h, opcode, delay_fallback);
        if (err != NO_ERROR) {
            return err;
        }
    }
    return sdhci_dwcmshc_tune_phase_code(h, opcode, h->is_emmc());
}

status_t sdhci_dwcmshc_hs400_dll_lock(struct sdhci_host *h) {
    const uint32_t at_ctrl = h->vendor_area() + DWC_AT_CTRL;

    // a DLL that is already running flags an error when reprogrammed: start from off
    h->write8(DWC_PHY_DLL_CTRL, 0);
    spin(10);

    uint32_t ctrl = h->read32(at_ctrl);
    ctrl &= ~(3u << DWC_AT_CTRL_POST_CHANGE_DLY_SHIFT);
    ctrl |= 2u << DWC_AT_CTRL_POST_CHANGE_DLY_SHIFT;  // 2 cycle latency
    h->write32(at_ctrl, ctrl);

    h->write8(DWC_PHY_DLL_CNFG1, (2u << 4) | 0x3);  // slave update delay 2, wait cycle 3
    h->write8(DWC_PHY_DLL_CNFG2, 0x02);             // jump step
    h->write8(DWC_PHY_DLLDL_CNFG, 3u << 5);         // slave delay line input select
    h->write8(DWC_PHY_DLL_OFFST, 0x00);
    h->write16(DWC_PHY_DLLBT_CNFG, 0xffff);         // revalidation timer
    h->write8(DWC_PHY_DLL_CTRL, DWC_PHY_DLL_CTRL_EN);
    spin(100);

    const lk_time_t start = current_time();
    uint8_t status;
    while (!((status = h->read8(DWC_PHY_DLL_STATUS)) & DWC_PHY_DLL_STATUS_LOCK)) {
        if (current_time() - start > DLL_LOCK_TIMEOUT) {
            printf("sdhci: %s: DLL lock timeout (status %#x)\n", h->name(), status);
            return ERR_TIMED_OUT;
        }
        spin(100);
    }
    if (status & DWC_PHY_DLL_STATUS_ERROR) {
        printf("sdhci: %s: DLL lock error (status %#x)\n", h->name(), status);
        return ERR_IO;
    }
    return NO_ERROR;
}
