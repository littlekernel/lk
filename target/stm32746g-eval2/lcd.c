/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/* The Ampire 640x480 panel on the board */

#include <dev/gpio.h>
#include <lk/debug.h>
#include <platform/gpio.h>
#include <platform/ltdc.h>
#include <platform/stm32.h>

#include "lcd.h"

static void config_pins(uint port, uint32_t pins, uint af) {
    for (uint pin = 0; pin < 16; pin++) {
        if (pins & (1u << pin)) {
            gpio_config(GPIO(port, pin), GPIO_STM32_AF | GPIO_STM32_AFn(af));
        }
    }
}

/* called by stm32_ltdc_init() */
void target_ltdc_gpio_init(void) {
    config_pins(GPIO_PORT_I, 0xf000, GPIO_AF14_LTDC);
    config_pins(GPIO_PORT_J, 0xffff, GPIO_AF14_LTDC);
    config_pins(GPIO_PORT_K, 0x00ff, GPIO_AF14_LTDC);
}

void lcd_init(void) {
    static const stm32_ltdc_config_t panel = {
        .width = 640, .hsync = 30, .hbp = 114, .hfp = 16,
        .height = 480, .vsync = 3, .vbp = 32, .vfp = 10,
        /* 25.2MHz, 60 frames per second */
        .pllsai_n = 151, .pllsai_r = 3, .pllsai_div = 2,
        .format = DISPLAY_FORMAT_RGB_565,
    };
    status_t err = stm32_ltdc_init(&panel);
    if (err < 0) {
        dprintf(INFO, "lcd: error %d starting the display\n", err);
    }
}
