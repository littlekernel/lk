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
    PHY_LAN8742A,     // Microchip.
    PHY_DP83848,      // Texas Instruments.
    PHY_KSZ8721,      // Micrel
} eth_phy_itf;

struct pktbuf;

status_t eth_init(const uint8_t *mac_addr, eth_phy_itf eth_phy);

__END_CDECLS
