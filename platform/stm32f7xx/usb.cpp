/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

// OTG_FS in device mode: what the stm32f7 puts around the DesignWare core (RM0385 chapter 37).

#include <platform/usb.h>

#include <arch/arm/cm.h>
#include <dev/usb/dwc2.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <platform/stm32.h>

void stm32_usbc_init(void) {
    target_usb_gpio_init();

    RCC->AHB2ENR |= RCC_AHB2ENR_OTGFSEN;
    (void)RCC->AHB2ENR;
    RCC->AHB2RSTR |= RCC_AHB2RSTR_OTGFSRST;
    RCC->AHB2RSTR &= ~RCC_AHB2RSTR_OTGFSRST;

    // Turn the phy on, and leave VBUS detection off.
    USB_OTG_FS->GCCFG = USB_OTG_GCCFG_PWRDWN;

    static const dwc2_config_t config = {
        .base = USB_OTG_FS_PERIPH_BASE,
        .fifo_words = 320, // 1.25KB
        .turnaround = 6,   // for an AHB clock of 32MHz and up
    };
    const status_t err = dwc2_device_init(&config);
    if (err != NO_ERROR) {
        dprintf(ALWAYS, "usb: error %d starting OTG_FS\n", err);
        return;
    }

    NVIC_EnableIRQ(OTG_FS_IRQn);
}

void stm32_OTG_FS_IRQ(void) {
    arm_cm_irq_entry();
    const bool resched = dwc2_device_irq();
    arm_cm_irq_exit(resched);
}
