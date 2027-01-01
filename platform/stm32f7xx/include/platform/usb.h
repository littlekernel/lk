/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>

__BEGIN_CDECLS

/* Set up OTG_FS as the usb device controller behind dev/usbc.h. Call it from target_init(), ahead
 * of usb_start(). */
void stm32_usbc_init(void);

/* Implemented by targets that call it: route the pins to the controller. */
void target_usb_gpio_init(void);

__END_CDECLS
