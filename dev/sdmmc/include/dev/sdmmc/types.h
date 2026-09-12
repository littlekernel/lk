/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

// Bus parameters shared by the sdmmc core, the host drivers and the C platform hooks
// that sit under them.

// Bus timing mode. Numbered so C code can switch on it.
enum sdmmc_timing {
    SDMMC_TIMING_LEGACY = 0,   // default speed: SD <= 25 MHz, MMC <= 26 MHz
    SDMMC_TIMING_MMC_HS,       // MMC high speed, <= 52 MHz
    SDMMC_TIMING_SD_HS,        // SD high speed, <= 50 MHz
    SDMMC_TIMING_UHS_SDR12,    // UHS-I, 1.8V signalling from here on
    SDMMC_TIMING_UHS_SDR25,
    SDMMC_TIMING_UHS_SDR50,
    SDMMC_TIMING_UHS_SDR104,
    SDMMC_TIMING_UHS_DDR50,
    SDMMC_TIMING_MMC_DDR52,    // MMC dual data rate, <= 52 MHz
    SDMMC_TIMING_MMC_HS200,    // 200 MHz SDR, needs tuning
    SDMMC_TIMING_MMC_HS400,    // 200 MHz DDR, data strobe
    SDMMC_TIMING_MMC_HS400ES,  // HS400 with enhanced strobe, no tuning
    SDMMC_TIMING_COUNT,
};

enum sdmmc_bus_width {
    SDMMC_BUS_WIDTH_1 = 0,
    SDMMC_BUS_WIDTH_4 = 1,
    SDMMC_BUS_WIDTH_8 = 2,
};

enum sdmmc_signal_voltage {
    SDMMC_SIGNAL_3V3 = 0,
    SDMMC_SIGNAL_1V8 = 1,
    SDMMC_SIGNAL_1V2 = 2,
};

#ifdef __cplusplus
extern "C" {
#endif

const char *sdmmc_timing_name(enum sdmmc_timing t);

#ifdef __cplusplus
}
#endif
