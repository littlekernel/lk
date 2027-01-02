/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>
#include <sys/types.h>

__BEGIN_CDECLS

/* Bring up the card slot on SDMMC1, and publish the card in it as the block device "sd0".
 * ERR_NOT_FOUND if there is none; "sdmmc rescan sd0" on the console looks again.
 *
 * detect_gpio reads low while there is a card in the slot, < 0 if nothing does. For boards that
 * have this module (platform/stm32f7xx/sdmmc) in their MODULE_DEPS. */
status_t stm32_sdmmc_init(int detect_gpio);

/* Implemented by the target: route the pins, CK, CMD and D0 to D3, to the controller. */
void target_sdmmc_gpio_init(void);

__END_CDECLS
