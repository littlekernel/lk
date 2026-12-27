/*
 * Copyright (c) 2024 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/fdtwalk.h>

#include <assert.h>
#include <inttypes.h>
#include <kernel/thread.h>
#include <libfdt.h>
#include <lk/cpp.h>
#include <lk/err.h>
#include <lk/main.h>
#include <lk/trace.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/types.h>
#if WITH_LIB_CMDLINE
#include <lib/cmdline.h>
#endif
#if WITH_KERNEL_VM
#include <kernel/vm.h>
#else
#include <kernel/novm.h>
#endif
#if ARCH_RISCV
#include <arch/riscv.h>
#include <arch/riscv/feature.h>
#endif
#if ARCH_ARM || ARCH_ARM64
#include <dev/power/psci.h>
#endif
#if ARCH_ARM64
#include <arch/arm64/mp.h>
#endif
#if WITH_DEV_BUS_PCI
#include <dev/bus/pci.h>
#endif
#if WITH_DEV_INTERRUPT_ARM_GIC
#include <dev/interrupt/arm_gic.h>
#endif
#if WITH_DEV_INTERRUPT_RISCV_PLIC
#include <dev/interrupt/riscv_plic.h>
#endif

// A few helper routines to configure subsystems such as cpu, memory, and pci busses based
// on the information in a device tree.
//
// May eventually move some of these to other locations, but for now dump the helpers here.

#define LOCAL_TRACE 0

status_t fdtwalk_reserve_fdt_memory(const void *fdt, paddr_t fdt_phys) {
    if (fdt_check_header(fdt) != 0) {
        return ERR_NOT_FOUND;
    }

    size_t length = fdt_totalsize(fdt);

    paddr_t base = ROUNDDOWN(fdt_phys, PAGE_SIZE);
    size_t offset = fdt_phys - base;
    length = ROUNDUP(length + offset, PAGE_SIZE);

    dprintf(INFO, "FDT: reserving physical range for FDT: [%#lx, %#lx]\n", base, base + length - 1);

#if WITH_KERNEL_VM
    struct list_node list = LIST_INITIAL_VALUE(list);
    pmm_alloc_range(base, length / PAGE_SIZE, &list);
#else
    novm_alloc_specific_pages((void *)base, length / PAGE_SIZE);
#endif
    return NO_ERROR;
}

status_t fdtwalk_setup_memory(const void *fdt, paddr_t fdt_phys, paddr_t default_mem_base, size_t default_mem_size) {
#if WITH_KERNEL_VM
    // TODO: consider having pmm make a copy so that this doesn't have to be static
    static pmm_arena_t arenas[8];
#endif

    struct fdt_walk_memory_region mem[8];
    struct fdt_walk_memory_region reserved_mem[16];
    size_t mem_count = countof(mem);
    size_t reserved_mem_count = countof(reserved_mem);

    // find memory from the FDT
    status_t err = fdt_walk_find_memory(fdt, mem, &mem_count, reserved_mem, &reserved_mem_count);
    if (err < NO_ERROR || mem_count == 0) {
        /* add a default memory region if we didn't find it in the FDT */
        dprintf(INFO, "FDT: could not find memory, using default base %#lx size %#zx\n", default_mem_base, default_mem_size);
#if WITH_KERNEL_VM
        mem[0].base = default_mem_base;
        mem[0].len = default_mem_size;
        mem_count = 1;
#endif
    }

    for (size_t i = 0; i < mem_count; i++) {
        LTRACEF("base %#llx len %#llx\n", mem[i].base, mem[i].len);
        dprintf(INFO, "FDT: found memory bank range [%#llx, %#llx] (length %#llx)\n", mem[i].base, mem[i].base + mem[i].len - 1, mem[i].len);

        /* trim size on certain platforms */
#if ARCH_ARM || (ARCH_RISCV && __riscv_xlen == 32)
        /* only use the first 1GB on ARM32 */
        const auto GB = 1024 * 1024 * 1024UL;
        if (mem[i].base - MEMBASE > GB) {
            dprintf(INFO, "trimming memory to 1GB\n");
            continue;
        }
        if (mem[i].base - MEMBASE + mem[i].len > GB) {
            dprintf(INFO, "trimming memory to 1GB\n");
            mem[i].len = MEMBASE + GB - mem[i].base;
            dprintf(INFO, "range is now [%#llx, %#llx]\n", mem[i].base, mem[i].base + mem[i].len - 1);
        }
#endif

#if WITH_KERNEL_VM
        if (i >= countof(arenas)) {
            printf("FDT: found too many arenas, max is %zu\n", countof(arenas));
            break;
        }

        /* add a vm arena */
        arenas[i].name = "fdt";
        arenas[i].base = mem[i].base;
        arenas[i].size = mem[i].len;
        arenas[i].flags = PMM_ARENA_FLAG_KMAP;
        pmm_add_arena(&arenas[i]);
#else
        novm_add_arena("fdt", mem[i].base, mem[i].len);
#endif
    }

    /* reserve memory described by the FDT */
    for (size_t i = 0; i < reserved_mem_count; i++) {
        dprintf(INFO, "FDT: reserving memory range [%#llx, %#llx]\n",
                reserved_mem[i].base, reserved_mem[i].base + reserved_mem[i].len - 1);

#if WITH_KERNEL_VM
        // allocate the range and place on a list
        struct list_node list = LIST_INITIAL_VALUE(list);
        pmm_alloc_range(reserved_mem[i].base, reserved_mem[i].len / PAGE_SIZE, &list);
#else
        novm_alloc_specific_pages((void *)reserved_mem[i].base, reserved_mem[i].len / PAGE_SIZE);
#endif
    }

    // TODO: deal with fdt reserved memory sections with
    // fdt_num_mem_rsv and
    // fdt_get_mem_rsv

    // reserve the memory the device tree itself uses
    fdtwalk_reserve_fdt_memory(fdt, fdt_phys);

    return NO_ERROR;
}

#if ARCH_RISCV
status_t fdtwalk_setup_cpus_riscv(const void *fdt) {
#if WITH_SMP
    struct fdt_walk_cpu_info cpus[SMP_MAX_CPUS];
    size_t cpu_count = countof(cpus);

    status_t err = fdt_walk_find_cpus(fdt, cpus, &cpu_count);
    if (err >= NO_ERROR) {
        const char *isa_string = {};

        if (cpu_count > 0) {
            dprintf(INFO, "FDT: found %zu cpu%c\n", cpu_count, cpu_count == 1 ? ' ' : 's');
            uint harts[SMP_MAX_CPUS - 1];

            // copy from the detected cpu list to an array of harts, excluding the boot hart
            size_t hart_index = 0;
            for (size_t i = 0; i < cpu_count; i++) {
                if (cpus[i].id != riscv_current_hart()) {
                    harts[hart_index++] = cpus[i].id;
                }

                // we can start MAX CPUS - 1 secondaries
                if (hart_index >= SMP_MAX_CPUS - 1) {
                    break;
                }

                if (cpus[i].isa_string) {
                    if (!isa_string) {
                        // save the first isa string we found
                        isa_string = cpus[i].isa_string;
                    } else {
                        if (strcmp(cpus[i].isa_string, isa_string) != 0) {
                            printf("FDT Warning: isa_strings do not match between cpus, using first found\n");
                        }
                    }
                }
            }

            // tell the riscv layer how many cores we have to start
            if (hart_index > 0) {
                riscv_set_secondary_harts_to_start(harts, hart_index);
            }

            if (isa_string) {
                dprintf(INFO, "FDT: isa string '%s'\n", isa_string);
                riscv_set_isa_string(isa_string);
            }
        }
    }
#endif

    return err;
}
#endif

#if WITH_DEV_INTERRUPT_RISCV_PLIC
status_t fdtwalk_setup_plic(const void *fdt) {
    struct fdt_walk_plic_context contexts[32];
    size_t count = countof(contexts);

    status_t err = fdt_walk_find_plic_contexts(fdt, RISCV_INTERRUPT_XEXT, contexts, &count);
    if (err < NO_ERROR) {
        dprintf(INFO, "FDT: no PLIC contexts found (%d)\n", err);
        return err;
    }

    dprintf(INFO, "FDT: PLIC context per hart:");
    for (size_t i = 0; i < count; i++) {
        dprintf(INFO, " %u:%u", contexts[i].hart_id, contexts[i].context);
        plic_set_hart_context(contexts[i].hart_id, contexts[i].context);
    }
    dprintf(INFO, "\n");

    return NO_ERROR;
}
#endif

#if ARCH_ARM || ARCH_ARM64
status_t fdtwalk_setup_cpus_arm(const void *fdt) {
    status_t err = ERR_NOT_SUPPORTED;

#if WITH_SMP
    struct fdt_walk_cpu_info cpus[SMP_MAX_CPUS];
    size_t cpu_count = countof(cpus);

    err = fdt_walk_find_cpus(fdt, cpus, &cpu_count);
    if (err >= NO_ERROR) {
        if (cpu_count > 0) {
            dprintf(INFO, "FDT: found %zu cpu%c\n", cpu_count, cpu_count == 1 ? ' ' : 's');

            if (cpu_count > SMP_MAX_CPUS) {
                cpu_count = MIN(cpu_count, SMP_MAX_CPUS);
                dprintf(INFO, "FDT: clamping max cpus to %zu\n", cpu_count);
            }

            LTRACEF("booting %zu cpus\n", cpu_count);

            // TODO: revamp the ARM32 path so we do not need the special case here
            ulong phys_entry = MEMBASE + KERNEL_LOAD_OFFSET;
#if ARCH_ARM64
            // tell the arm64 layer how many cores we have to start
            arm64_set_secondary_cpu_count(cpu_count - 1);

            // have the upper layer prepare for the secondary cpus
            lk_init_secondary_cpus(cpu_count - 1);

            // the secondary cpu entry point is 4 bytes into the kernel image (see start.S)
            phys_entry += 4;
#endif

            /* boot the secondary cpus using the Power State Coordintion Interface */
            for (size_t i = 1; i < cpu_count; i++) {
                /* note: assumes cpuids are numbered like MPIDR 0:0:0:N */
                dprintf(INFO, "ARM: starting cpu %u\n", cpus[i].id);
                int ret = psci_cpu_on(cpus[i].id, phys_entry, i);
                if (ret != 0) {
                    printf("ERROR: psci CPU_ON returns %d\n", ret);
                }
            }
        }
    }
#endif

    return err;
}
#endif

#if WITH_DEV_BUS_PCI
// intx_route hook of a root described by a pcie node with an interrupt-map: swizzle the pin
// across each bridge on the way up (PCI-PCI bridge spec: the pin a function raises on a bridge's
// secondary bus arrives on its primary bus as ((pin - 1 + device) % 4) + 1), then look up the
// slot on the root bus in the map.
static status_t fdt_pci_intx_route(void *cookie, const struct pci_intx_path_entry *path,
                                   size_t path_len, unsigned int pin, unsigned int *vector) {
    const auto *info = static_cast<const struct fdt_walk_pcie_info *>(cookie);
    if (path_len == 0 || pin < 1 || pin > 4) {
        return ERR_INVALID_ARGS;
    }
    for (size_t i = path_len - 1; i > 0; i--) {
        pin = ((pin - 1 + path[i].dev) % 4) + 1;
    }
    uint32_t v;
    status_t err = fdt_walk_pcie_lookup_intx(info, info->bus_start, path[0].dev, path[0].fn,
                                             static_cast<uint8_t>(pin), &v);
    if (err != NO_ERROR) {
        return err;
    }
    *vector = v;
    return NO_ERROR;
}

#if WITH_DEV_INTERRUPT_ARM_GIC
// MSI routing for a root whose pcie node has an msi-map (or msi-parent) naming GIC MSI frames:
// the map turns a requester id into a controller phandle and a device id, and the phandles
// resolve to the physical bases the GIC driver knows its frames by.
struct fdt_pci_msi_route {
    const struct fdt_walk_pcie_info *info;
    size_t ctrl_count;
    struct {
        uint32_t phandle;
        paddr_t base;
    } ctrl[FDT_WALK_PCIE_MAX_MSI_MAP];
};

static status_t fdt_pci_msi_lookup(const fdt_pci_msi_route *route, uint16_t requester_id,
                                   paddr_t *base, uint32_t *device_id) {
    uint32_t phandle;
    status_t err = fdt_walk_pcie_lookup_msi(route->info, requester_id, &phandle, device_id);
    if (err != NO_ERROR) {
        return err;
    }
    for (size_t i = 0; i < route->ctrl_count; i++) {
        if (route->ctrl[i].phandle == phandle) {
            *base = route->ctrl[i].base;
            return NO_ERROR;
        }
    }
    return ERR_NOT_FOUND;
}

static status_t fdt_pci_msi_alloc(void *cookie, uint16_t requester_id, unsigned int *vector,
                                  struct pci_msi_msg *msg) {
    const auto *route = static_cast<const fdt_pci_msi_route *>(cookie);
    paddr_t base;
    uint32_t device_id;
    status_t err = fdt_pci_msi_lookup(route, requester_id, &base, &device_id);
    if (err != NO_ERROR) {
        return err;
    }
    uint64_t addr;
    uint32_t data;
    err = arm_gic_msi_alloc(base, device_id, vector, &addr, &data);
    if (err != NO_ERROR) {
        return err;
    }
    msg->address = addr;
    msg->data = data;
    return NO_ERROR;
}

static void fdt_pci_msi_free(void *cookie, uint16_t requester_id, unsigned int vector) {
    const auto *route = static_cast<const fdt_pci_msi_route *>(cookie);
    paddr_t base;
    uint32_t device_id;
    if (fdt_pci_msi_lookup(route, requester_id, &base, &device_id) == NO_ERROR) {
        arm_gic_msi_free(base, device_id, vector);
    }
}

static const struct pci_root_msi_ops fdt_pci_msi_ops = {
    .alloc = fdt_pci_msi_alloc,
    .free = fdt_pci_msi_free,
};

// Build the MSI route for a pcie node, or return NULL if its map names no GIC MSI frame.
static fdt_pci_msi_route *fdt_pci_make_msi_route(const struct fdt_walk_pcie_info *info,
                                                 const struct fdt_walk_gic_info *gic,
                                                 size_t gic_count) {
    fdt_pci_msi_route route = {};
    route.info = info;
    for (size_t i = 0; i < info->msi_map_count; i++) {
        const uint32_t phandle = info->msi_map[i].controller_phandle;
        bool seen = false;
        for (size_t k = 0; k < route.ctrl_count; k++) {
            seen = seen || route.ctrl[k].phandle == phandle;
        }
        if (seen || phandle == 0) {
            continue;
        }
        for (size_t g = 0; g < gic_count; g++) {
            for (size_t f = 0; f < gic[g].v2m_count; f++) {
                if (gic[g].v2m_frame[f].phandle == phandle) {
                    route.ctrl[route.ctrl_count++] = {phandle, static_cast<paddr_t>(gic[g].v2m_frame[f].base)};
                }
            }
            for (size_t f = 0; f < gic[g].its_count; f++) {
                if (gic[g].its[f].phandle == phandle) {
                    route.ctrl[route.ctrl_count++] = {phandle, static_cast<paddr_t>(gic[g].its[f].base)};
                }
            }
        }
    }
    if (route.ctrl_count == 0) {
        return NULL;
    }
    auto *r = static_cast<fdt_pci_msi_route *>(malloc(sizeof(route)));
    if (r) {
        *r = route;
    }
    return r;
}
#endif

status_t fdtwalk_setup_pci(const void *fdt) {
    /* detect pci. The node info outlives this call: each root keeps a pointer to its node's
     * entry as the cookie of its routing hooks. */
    constexpr size_t max_nodes = 4;
    auto *pcie_info = static_cast<struct fdt_walk_pcie_info *>(calloc(max_nodes, sizeof(struct fdt_walk_pcie_info)));
    if (!pcie_info) {
        return ERR_NO_MEMORY;
    }

    size_t count = max_nodes;
    status_t err = fdt_walk_find_pcie_info(fdt, pcie_info, &count);
    LTRACEF("fdt_walk_find_pcie_info returns %d, count %zu\n", err, count);
    if (err != NO_ERROR) {
        free(pcie_info);
        return err;
    }

#if WITH_DEV_INTERRUPT_ARM_GIC
    // the MSI frames an msi-map can name; PCI is set up after the GIC, from the same tree
    struct fdt_walk_gic_info gic_info[1] = {};
    size_t gic_count = countof(gic_info);
    if (fdt_walk_find_gic_info(fdt, gic_info, &gic_count) != NO_ERROR) {
        gic_count = 0;
    }
#endif

    size_t roots_added = 0;
    for (size_t i = 0; i < count; i++) {
        const struct fdt_walk_pcie_info *info = &pcie_info[i];
        LTRACEF("ecam base %#" PRIx64 ", len %#" PRIx64 ", bus_start %hhu, bus_end %hhu\n", info->ecam_base,
                info->ecam_len, info->bus_start, info->bus_end);

        if (info->ecam_len == 0) {
            continue;
        }

        // each pcie node gets its own segment: they each have a private ecam aperture and
        // bus number space. (the device tree may carry a linux,pci-domain property that
        // would be the authoritative number, which is not parsed yet)
        const uint16_t segment = i;

        dprintf(INFO, "PCIE: initializing pcie segment %u with ecam at %#" PRIx64 " found in FDT\n",
                segment, info->ecam_base);
        err = pci_init_ecam(info->ecam_base, segment, info->bus_start, info->bus_end);
        if (err != NO_ERROR) {
            printf("PCIE: failed to initialize ecam for segment %u, error %d\n", segment, err);
            continue;
        }

        // describe the root to the bus manager, with the windows it can hand out
        struct pci_root_window windows[5];
        size_t num_windows = 0;
        if (info->io_len > 0) {
            // we can only deal with a mapping of io base 0 to the mmio base
            DEBUG_ASSERT(info->io_base == 0);
            windows[num_windows++] = (struct pci_root_window){
                .type = PCI_RESOURCE_IO_RANGE,
                .base = info->io_base,
                .size = info->io_len,
                .translation_offset = info->io_base_mmio - info->io_base,
                .prefetchable = false,
            };
        }
        if (info->mmio_len > 0) {
            windows[num_windows++] = (struct pci_root_window){
                .type = PCI_RESOURCE_MMIO_RANGE,
                .base = info->mmio_base,
                .size = info->mmio_len,
                .translation_offset = 0,
                .prefetchable = false,
            };
        }
        if (info->mmio_prefetch_len > 0) {
            windows[num_windows++] = (struct pci_root_window){
                .type = PCI_RESOURCE_MMIO_RANGE,
                .base = info->mmio_prefetch_base,
                .size = info->mmio_prefetch_len,
                .translation_offset = 0,
                .prefetchable = true,
            };
        }
        if (sizeof(void *) >= 8 && info->mmio64_len > 0) {
            windows[num_windows++] = (struct pci_root_window){
                .type = PCI_RESOURCE_MMIO64_RANGE,
                .base = info->mmio64_base,
                .size = info->mmio64_len,
                .translation_offset = 0,
                .prefetchable = false,
            };
        }
        if (sizeof(void *) >= 8 && info->mmio64_prefetch_len > 0) {
            windows[num_windows++] = (struct pci_root_window){
                .type = PCI_RESOURCE_MMIO64_RANGE,
                .base = info->mmio64_prefetch_base,
                .size = info->mmio64_prefetch_len,
                .translation_offset = 0,
                .prefetchable = true,
            };
        }
        DEBUG_ASSERT(num_windows <= countof(windows));

        struct pci_root_desc desc = {
            .segment = segment,
            .bus_start = info->bus_start,
            .bus_end = info->bus_end,
            .windows = windows,
            .num_windows = num_windows,
            .intx_route = info->intx_map_count > 0 ? fdt_pci_intx_route : NULL,
            .intx_cookie = const_cast<struct fdt_walk_pcie_info *>(info),
            .msi_ops = NULL,
            .msi_cookie = NULL,
        };
#if WITH_DEV_INTERRUPT_ARM_GIC
        fdt_pci_msi_route *msi_route = fdt_pci_make_msi_route(info, gic_info, gic_count);
        if (msi_route) {
            desc.msi_ops = &fdt_pci_msi_ops;
            desc.msi_cookie = msi_route;
            dprintf(INFO, "PCIE: segment %u routes MSI through its msi-map to the GIC\n", segment);
        }
#endif
        if (info->intx_map_count > 0) {
            dprintf(INFO, "PCIE: segment %u routes INTx through its interrupt-map (%zu entries)\n",
                    segment, info->intx_map_count);
        }
        for (size_t j = 0; j < info->msi_map_count; j++) {
            const auto &m = info->msi_map[j];
            dprintf(INFO, "PCIE: segment %u msi-map rid %#x..%#x -> phandle %#x device id %#x\n",
                    segment, m.rid_base, m.rid_base + m.length - 1, m.controller_phandle, m.msi_base);
        }
        err = pci_bus_mgr_add_root(&desc);
        if (err != NO_ERROR) {
            printf("PCIE: failed to add root for segment %u, error %d\n", segment, err);
            continue;
        }
        roots_added++;
    }

    if (roots_added == 0) {
        free(pcie_info);
        return ERR_NOT_FOUND;
    }
    return NO_ERROR;
}
#endif

status_t fdtwalk_setup_rng_seed(void *fdt) {
    if (fdt_check_header(fdt) != 0) {
        LTRACEF("invalid FDT header\n");
        return ERR_NOT_FOUND;
    }

    const int chosen_offset = fdt_path_offset(fdt, "/chosen");
    if (chosen_offset < 0) {
        LTRACEF("no /chosen node in FDT\n");
        return ERR_NOT_FOUND;
    }

    int len = 0;
    void *seed = fdt_getprop_w(fdt, chosen_offset, "rng-seed", &len);
    if (!seed || len <= 0) {
        LTRACEF("no rng-seed in /chosen node\n");
        return ERR_NOT_FOUND;
    }

    dprintf(INFO, "FDT: %d byte random number seed\n", len);
    rand_add_seed(seed, len);

    // A seed is good for one use. A UEFI payload that is handed this device tree gets one of its
    // own, which says nothing about the state of our generator.
    arc4random_buf(seed, len);
    return NO_ERROR;
}

#if WITH_LIB_CMDLINE
// Helper to initialize cmdline library from device tree /chosen node
status_t fdtwalk_setup_cmdline(const void *fdt) {
    if (fdt_check_header(fdt) != 0) {
        LTRACEF("invalid FDT header\n");
        return ERR_NOT_FOUND;
    }

    // Find the /chosen node
    int chosen_offset = fdt_path_offset(fdt, "/chosen");
    if (chosen_offset < 0) {
        LTRACEF("no /chosen node in FDT\n");
        return ERR_NOT_FOUND;
    }

    // Look for the bootargs property
    int len = 0;
    const char *bootargs = (const char *)fdt_getprop(fdt, chosen_offset, "bootargs", &len);
    if (!bootargs || len <= 0) {
        LTRACEF("no bootargs in /chosen node\n");
        return ERR_NOT_FOUND;
    }

    dprintf(SPEW, "FDT: bootargs = \"%s\" (len %d)\n", bootargs, len);

    // Initialize the cmdline library
    status_t err = cmdline_init(bootargs, len - 1); // len includes null terminator, subtract it
    if (err == ERR_ALREADY_STARTED) {
        LTRACEF("cmdline already initialized\n");
        return NO_ERROR; // not an error if already initialized
    }
    if (err != NO_ERROR) {
        dprintf(INFO, "FDT: failed to initialize cmdline: %d\n", err);
        return err;
    }

    dprintf(INFO, "FDT: initialized cmdline from device tree\n");
    return NO_ERROR;
}
#else
// Stub when cmdline library is not available
static inline status_t fdtwalk_setup_cmdline(const void *fdt) {
    return ERR_NOT_SUPPORTED;
}
#endif

#if WITH_DEV_INTERRUPT_ARM_GIC
// Implementation for setting up ARM GIC interrupt controller from FDT
status_t fdtwalk_setup_gic(const void *fdt) {
    struct fdt_walk_gic_info gic_info[4] = {};

    size_t count = countof(gic_info);
    status_t err = fdt_walk_find_gic_info(fdt, gic_info, &count);

    LTRACEF("fdt_walk_find_gic_info returns %d, count %zu\n", err, count);

    if (err == NO_ERROR) {
        for (size_t i = 0; i < count; i++) {
            dprintf(INFO, "FDT: found gic version %hhu\n", gic_info[i].gic_version);
            arm_gic_init_info init_info = {};

            if (gic_info[i].gic_version == 2) {
                dprintf(INFO, "FDT: GICv2 distributor base %#" PRIx64 ", len %#" PRIx64 "\n",
                       gic_info[i].v2.distributor_base, gic_info[i].v2.distributor_len);
                dprintf(INFO, "FDT: GICv2 cpu interface base %#" PRIx64 ", len %#" PRIx64 "\n",
                       gic_info[i].v2.cpu_interface_base, gic_info[i].v2.cpu_interface_len);
                init_info.gic_revision = 2;
                init_info.gicd_paddr = gic_info[i].v2.distributor_base;
                init_info.gicd_size = gic_info[i].v2.distributor_len;
                init_info.gicc_paddr = gic_info[i].v2.cpu_interface_base;
                init_info.gicc_size = gic_info[i].v2.cpu_interface_len;
            } else if (gic_info[i].gic_version == 3) {
                dprintf(INFO, "FDT: GICv3 distributor base %#" PRIx64 ", len %#" PRIx64 "\n",
                       gic_info[i].v3.distributor_base, gic_info[i].v3.distributor_len);
                dprintf(INFO, "FDT: GICv3 redistributor base %#" PRIx64 ", len %#" PRIx64 "\n",
                       gic_info[i].v3.redistributor_base, gic_info[i].v3.redistributor_len);
                dprintf(INFO, "FDT: GICv3 cpu interface base %#" PRIx64 ", len %#" PRIx64 "\n",
                       gic_info[i].v3.cpu_interface_base, gic_info[i].v3.cpu_interface_len);
                dprintf(INFO, "FDT: GICv3 hypervisor interface base %#" PRIx64 ", len %#" PRIx64 "\n",
                       gic_info[i].v3.hypervisor_interface_base, gic_info[i].v3.hypervisor_interface_len);
                dprintf(INFO, "FDT: GICv3 virtual interface base %#" PRIx64 ", len %#" PRIx64 "\n",
                       gic_info[i].v3.virtual_interface_base, gic_info[i].v3.virtual_interface_len);
                init_info.gic_revision = 3;
                init_info.gicd_paddr = gic_info[i].v3.distributor_base;
                init_info.gicd_size = gic_info[i].v3.distributor_len;
                init_info.gicr_paddr = gic_info[i].v3.redistributor_base;
                init_info.gicr_size = gic_info[i].v3.redistributor_len;
                init_info.gicc_paddr = gic_info[i].v3.cpu_interface_base;
                init_info.gicc_size = gic_info[i].v3.cpu_interface_len;
            }

            for (size_t j = 0; j < gic_info[i].v2m_count; j++) {
                dprintf(INFO, "FDT: GICv2m frame[%zu] base %#" PRIx64 ", len %#" PRIx64 "\n",
                        j, gic_info[i].v2m_frame[j].base, gic_info[i].v2m_frame[j].len);
                if (init_info.v2m_count < countof(init_info.v2m)) {
                    init_info.v2m[init_info.v2m_count].paddr = gic_info[i].v2m_frame[j].base;
                    init_info.v2m[init_info.v2m_count].size = gic_info[i].v2m_frame[j].len;
                    init_info.v2m_count++;
                }
            }
            for (size_t j = 0; j < gic_info[i].its_count; j++) {
                dprintf(INFO, "FDT: GICv3 ITS[%zu] base %#" PRIx64 ", len %#" PRIx64 "\n",
                        j, gic_info[i].its[j].base, gic_info[i].its[j].len);
                if (gic_info[i].gic_version == 3 && init_info.its_count < countof(init_info.its)) {
                    init_info.its[init_info.its_count].paddr = gic_info[i].its[j].base;
                    init_info.its[init_info.its_count].size = gic_info[i].its[j].len;
                    init_info.its_count++;
                }
            }

            arm_gic_init_map(&init_info);

            // TODO: handle multiple GICs
            return NO_ERROR;
        }
    }

    return err;
}
#endif
