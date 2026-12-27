/*
 * Copyright (c) 2026 Kelvin Zhang
 *
 * Use of this source code is governed by a MIT-style license that can be
 * found in the LICENSE file or at https://opensource.org/licenses/MIT
 */

#include <arch/mmu.h>
#include <kernel/vm.h>
#include <lib/unittest.h>
#include <lk/err.h>
#include <stdlib.h>
#include <string.h>

#include "../defer.h"
#include "../memory_protocols.h"
#include "../uefi_platform.h"

namespace {

size_t free_page_count() {
    size_t count = 0;
    pmm_arena_t *arena;
    list_for_every_entry(get_arena_list(), arena, pmm_arena_t, node) {
        count += arena->free_count;
    }
    return count;
}

bool fixed_address_allocation() {
    BEGIN_TEST;
    reset_heap();
    const size_t before = free_page_count();
    void *allocation = nullptr;
    struct list_node blocker;
    list_initialize(&blocker);
    DEFER {
        if (allocation) free_pages(allocation, 3);
        pmm_free(&blocker);
        reset_heap();
    };

    auto *aspace = set_boot_aspace();
    ASSERT_NONNULL(aspace, "UEFI address space");

    // Find four consecutive free pages, then choose a three-page subrange that
    // is deliberately not aligned for the fallback allocator. Returning this
    // exact address therefore proves that the fixed-address path succeeded.
    struct list_node probe;
    list_initialize(&probe);
    DEFER { pmm_free(&probe); };
    paddr_t probe_pa = 0;
    ASSERT_EQ(4u, pmm_alloc_contiguous(4, PAGE_SIZE_SHIFT, &probe_pa, &probe),
              "find free physical range");
    const paddr_t requested =
            IS_ALIGNED(probe_pa, 2 * PAGE_SIZE) ? probe_pa + PAGE_SIZE : probe_pa;
    ASSERT_FALSE(IS_ALIGNED(requested, 2 * PAGE_SIZE),
                 "requested range bypasses fallback alignment");
    ASSERT_EQ(4u, pmm_free(&probe), "release probe range");

    allocation = alloc_page(reinterpret_cast<void *>(requested), 3 * PAGE_SIZE,
                            PAGE_SIZE_SHIFT + 1);
    ASSERT_EQ(reinterpret_cast<void *>(requested), allocation, "fixed physical address");
    for (size_t i = 0; i < 3; ++i) {
        paddr_t mapped = 0;
        uint flags = 0;
        vmm_aspace_lock(aspace);
        const status_t status = arch_mmu_query(
                &aspace->arch_aspace, reinterpret_cast<vaddr_t>(allocation) + i * PAGE_SIZE,
                &mapped, &flags);
        vmm_aspace_unlock(aspace);
        ASSERT_EQ(NO_ERROR, status, "fixed range is mapped");
        ASSERT_EQ(requested + i * PAGE_SIZE, mapped, "identity mapping");
        ASSERT_EQ(ARCH_MMU_FLAG_PERM_READ | ARCH_MMU_FLAG_PERM_WRITE,
                  flags & ARCH_MMU_FLAG_PERM_RWX_MASK, "fixed range is RW/NX");
    }
    memset(allocation, 0xa5, 3 * PAGE_SIZE);
    ASSERT_EQ(EFI_STATUS_SUCCESS, free_pages(allocation, 3), "free fixed range");
    allocation = nullptr;

    // Occupying the middle page forces pmm_alloc_range() to return a partial
    // prefix. The prefix must be returned before falling back elsewhere.
    ASSERT_EQ(1u, pmm_alloc_range(requested + PAGE_SIZE, 1, &blocker),
              "reserve collision page");
    allocation = alloc_page(reinterpret_cast<void *>(requested), 3 * PAGE_SIZE,
                            PAGE_SIZE_SHIFT + 1);
    ASSERT_NONNULL(allocation, "fallback allocation");
    ASSERT_NE(reinterpret_cast<void *>(requested), allocation,
              "partial fixed range must fall back");
    ASSERT_EQ(EFI_STATUS_SUCCESS, free_pages(allocation, 3), "free fallback range");
    allocation = nullptr;
    ASSERT_EQ(1u, pmm_free(&blocker), "release collision page");

    // The physical range is free, but its virtual address is already reserved.
    // Mapping failure must return those physical pages without falling back.
    {
        ASSERT_EQ(NO_ERROR,
                  vmm_reserve_space(aspace, "uefi_test_collision", 3 * PAGE_SIZE, requested),
                  "reserve fixed virtual range");
        DEFER { vmm_free_region(aspace, requested); };
        const size_t before_failed_mapping = free_page_count();
        allocation = alloc_page(reinterpret_cast<void *>(requested), 3 * PAGE_SIZE,
                                PAGE_SIZE_SHIFT + 1);
        ASSERT_NULL(allocation, "occupied virtual range rejects mapping");
        ASSERT_EQ(before_failed_mapping, free_page_count(),
                  "failed mapping returns physical pages");
    }

    reset_heap();
    ASSERT_EQ(before, free_page_count(), "allocation paths leak no PMM pages");
    END_TEST;
}

bool allocate_pages_permissions() {
    BEGIN_TEST;
    DEFER { reset_heap(); };
    ASSERT_NONNULL(set_boot_aspace(), "UEFI address space");
    const EfiMemoryType types[] = {
            EFI_MEMORY_TYPE_LOADER_CODE, EFI_MEMORY_TYPE_BOOT_SERVICES_CODE,
            EFI_MEMORY_TYPE_RUNTIME_SERVICES_CODE, EFI_MEMORY_TYPE_LOADER_DATA,
            EFI_MEMORY_TYPE_BOOT_SERVICES_DATA, EFI_MEMORY_TYPE_RUNTIME_SERVICES_DATA,
            EFI_MEMORY_TYPE_CONVENTIONAL_MEMORY};
    for (const auto type : types) {
        EfiPhysicalAddr address = 0;
        DEFER {
            if (address) free_pages(reinterpret_cast<void *>(address), 1);
        };
        ASSERT_EQ(EFI_STATUS_SUCCESS,
                  allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_ANY_PAGES, type, 1, &address),
                  "allocate EFI page");
        auto *memory = reinterpret_cast<void *>(address);
        memset(memory, 0xa5, PAGE_SIZE);
        uint flags = 0;
        auto *aspace = set_boot_aspace();
        vmm_aspace_lock(aspace);
        const status_t result = arch_mmu_query(&aspace->arch_aspace, address, nullptr, &flags);
        vmm_aspace_unlock(aspace);
        ASSERT_EQ(NO_ERROR, result, "query EFI allocation");
        const uint expected = ARCH_MMU_FLAG_PERM_READ | ARCH_MMU_FLAG_PERM_WRITE |
                ((type == EFI_MEMORY_TYPE_LOADER_CODE ||
                  type == EFI_MEMORY_TYPE_BOOT_SERVICES_CODE ||
                  type == EFI_MEMORY_TYPE_RUNTIME_SERVICES_CODE)
                         ? ARCH_MMU_FLAG_PERM_EXECUTE : 0);
        ASSERT_EQ(expected, flags & ARCH_MMU_FLAG_PERM_RWX_MASK,
                  "only EFI code allocations are RWX");
        ASSERT_EQ(EFI_STATUS_SUCCESS, free_pages(memory, 1), "free EFI allocation");
        address = 0;
    }
    constexpr size_t kLargePages = 4 * 1024 * 1024 / PAGE_SIZE;
    EfiPhysicalAddr large_code = 0;
    DEFER {
        if (large_code) free_pages(reinterpret_cast<void *>(large_code), kLargePages);
    };
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_ANY_PAGES,
                             EFI_MEMORY_TYPE_LOADER_CODE, kLargePages, &large_code),
              "allocate large EFI code range");
    const size_t offsets[] = {0, 2 * 1024 * 1024, 4 * 1024 * 1024 - PAGE_SIZE};
    for (const size_t offset : offsets) {
        uint flags = 0;
        auto *aspace = set_boot_aspace();
        vmm_aspace_lock(aspace);
        const status_t result = arch_mmu_query(&aspace->arch_aspace, large_code + offset,
                                               nullptr, &flags);
        vmm_aspace_unlock(aspace);
        ASSERT_EQ(NO_ERROR, result, "query large EFI code range");
        ASSERT_EQ(ARCH_MMU_FLAG_PERM_RWX_MASK, flags & ARCH_MMU_FLAG_PERM_RWX_MASK,
                  "large EFI code allocation is RWX throughout");
    }
    ASSERT_EQ(EFI_STATUS_SUCCESS, free_pages(reinterpret_cast<void *>(large_code), kLargePages),
              "free large EFI code range");
    large_code = 0;
    EfiPhysicalAddr address = 0;
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_ANY_PAGES,
                             EFI_MEMORY_TYPE_LOADER_CODE, 0, &address),
              "zero pages rejected");
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_ANY_PAGES,
                             EFI_MEMORY_TYPE_LOADER_CODE, SIZE_MAX / PAGE_SIZE + 1, &address),
              "overflowing page count rejected");
    END_TEST;
}

bool memory_map_uses_efi_page_size() {
    BEGIN_TEST;
    size_t map_size = 0;
    size_t map_key = 0;
    size_t desc_size = 0;
    uint32_t desc_version = 0;
    ASSERT_EQ(EFI_STATUS_BUFFER_TOO_SMALL,
              get_physical_memory_map(&map_size, nullptr, &map_key, &desc_size,
                                      &desc_version),
              "size probe reports required bytes");
    ASSERT_GT(map_size, 0u, "at least one PMM arena");
    ASSERT_EQ(sizeof(EfiMemoryDescriptor), desc_size, "descriptor size");
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              get_physical_memory_map(&map_size, nullptr, &map_key, &desc_size,
                                      &desc_version),
              "non-empty NULL map rejected");

    auto *descs = static_cast<EfiMemoryDescriptor *>(malloc(map_size));
    ASSERT_NONNULL(descs, "memory map buffer");
    DEFER { free(descs); };
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              get_physical_memory_map(&map_size, descs, &map_key, &desc_size,
                                      &desc_version),
              "fetch physical memory map");

    size_t i = 0;
    pmm_arena_t *arena;
    list_for_every_entry(get_arena_list(), arena, pmm_arena_t, node) {
        ASSERT_LT(i, map_size / desc_size, "descriptor count matches arenas");
        ASSERT_EQ(arena->base, descs[i].physical_start, "arena physical base");
        ASSERT_EQ(arena->size / EFI_PAGE_SIZE, descs[i].number_of_pages,
                  "descriptor counts 4 KiB EFI pages");
        i++;
    }
    ASSERT_EQ(map_size / desc_size, i, "no trailing descriptors");
    END_TEST;
}

bool allocate_pages_types_and_pool_guards() {
    BEGIN_TEST;
    reset_heap();
    const size_t before = free_page_count();
    DEFER { reset_heap(); };

    // Invalid sizes return nullptr without leaking PMM pages.
    ASSERT_NULL(alloc_page(0), "zero-byte alloc_page rejected");
    ASSERT_NULL(alloc_page(SIZE_MAX), "overflowing alloc_page rejected");
    // free_pool(nullptr) must not lazily allocate the 300 MiB UEFI heap.
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER, free_pool(nullptr),
              "free_pool rejects null");
    ASSERT_EQ(before, free_page_count(),
              "invalid alloc_page/free_pool allocate no pages");

    ASSERT_NONNULL(set_boot_aspace(), "UEFI address space");

    EfiPhysicalAddr addr = 0;
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              allocate_pages(EFI_ALLOCATOR_TYPE_MAX_ALLOCATE_TYPE,
                             EFI_MEMORY_TYPE_LOADER_DATA, 1, &addr),
              "invalid allocator type rejected");

    // ALLOCATE_ADDRESS is unsupported and must leave *memory untouched.
    addr = 0x42000000;
    ASSERT_EQ(EFI_STATUS_UNSUPPORTED,
              allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_ADDRESS,
                             EFI_MEMORY_TYPE_LOADER_DATA, 1, &addr),
              "ALLOCATE_ADDRESS returns UNSUPPORTED");
    ASSERT_EQ(static_cast<EfiPhysicalAddr>(0x42000000), addr,
              "unsupported ALLOCATE_ADDRESS leaves *memory untouched");

    // ALLOCATE_MAX_ADDRESS enforces the caller's actual upper bound rather than
    // rejecting every address under 4 GiB.
    EfiPhysicalAddr too_small = PAGE_SIZE - 1;
    ASSERT_EQ(EFI_STATUS_OUT_OF_RESOURCES,
              allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_MAX_ADDRESS,
                             EFI_MEMORY_TYPE_LOADER_DATA, 1, &too_small),
              "max address smaller than one page rejected");

    EfiPhysicalAddr below_ram = 0x10000;
    ASSERT_EQ(EFI_STATUS_OUT_OF_RESOURCES,
              allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_MAX_ADDRESS,
                             EFI_MEMORY_TYPE_LOADER_DATA, 1, &below_ram),
              "max address below RAM returns OUT_OF_RESOURCES");

    // Pick the top of the highest PMM arena (below 4 GiB on QEMU arm64).
    EfiPhysicalAddr arena_top = 0;
    pmm_arena_t *arena;
    list_for_every_entry(get_arena_list(), arena, pmm_arena_t, node) {
        const EfiPhysicalAddr top = arena->base + arena->size - 1;
        if (top > arena_top) {
            arena_top = top;
        }
    }
    ASSERT_GT(arena_top, 0u, "found PMM arena");
    EfiPhysicalAddr max_addr = arena_top;
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              allocate_pages(EFI_ALLOCATOR_TYPE_ALLOCATE_MAX_ADDRESS,
                             EFI_MEMORY_TYPE_LOADER_DATA, 2, &max_addr),
              "ALLOCATE_MAX_ADDRESS succeeds within arena");
    DEFER {
        if (max_addr != 0) free_pages(reinterpret_cast<void *>(max_addr), 2);
    };
    ASSERT_LE(max_addr + 2 * PAGE_SIZE - 1, arena_top,
              "allocated range ends within max address");
    ASSERT_EQ(EFI_STATUS_SUCCESS,
              free_pages(reinterpret_cast<void *>(max_addr), 2),
              "free ALLOCATE_MAX_ADDRESS range");
    max_addr = 0;

    // Null output pointers on GblEfiBootMemoryProtocol::get_boot_buffer.
    auto *boot_mem = open_boot_memory_protocol();
    ASSERT_NONNULL(boot_mem);
    size_t buf_size = 0;
    void *buf_addr = nullptr;
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              boot_mem->get_boot_buffer(
                  boot_mem, GBL_EFI_BOOT_BUFFER_TYPE_FDT, nullptr, &buf_addr),
              "get_boot_buffer rejects null size");
    ASSERT_EQ(EFI_STATUS_INVALID_PARAMETER,
              boot_mem->get_boot_buffer(
                  boot_mem, GBL_EFI_BOOT_BUFFER_TYPE_FDT, &buf_size, nullptr),
              "get_boot_buffer rejects null addr");

    reset_heap();
    ASSERT_EQ(before, free_page_count(), "no PMM page leaks");
    END_TEST;
}

}  // namespace

BEGIN_TEST_CASE(uefi_memory_protocols)
RUN_TEST(fixed_address_allocation)
RUN_TEST(allocate_pages_permissions)
RUN_TEST(memory_map_uses_efi_page_size)
RUN_TEST(allocate_pages_types_and_pool_guards)
END_TEST_CASE(uefi_memory_protocols)
