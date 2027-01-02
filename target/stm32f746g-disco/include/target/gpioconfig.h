/*
 * Copyright (c) 2012 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#ifndef __TARGET_GPIOCONFIG_H
#define __TARGET_GPIOCONFIG_H

#include <platform/gpio.h>

#define GPIO_USART1_TX GPIO(GPIO_PORT_A, 9)
#define GPIO_USART1_RX GPIO(GPIO_PORT_B, 7)

#define GPIO_SD_DETECT GPIO(GPIO_PORT_C, 13)

#define GPIO_LCD_ENABLE    GPIO(GPIO_PORT_I, 12)
#define GPIO_LCD_BACKLIGHT GPIO(GPIO_PORT_K, 3)

#endif
