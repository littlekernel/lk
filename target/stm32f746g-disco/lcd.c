/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

/* The Rocktech RK043FN48H on the board, 480x272 with 24 bits per pixel, and the panels that replace
 * it on later revisions. */

#include <dev/gpio.h>
#include <lk/debug.h>
#include <platform/gpio.h>
#include <platform/ltdc.h>
#include <platform/stm32.h>
#include <target/gpioconfig.h>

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
    config_pins(GPIO_PORT_E, 1u << 4, GPIO_AF14_LTDC);   /* B0 */
    config_pins(GPIO_PORT_G, 1u << 12, GPIO_AF9_LTDC);   /* B4 */
    /* not 13, which could be VSYNC too but is the interrupt of the touch controller */
    config_pins(GPIO_PORT_I, 0xc600, GPIO_AF14_LTDC);    /* VSYNC HSYNC CLK R0 */
    config_pins(GPIO_PORT_J, 0xefff, GPIO_AF14_LTDC);    /* R1-7 G0-4 B1-3 */
    config_pins(GPIO_PORT_K, 0x00f7, GPIO_AF14_LTDC);    /* G5-7 B5-7 DE */
}

void lcd_init(void) {
    static const stm32_ltdc_config_t panel = {
        .width = 480, .hsync = 41, .hbp = 13, .hfp = 32,
        .height = 272, .vsync = 10, .vbp = 2, .vfp = 2,
        /* 9.6MHz, 59 frames per second */
        .pllsai_n = 192, .pllsai_r = 5, .pllsai_div = 4,
        .format = DISPLAY_FORMAT_ARGB_8888,
    };
    status_t err = stm32_ltdc_init(&panel);
    if (err < 0) {
        dprintf(INFO, "lcd: error %d starting the display\n", err);
        return;
    }

    gpio_config(GPIO_LCD_ENABLE, GPIO_OUTPUT);
    gpio_config(GPIO_LCD_BACKLIGHT, GPIO_OUTPUT);
    gpio_set(GPIO_LCD_ENABLE, 1);
    gpio_set(GPIO_LCD_BACKLIGHT, 1);
}
