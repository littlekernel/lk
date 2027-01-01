/*
 * Copyright (c) 2015 Carlos Pizano-Uribe <cpu@chromium.org>
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#include <lk/compiler.h>
#include <stdint.h>
#include <sys/types.h>

__BEGIN_CDECLS

/* ethernet driver public api */
typedef enum {
    PHY_LAN8742A,     // Microchip, RMII
    PHY_DP83848,      // Texas Instruments, MII
    PHY_KSZ8721,      // Micrel, RMII
} eth_phy_itf;

/* Start the ethernet controller and register it with minip. Does not wait for a link: the
 * driver follows the cable from a thread of its own. */
status_t eth_init(const uint8_t mac_addr[6], eth_phy_itf eth_phy);

/* A locally administered address made from the chip's unique id, so a board keeps its address,
 * and its dhcp lease, across resets. */
void eth_get_unique_mac_address(uint8_t mac_addr[6]);

/* Implemented by the target: route the pins to the controller. */
void target_eth_gpio_init(void);

__END_CDECLS
