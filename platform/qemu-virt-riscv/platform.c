/*
 * Copyright (c) 2018 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <inttypes.h>
#include <lk/err.h>
#include <lk/main.h>
#include <lk/reg.h>
#include <lk/trace.h>
#include <arch/riscv.h>
#include <kernel/thread.h>
#include <platform.h>
#include <platform/interrupts.h>
#include <platform/debug.h>
#include <platform/timer.h>
#include <platform/virt.h>
#include <sys/types.h>
#include <lib/fdtwalk.h>
#include <dev/bus/pci.h>
#include <dev/virtio.h>
#include <dev/interrupt/riscv_plic.h>
#if WITH_KERNEL_VM
#include <kernel/vm.h>
#else
#include <kernel/novm.h>
#endif

#include "platform_p.h"

#define LOCAL_TRACE 0

static const void *fdt;
static volatile uint32_t *power_reset_reg;

void platform_early_init(void) {
    // bring the console uart up first, so early output has somewhere to go
    platform_init_uart_early();

    LTRACEF("starting FDT scan\n");

    /* look for a flattened device tree in the second arg passed to us */
#if WITH_KERNEL_VM
    fdt = paddr_to_kvaddr(lk_boot_args[1]);
#else
    fdt = (void *)lk_boot_args[1];
#endif

    if (LOCAL_TRACE) {
        LTRACEF("dumping FDT at %p\n", fdt);
        fdt_walk_dump(fdt);
    }

    // detect physical memory layout from the device tree
    fdtwalk_setup_memory(fdt, lk_boot_args[1], MEMORY_BASE_PHYS, MEMSIZE);

    // seed the random number generator, if the device tree has something for it
    fdtwalk_setup_rng_seed(fdt);

    // detect secondary cores to start
    fdtwalk_setup_cpus_riscv(fdt);

    // find each hart's PLIC interrupt target, then bring up the PLIC
    fdtwalk_setup_plic(fdt);
    plic_early_init(PLIC_BASE_VIRT, NUM_IRQS, false);

    // initialize cmdline from device tree
    fdtwalk_setup_cmdline(fdt);

    LTRACEF("done scanning FDT\n");

    /* save a copy of the pointer to the poweroff/reset register */
    /* TODO: read it from the FDT */
#if WITH_KERNEL_VM
    power_reset_reg = paddr_to_kvaddr(0x100000);
#else
    power_reset_reg = (void *)0x100000;
#endif
}

void platform_init(void) {
    plic_init();
    platform_init_uart();

    /* configure and start pci from device tree */
    status_t err = fdtwalk_setup_pci(fdt);
    if (err >= NO_ERROR) {
        // start the bus manager
        pci_bus_mgr_init();

        // assign resources to all devices in case they need it
        pci_bus_mgr_assign_resources();

        // scan for an initialize any virtio devices
        virtio_pci_init();
    }

    /* detect any virtio devices */
    uint virtio_irqs[NUM_VIRTIO_TRANSPORTS];
    for (int i = 0; i < NUM_VIRTIO_TRANSPORTS; i++) {
        virtio_irqs[i] = IRQ_VIRTIO_BASE + i;
    }

    virtio_mmio_detect((void *)VIRTIO_BASE_VIRT, NUM_VIRTIO_TRANSPORTS, virtio_irqs, VIRTIO_STRIDE);

}

static void reboot_(void) {
#if RISCV_S_MODE
    sbi_system_reset(SBI_RESET_TYPE_COLD_REBOOT, SBI_RESET_REASON_NONE);
#endif
    *power_reset_reg = 0x7777;
}

static void shutdown_(void) {
#if RISCV_S_MODE
    // try to use sbi as a cleaner way to stop
    sbi_system_reset(SBI_RESET_TYPE_SHUTDOWN, SBI_RESET_REASON_NONE);
#endif
    *power_reset_reg = 0x5555;
}

void platform_halt(platform_halt_action suggested_action, platform_halt_reason reason) {
    // Use the default halt implementation using sbi as the reset and shutdown implementation.
    platform_halt_default(suggested_action, reason, &reboot_, &shutdown_);
}

#if WITH_DEV_BUS_PCI
status_t platform_pci_int_line_to_vector(unsigned int pci_int_line, pci_location_t loc,
        unsigned int *vector) {
    (void)pci_int_line;
    (void)loc;
    (void)vector;

    // QEMU virt riscv uses INTx pin swizzling for legacy routing.
    return ERR_NOT_SUPPORTED;
}

status_t platform_pci_int_pin_to_vector(unsigned int pci_int_pin, pci_location_t loc,
    unsigned int *vector) {

    // Fallback for a device tree without an interrupt-map (fdtwalk routes through the map when
    // there is one). QEMU virt machine maps PCI INTx to PLIC lines 32..35 with slot swizzling:
    // irq = 32 + ((pin - 1 + slot) % 4), where pin is 1..4 for INTA..INTD. Only right for
    // devices on the root bus.
    static const unsigned int PCIE_IRQ_BASE = 0x20;

    if (pci_int_pin < 1 || pci_int_pin > 4) {
        return ERR_OUT_OF_RANGE;
    }

    *vector = PCIE_IRQ_BASE + ((pci_int_pin - 1 + loc.dev) % 4);
    return NO_ERROR;
}
#endif

status_t platform_allocate_interrupts(size_t count, uint align_log2, bool msi, unsigned int *vector) {
    TRACEF("count %zu, align_log2 %u, msi %d\n", count, align_log2, msi);
    return ERR_NOT_SUPPORTED;
}

status_t platform_compute_msi_values(unsigned int vector, unsigned int cpu, bool edge,
        uint64_t *msi_address_out, uint16_t *msi_data_out) {
    TRACEF("vector %u, cpu %u, edge %d\n", vector, cpu, edge);
    return ERR_NOT_SUPPORTED;
}
