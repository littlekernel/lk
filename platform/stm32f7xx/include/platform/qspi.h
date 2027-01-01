/*
 * Copyright (c) 2015 Gurjant Kalsi <me@gurjantkalsi.com>
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>
#include <stddef.h>
#include <sys/types.h>

__BEGIN_CDECLS

/* Initialize the QSPI flash device, a Micron N25Q of flash_size bytes, and publish it as the
 * block device "qspi-flash". */
status_t qspi_flash_init(size_t flash_size);

/* Implemented by the target: route the pins to the controller. */
void target_qspi_gpio_init(void);

__END_CDECLS
