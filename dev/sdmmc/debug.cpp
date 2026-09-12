/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include "card.h"

#include <lk/console_cmd.h>
#include <lk/err.h>
#include <stdio.h>
#include <string.h>

namespace {

void print_card(sdmmc::card &c) {
    if (c.present()) {
        const auto &ios = c.current_ios();
        printf("%s: %s, %llu MB, %s @ %u Hz, %u bit\n", c.name(),
               c.card_type() == sdmmc::card::type::sd ? "SD" : "MMC",
               c.capacity_bytes() / (1024 * 1024), sdmmc_timing_name(ios.timing),
               ios.clock_hz,
               ios.width == SDMMC_BUS_WIDTH_8 ? 8 : ios.width == SDMMC_BUS_WIDTH_4 ? 4 : 1);
    } else {
        printf("%s: no card\n", c.name());
    }
}

int cmd_sdmmc(int argc, const console_cmd_args *argv) {
    if (argc < 2) {
usage:
        printf("usage:\n");
        printf("%s list\n", argv[0].str);
        printf("%s info <host>\n", argv[0].str);
        printf("%s rescan <host>\n", argv[0].str);
        printf("%s retune <host>\n", argv[0].str);
        return -1;
    }

    if (!strcmp(argv[1].str, "list")) {
        sdmmc::for_each_card(print_card);
        return 0;
    }

    if (argc < 3) {
        goto usage;
    }
    sdmmc::card *c = sdmmc::card_by_name(argv[2].str);
    if (!c) {
        printf("no host '%s'\n", argv[2].str);
        return -1;
    }

    if (!strcmp(argv[1].str, "info")) {
        c->dump();
    } else if (!strcmp(argv[1].str, "rescan")) {
        status_t err = c->probe();
        printf("probe returns %d\n", err);
    } else if (!strcmp(argv[1].str, "retune")) {
        status_t err = c->retune();
        printf("retune returns %d\n", err);
    } else {
        goto usage;
    }
    return 0;
}

} // namespace

STATIC_COMMAND_START
STATIC_COMMAND("sdmmc", "sd/mmc card commands", &cmd_sdmmc)
STATIC_COMMAND_END(sdmmc);
