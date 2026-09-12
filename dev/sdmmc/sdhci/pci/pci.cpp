/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <dev/bus/pci.h>
#include <dev/sdmmc/sdhci.h>
#include <kernel/vm.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/init.h>
#include <lk/trace.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOCAL_TRACE 0

// Binds the generic SDHCI driver to PCI class 08/05 (SD host controller) devices, which
// is what qemu's -device sdhci-pci presents. One slot per function.

namespace {

void sdhci_pci_init(uint level) {
    for (size_t i = 0;; i++) {
        pci_location_t loc;
        status_t err = pci_bus_mgr_find_device_by_class(&loc, 0x08, 0x05, 0xff, i);
        if (err != NO_ERROR) {
            break;
        }

        char str[14];
        LTRACEF("sdhci at %s\n", pci_loc_string(loc, str));

        pci_bar_t bars[6];
        err = pci_bus_mgr_read_bars(loc, bars);
        if (err != NO_ERROR || !bars[0].valid || bars[0].io || bars[0].addr == 0) {
            printf("sdhci-pci: %s: no usable BAR0\n", pci_loc_string(loc, str));
            continue;
        }

        // bus mastering for the DMA engine
        pci_bus_mgr_enable_device(loc);

        void *regs;
        char name[16];
        snprintf(name, sizeof(name), "sdhci%zu", i);
        // the BAR is 256 bytes and need not start on a page
        const paddr_t bar_offset = bars[0].addr & (PAGE_SIZE - 1);
        err = vmm_alloc_physical(vmm_get_kernel_aspace(), name,
                                 PAGE_ALIGN(bar_offset + bars[0].size), &regs, 0,
                                 bars[0].addr - bar_offset, 0,
                                 ARCH_MMU_FLAG_PERM_READ | ARCH_MMU_FLAG_PERM_WRITE | ARCH_MMU_FLAG_UNCACHED_DEVICE);
        if (err != NO_ERROR) {
            printf("sdhci-pci: %s: failed to map BAR0 (%d)\n", pci_loc_string(loc, str), err);
            continue;
        }

        sdhci_config config{};  // copied by the host, except for the name
        char *cname = strdup(name);
        if (!cname) {
            vmm_free_region(vmm_get_kernel_aspace(), (vaddr_t)regs);
            continue;
        }
        config.regs = (uintptr_t)regs + bar_offset;
        config.name = cname;

        uint irq;
        if (pci_bus_mgr_allocate_msi(loc, 1, &irq) == NO_ERROR) {
            config.flags |= SDHCI_FLAG_IRQ_MSI;
        } else if (pci_bus_mgr_allocate_irq(loc, &irq) != NO_ERROR) {
            printf("sdhci-pci: %s: no interrupt, polling\n", pci_loc_string(loc, str));
            config.flags |= SDHCI_FLAG_POLL;
            irq = 0;
        }
        config.irq = irq;

        dprintf(INFO, "sdhci-pci: %s at %s, BAR0 %#llx, irq %u%s\n", name, pci_loc_string(loc, str),
                bars[0].addr, irq, (config.flags & SDHCI_FLAG_IRQ_MSI) ? " (msi)" : "");

        err = sdhci_create(&config, nullptr);
        if (err != NO_ERROR) {
            printf("sdhci-pci: %s: failed to initialize (%d)\n", name, err);
        }
    }
}

} // namespace

LK_INIT_HOOK(sdhci_pci, &sdhci_pci_init, LK_INIT_LEVEL_PLATFORM + 1);
