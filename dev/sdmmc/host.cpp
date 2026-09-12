/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include "card.h"

#include <kernel/mutex.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <new>
#include <stdio.h>
#include <string.h>

#define LOCAL_TRACE 0

namespace sdmmc {

namespace {

lk::list<card> cards;
Mutex cards_lock;

const uint8_t tuning_pattern_4bit[64] = {
    0xff, 0x0f, 0xff, 0x00, 0xff, 0xcc, 0xc3, 0xcc,
    0xc3, 0x3c, 0xcc, 0xff, 0xfe, 0xff, 0xfe, 0xef,
    0xff, 0xdf, 0xff, 0xdd, 0xff, 0xfb, 0xff, 0xfb,
    0xbf, 0xff, 0x7f, 0xff, 0x77, 0xf7, 0xbd, 0xef,
    0xff, 0xf0, 0xff, 0xf0, 0x0f, 0xfc, 0xcc, 0x3c,
    0xcc, 0x33, 0xcc, 0xcf, 0xff, 0xef, 0xff, 0xee,
    0xff, 0xfd, 0xff, 0xfd, 0xdf, 0xff, 0xbf, 0xff,
    0xbb, 0xff, 0xf7, 0xff, 0xf7, 0x7f, 0x7b, 0xde,
};

const uint8_t tuning_pattern_8bit[128] = {
    0xff, 0xff, 0x00, 0xff, 0xff, 0xff, 0x00, 0x00,
    0xff, 0xff, 0xcc, 0xcc, 0xcc, 0x33, 0xcc, 0xcc,
    0xcc, 0x33, 0x33, 0xcc, 0xcc, 0xcc, 0xff, 0xff,
    0xff, 0xee, 0xff, 0xff, 0xff, 0xee, 0xee, 0xff,
    0xff, 0xff, 0xdd, 0xff, 0xff, 0xff, 0xdd, 0xdd,
    0xff, 0xff, 0xff, 0xbb, 0xff, 0xff, 0xff, 0xbb,
    0xbb, 0xff, 0xff, 0xff, 0x77, 0xff, 0xff, 0xff,
    0x77, 0x77, 0xff, 0x77, 0xbb, 0xdd, 0xee, 0xff,
    0xff, 0xff, 0xff, 0x00, 0xff, 0xff, 0xff, 0x00,
    0x00, 0xff, 0xff, 0xcc, 0xcc, 0xcc, 0x33, 0xcc,
    0xcc, 0xcc, 0x33, 0x33, 0xcc, 0xcc, 0xcc, 0xff,
    0xff, 0xff, 0xee, 0xff, 0xff, 0xff, 0xee, 0xee,
    0xff, 0xff, 0xff, 0xdd, 0xff, 0xff, 0xff, 0xdd,
    0xdd, 0xff, 0xff, 0xff, 0xbb, 0xff, 0xff, 0xff,
    0xbb, 0xbb, 0xff, 0xff, 0xff, 0x77, 0xff, 0xff,
    0xff, 0x77, 0x77, 0xff, 0x77, 0xbb, 0xdd, 0xee,
};

} // namespace

void for_each_card(void (*fn)(card &)) {
    AutoLock guard(cards_lock);
    for (auto &c : cards) {
        fn(c);
    }
}

card *card_by_name(const char *name) {
    AutoLock guard(cards_lock);
    for (auto &c : cards) {
        if (!strcmp(c.name(), name)) {
            return &c;
        }
    }
    return nullptr;
}

status_t register_host(host *h) {
    DEBUG_ASSERT(h);
    LTRACEF("host %p '%s'\n", h, h->name());

    if (card_by_name(h->name())) {
        printf("sdmmc: host name '%s' already registered\n", h->name());
        return ERR_ALREADY_EXISTS;
    }

    card *c = new (std::nothrow) card(*h);
    if (!c) {
        return ERR_NO_MEMORY;
    }

    {
        AutoLock guard(cards_lock);
        cards.push_back(c);
    }

    status_t err = c->probe();
    if (err != NO_ERROR) {
        // the slot stays registered for a later rescan, whatever went wrong with the card
        dprintf(INFO, "sdmmc: %s: no card (%d)\n", h->name(), err);
        return ERR_NOT_FOUND;
    }
    return NO_ERROR;
}

status_t unregister_host(host *h) {
    DEBUG_ASSERT(h);
    LTRACEF("host %p '%s'\n", h, h->name());

    card *found = nullptr;
    {
        AutoLock guard(cards_lock);
        for (auto it = cards.begin(); it != cards.end(); ++it) {
            if (&it->get_host() == h) {
                found = &*it;
                cards.erase(it);
                break;
            }
        }
    }
    if (!found) {
        return ERR_NOT_FOUND;
    }
    delete found;
    return NO_ERROR;
}

const uint8_t *tuning_block_pattern(sdmmc_bus_width width, size_t *len) {
    if (width == SDMMC_BUS_WIDTH_8) {
        *len = sizeof(tuning_pattern_8bit);
        return tuning_pattern_8bit;
    }
    *len = sizeof(tuning_pattern_4bit);
    return tuning_pattern_4bit;
}

} // namespace sdmmc

const char *sdmmc_timing_name(enum sdmmc_timing t) {
    switch (t) {
        case SDMMC_TIMING_LEGACY: return "legacy";
        case SDMMC_TIMING_MMC_HS: return "mmc-hs";
        case SDMMC_TIMING_SD_HS: return "sd-hs";
        case SDMMC_TIMING_UHS_SDR12: return "sdr12";
        case SDMMC_TIMING_UHS_SDR25: return "sdr25";
        case SDMMC_TIMING_UHS_SDR50: return "sdr50";
        case SDMMC_TIMING_UHS_SDR104: return "sdr104";
        case SDMMC_TIMING_UHS_DDR50: return "ddr50";
        case SDMMC_TIMING_MMC_DDR52: return "ddr52";
        case SDMMC_TIMING_MMC_HS200: return "hs200";
        case SDMMC_TIMING_MMC_HS400: return "hs400";
        case SDMMC_TIMING_MMC_HS400ES: return "hs400es";
        default: return "?";
    }
}
