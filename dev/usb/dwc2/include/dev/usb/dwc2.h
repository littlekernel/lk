/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

// Synopsys DesignWare USB 2.0 OTG controller, which a good number of SoCs have: most stm32s
// (OTG_FS and OTG_HS), bcm283x, esp32-s2, ...
//
// This is the device side, which implements the interface in dev/usbc.h. The platform code around
// it does everything that is not in the core itself: clocks, pins, power to the phy, and the
// interrupt:
//
//   static const dwc2_config_t config = {
//       .base = USB_OTG_FS_PERIPH_BASE, .fifo_words = 320, .turnaround = 6,
//   };
//   dwc2_device_init(&config);   // with the clocks and the phy on. Stays off the bus until
//                                // usb_start().
//   ... enable the interrupt, whose handler calls dwc2_device_irq()

__BEGIN_CDECLS

typedef struct dwc2_config {
    uintptr_t base;
    // Size of the fifo memory. What the core says about that is not to be trusted: it is the
    // limit it was synthesized with, and not what the chip has.
    uint fifo_words;
    // GUSBCFG.TRDT, how long the phy waits for the core, which depends on the bus clock
    uint turnaround;
} dwc2_config_t;

// Set the core up as a full speed device on its built in phy. Call from a thread.
status_t dwc2_device_init(const dwc2_config_t *config);

// The body of the interrupt handler. Returns true if the handler should reschedule.
bool dwc2_device_irq(void);

__END_CDECLS
