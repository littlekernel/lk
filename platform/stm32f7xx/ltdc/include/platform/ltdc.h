/*
 * Copyright (c) 2027 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <dev/display.h>
#include <lk/compiler.h>
#include <stdint.h>
#include <sys/types.h>

__BEGIN_CDECLS

/* A panel on the LTDC controller, with sync and data enable active low. Horizontal numbers are in
 * pixels, vertical ones in lines. */
typedef struct stm32_ltdc_config {
    uint16_t width, height;
    uint16_t hsync, hbp, hfp; /* sync, back porch, front porch */
    uint16_t vsync, vbp, vfp;

    /* The pixel clock is 1MHz * pllsai_n / pllsai_r / pllsai_div: 100 to 432, 2 to 7, and 2, 4,
     * 8 or 16. */
    uint16_t pllsai_n;
    uint8_t pllsai_r;
    uint8_t pllsai_div;

    /* DISPLAY_FORMAT_RGB_565, RGB_x888 or ARGB_8888. The alpha of the latter is ignored. */
    enum display_format format;
} stm32_ltdc_config_t;

/* Allocate a framebuffer in the sdram, clear it and start showing it, and be the display in
 * dev/display.h. Turning the panel and its backlight on is up to the target. For boards that have
 * this module (platform/stm32f7xx/ltdc) in their MODULE_DEPS. */
status_t stm32_ltdc_init(const stm32_ltdc_config_t *config);

/* Implemented by the target: route the pins to the controller. */
void target_ltdc_gpio_init(void);

__END_CDECLS
