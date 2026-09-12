/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <dev/sdmmc/sdhci.h>
#include <lk/console_cmd.h>
#include <stdio.h>
#include <string.h>

#include "sdhci.h"

namespace {

int cmd_sdhci(int argc, const console_cmd_args *argv) {
    if (argc < 3) {
        printf("usage:\n");
        printf("%s dump <host>\n", argv[0].str);
        printf("%s dma <host> on|off\n", argv[0].str);
        return -1;
    }
    sdhci_host *h = sdhci_host_by_name(argv[2].str);
    if (!h) {
        printf("no sdhci host '%s'\n", argv[2].str);
        return -1;
    }
    if (!strcmp(argv[1].str, "dump")) {
        h->dump_regs();
    } else if (!strcmp(argv[1].str, "dma") && argc >= 4) {
        h->set_dma_enabled(!strcmp(argv[3].str, "on"));
        printf("dma %s\n", h->dma_enabled() ? "on" : "off");
    } else {
        printf("unknown subcommand\n");
        return -1;
    }
    return 0;
}

} // namespace

STATIC_COMMAND_START
STATIC_COMMAND("sdhci", "sdhci host controller commands", &cmd_sdhci)
STATIC_COMMAND_END(sdhci);
