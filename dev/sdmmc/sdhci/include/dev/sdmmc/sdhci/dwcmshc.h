/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <dev/sdmmc/sdhci.h>
#include <stdbool.h>
#include <stdint.h>

// Helpers for the Synopsys DesignWare DWC_mshc flavour of SDHCI: the vendor register
// area, its PHY with per pad drive configuration and delay lines, the software managed
// phase code tuning and the HS400 DLL. Platform hooks call these from post_reset,
// set_timing and execute_tuning.

__BEGIN_CDECLS

struct dwcmshc_phy_config {
    uint8_t pad_sp;        // PHY_CNFG PMOS drive strength [19:16]
    uint8_t pad_sn;        // PHY_CNFG NMOS drive strength [23:20]
    uint8_t txslew_p;      // pad TXSLEW_CTRL_P
    uint8_t txslew_n;      // pad TXSLEW_CTRL_N
    uint8_t delay_code;    // SDCLKDL_DC clock output delay line
    bool rx_1v8;           // pad receivers at 1.8V levels
    bool strobe_pad;       // configure the data strobe pad (eMMC)
};

// PHY reset with pad configuration, then the delay code (Linux sdhci_eic7700_config_phy).
void sdhci_dwcmshc_phy_config(struct sdhci_host *h, const struct dwcmshc_phy_config *cfg);
void sdhci_dwcmshc_set_delay_code(struct sdhci_host *h, uint8_t code);
void sdhci_dwcmshc_set_card_is_emmc(struct sdhci_host *h, bool emmc);
void sdhci_dwcmshc_set_enhanced_strobe(struct sdhci_host *h, bool on);

// Sweep the clock delay code 0..0x7f with tuning blocks and settle on the middle of the
// first passing window; fallback is programmed if none passes.
status_t sdhci_dwcmshc_tune_delay_code(struct sdhci_host *h, uint8_t opcode, uint8_t fallback);
// Sweep the sample phase code 0..255 through AT_STAT and settle on the widest passing
// window (eMMC stops at the first window).
status_t sdhci_dwcmshc_tune_phase_code(struct sdhci_host *h, uint8_t opcode, bool emmc);
// The full software tuning as Linux does it for the EIC7700: delay code sweep on eMMC,
// then the phase code sweep.
status_t sdhci_dwcmshc_execute_tuning(struct sdhci_host *h, uint8_t opcode, uint8_t delay_fallback);
// Lock the DLL for HS400 at 200 MHz.
status_t sdhci_dwcmshc_hs400_dll_lock(struct sdhci_host *h);

__END_CDECLS
