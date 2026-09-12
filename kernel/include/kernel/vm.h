// Copyright (c) 2014 Travis Geiselbrecht
//
// Use of this source code is governed by a MIT-style
// license that can be found in the LICENSE file or at
// https://opensource.org/licenses/MIT
#pragma once

// some assembly #defines, need to match the structure below
#if IS_64BIT
#define __MMU_INITIAL_MAPPING_PHYS_OFFSET 0
#define __MMU_INITIAL_MAPPING_VIRT_OFFSET 8
#define __MMU_INITIAL_MAPPING_SIZE_OFFSET 16
#define __MMU_INITIAL_MAPPING_FLAGS_OFFSET 24
#define __MMU_INITIAL_MAPPING_SIZE        40
#else
#define __MMU_INITIAL_MAPPING_PHYS_OFFSET 0
#define __MMU_INITIAL_MAPPING_VIRT_OFFSET 4
#define __MMU_INITIAL_MAPPING_SIZE_OFFSET 8
#define __MMU_INITIAL_MAPPING_FLAGS_OFFSET 12
#define __MMU_INITIAL_MAPPING_SIZE        20
#endif

// flags for initial mapping struct
#define MMU_INITIAL_MAPPING_TEMPORARY     (0x1)
#define MMU_INITIAL_MAPPING_FLAG_UNCACHED (0x2)
#define MMU_INITIAL_MAPPING_FLAG_DEVICE   (0x4)
#define MMU_INITIAL_MAPPING_FLAG_DYNAMIC  (0x8)  // entry has to be patched up by platform_reset

#if !ARCH_HAS_MMU
#error ARCH needs to declare mmu support
#endif

#ifndef ASSEMBLY

#include <arch.h>
#include <arch/mmu.h>
#include <lk/compiler.h>
#include <lk/list.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/types.h>

__BEGIN_CDECLS

#define PAGE_ALIGN(x) ALIGN(x, PAGE_SIZE)
#define IS_PAGE_ALIGNED(x) IS_ALIGNED(x, PAGE_SIZE)

struct list_node *get_arena_list(void);

struct mmu_initial_mapping {
    paddr_t phys;
    vaddr_t virt;
    size_t  size;
    unsigned int flags;
    const char *name;
};

// Assert that the assembly offset macros above match this struct.
STATIC_ASSERT(__offsetof(struct mmu_initial_mapping, phys) == __MMU_INITIAL_MAPPING_PHYS_OFFSET);
STATIC_ASSERT(__offsetof(struct mmu_initial_mapping, virt) == __MMU_INITIAL_MAPPING_VIRT_OFFSET);
STATIC_ASSERT(__offsetof(struct mmu_initial_mapping, size) == __MMU_INITIAL_MAPPING_SIZE_OFFSET);
STATIC_ASSERT(__offsetof(struct mmu_initial_mapping, flags) == __MMU_INITIAL_MAPPING_FLAGS_OFFSET);
STATIC_ASSERT(sizeof(struct mmu_initial_mapping) == __MMU_INITIAL_MAPPING_SIZE);

// Platform or target must fill out one of these to set up the initial memory map
// for kernel and enough IO space to boot.
extern struct mmu_initial_mapping mmu_initial_mappings[];

// core per page structure
typedef struct vm_page {
    struct list_node node;

    uint flags : 8;
    uint ref : 24;
} vm_page_t;

#define VM_PAGE_FLAG_NONFREE  (0x1)

// Kernel address space
// Must be declared by the platform or architecture.
#ifndef KERNEL_ASPACE_BASE
#error KERNEL_ASPACE_BASE must be defined
#endif
#ifndef KERNEL_ASPACE_SIZE
#error KERNEL_ASPACE_SIZE must be defined
#endif

STATIC_ASSERT(KERNEL_ASPACE_BASE + (KERNEL_ASPACE_SIZE - 1) > KERNEL_ASPACE_BASE);

static inline bool is_kernel_address(vaddr_t va) {
    return (va >= (vaddr_t)KERNEL_ASPACE_BASE && va <= ((vaddr_t)KERNEL_ASPACE_BASE + ((vaddr_t)KERNEL_ASPACE_SIZE - 1)));
}

// user address space, defaults to below kernel space with a 16MB guard gap on either side
#ifndef USER_ASPACE_BASE
#define USER_ASPACE_BASE ((vaddr_t)0x01000000UL)
#endif
#ifndef USER_ASPACE_SIZE
#define USER_ASPACE_SIZE ((vaddr_t)KERNEL_ASPACE_BASE - USER_ASPACE_BASE - 0x01000000UL)
#endif

STATIC_ASSERT(USER_ASPACE_BASE + (USER_ASPACE_SIZE - 1) > USER_ASPACE_BASE);

static inline bool is_user_address(vaddr_t va) {
    return (va >= USER_ASPACE_BASE && va <= (USER_ASPACE_BASE + (USER_ASPACE_SIZE - 1)));
}

// physical allocator
typedef struct pmm_arena {
    struct list_node node;
    const char *name;

    uint flags;
    uint priority;

    paddr_t base;
    size_t  size;

    size_t free_count;

    struct vm_page *page_array;
    struct list_node free_list;
} pmm_arena_t;

#define PMM_ARENA_FLAG_KMAP (0x1) // this arena is already mapped and useful for kallocs

// Add a pre-filled memory arena to the physical allocator.
status_t pmm_add_arena(pmm_arena_t *arena) __NONNULL((1));

// Allocate count pages of physical memory, adding to the tail of the passed list.
// The list must be initialized.
// Returns the number of pages allocated.
size_t pmm_alloc_pages(uint count, struct list_node *list) __NONNULL((2));

// Allocate a single page, not on any list.
vm_page_t *pmm_alloc_page(void);

// Allocate a specific range of physical pages, adding to the tail of the passed list.
// The list must be initialized.
// Returns the number of pages allocated.
size_t pmm_alloc_range(paddr_t address, uint count, struct list_node *list) __NONNULL((3));

// Free a list of physical pages.
// Returns the number of pages freed.
size_t pmm_free(struct list_node *list) __NONNULL((1));

// Helper routine for the above.
size_t pmm_free_page(vm_page_t *page) __NONNULL((1));

// Allocate a run of contiguous pages, aligned on log2 byte boundary (0-31)
// If the optional physical address pointer is passed, return the address.
// If the optional list is passed, append the allocate page structures to the tail of the list.
size_t pmm_alloc_contiguous(uint count, uint8_t align_log2, paddr_t *pa, struct list_node *list);

// Allocate a run of pages out of the kernel area and return the pointer in kernel space.
// If the optional list is passed, append the allocate page structures to the tail of the list.
void *pmm_alloc_kpages(uint count, struct list_node *list);

// Helper routine for pmm_alloc_kpages.
static inline void *pmm_alloc_kpage(void) { return pmm_alloc_kpages(1, NULL); }

size_t pmm_free_kpages(void *ptr, uint count);

// physical to virtual, through the initial mappings that are not temporary
void *paddr_to_kvaddr_search(paddr_t pa);

// The first initial mapping is the physmap on nearly every platform and takes
// nearly every lookup, so it is tested inline before the search runs. Page
// table walkers call this at every level.
static inline void *paddr_to_kvaddr(paddr_t pa) {
    const struct mmu_initial_mapping *map = &mmu_initial_mappings[0];
    if (!(map->flags & MMU_INITIAL_MAPPING_TEMPORARY) && pa - map->phys < map->size) {
        return (void *)(map->virt + (pa - map->phys));
    }
    return paddr_to_kvaddr_search(pa);
}

// Page table accounting, a test hook for the arch mmu code. One thread at a time
// is tracked: vm_ptable_track(true) makes it the caller, with its counts at zero
// and no budget, and vm_ptable_track(false) stops, which the thread must do before
// it exits. Tables other threads allocate or free are neither counted nor refused.
//
// The arch side: each page table allocator calls vm_ptable_budget_take() first and
// fails if it returns false, and vm_ptable_freed() says how many table pages were
// handed back. Root tables are not reported when an aspace is destroyed.
//
// The test side: vm_ptable_budget_set(n) fails the tracked thread's allocations
// once n more have gone through, -1 lifts the limit, and vm_ptable_counts() reads
// how many it has allocated and freed since tracking started.
#if LK_DEBUGLEVEL > 0
void vm_ptable_track(bool on);
void vm_ptable_budget_set(int count);
void vm_ptable_counts(size_t *allocs, size_t *frees);
bool vm_ptable_budget_take(void);
void vm_ptable_freed(size_t count);
#else
static inline bool vm_ptable_budget_take(void) { return true; }
static inline void vm_ptable_freed(size_t count) {}
#endif

// a hint as to which virtual addresses will be returned by pmm_alloc_kpages
void *kvaddr_get_range(size_t *size_return);

// virtual to physical
paddr_t vaddr_to_paddr(void *va);

// A physically contiguous piece of a virtual buffer.
struct vm_pa_run {
    paddr_t address;
    size_t length;
};

// Split the virtual buffer [va, va + len) into physically contiguous runs, merging
// pages that happen to be adjacent, with no run longer than max_run_len (0 = unlimited).
// On entry *run_count holds the capacity of runs; on return the number filled in.
// Fails with ERR_NOT_ENOUGH_BUFFER if more runs are needed and ERR_INVALID_ARGS if
// any page is not mapped. For handing a buffer to a DMA engine's descriptor list.
status_t vm_va_to_pa_runs(const void *va, size_t len, size_t max_run_len,
                          struct vm_pa_run *runs, size_t *run_count);

// vm_page_t to physical address
paddr_t vm_page_to_paddr(const vm_page_t *page);

// paddr to vm_page_t
vm_page_t *paddr_to_vm_page(paddr_t addr);

// virtual allocator
typedef struct vmm_aspace {
    struct list_node node;
    char name[32];

    uint flags;

    vaddr_t base;
    size_t  size;

    struct list_node region_list;

    arch_aspace_t arch_aspace;
} vmm_aspace_t;

#define VMM_ASPACE_FLAG_KERNEL 0x1

typedef struct vmm_region {
    struct list_node node;
    char name[32];

    uint flags;
    uint arch_mmu_flags;

    vaddr_t base;
    size_t  size;

    struct list_node page_list;
} vmm_region_t;

#define VMM_REGION_FLAG_RESERVED 0x1
#define VMM_REGION_FLAG_PHYSICAL 0x2

// grab a handle to the kernel address space
extern vmm_aspace_t _kernel_aspace;
static inline vmm_aspace_t *vmm_get_kernel_aspace(void) {
    return &_kernel_aspace;
}

// virtual to container address space
struct vmm_aspace *vaddr_to_aspace(void *ptr);

// reserve a chunk of address space to prevent allocations from that space
status_t vmm_reserve_space(vmm_aspace_t *aspace, const char *name, size_t size, vaddr_t vaddr)
__NONNULL((1));

// The lock the vmm holds around every arch_mmu_map/unmap/protect it makes on an
// aspace. A caller that reaches past the vmm to call those itself holds it across
// each call, which is how it meets "the caller serializes" in arch/mmu.h. It is
// not recursive, so nothing in the vmm may be called with it held.
void vmm_aspace_lock(vmm_aspace_t *aspace) __NONNULL((1));
void vmm_aspace_unlock(vmm_aspace_t *aspace) __NONNULL((1));

// Reserve size bytes of address space wherever vmm_alloc would place them, aligned
// to 1 << align_log2, with nothing mapped behind it; returns the base in *va. The
// caller maps into it with arch_mmu_map() under vmm_aspace_lock(). vmm_free_region()
// unmaps whatever is still mapped there, but the pages behind it are the caller's.
status_t vmm_reserve_range(vmm_aspace_t *aspace, const char *name, size_t size,
                           uint8_t align_log2, vaddr_t *va)
__NONNULL((1, 5));

// allocate a region of virtual space that maps a physical piece of address space.
// the physical pages that back this are not allocated from the pmm.
status_t vmm_alloc_physical(vmm_aspace_t *aspace, const char *name, size_t size, void **ptr, uint8_t align_log2, paddr_t paddr, uint vmm_flags, uint arch_mmu_flags)
__NONNULL((1));

// allocate a region of memory backed by newly allocated contiguous physical memory
status_t vmm_alloc_contiguous(vmm_aspace_t *aspace, const char *name, size_t size, void **ptr, uint8_t align_log2, uint vmm_flags, uint arch_mmu_flags)
__NONNULL((1));

// allocate a region of memory backed by newly allocated physical memory
status_t vmm_alloc(vmm_aspace_t *aspace, const char *name, size_t size, void **ptr, uint8_t align_log2, uint vmm_flags, uint arch_mmu_flags)
__NONNULL((1));

// Unmap previously allocated region and free physical memory pages backing it (if any)
status_t vmm_free_region(vmm_aspace_t *aspace, vaddr_t va);

// For the above region creation routines. Allocate virtual space at the passed in pointer.
#define VMM_FLAG_VALLOC_SPECIFIC 0x1

// allocate a new address space
status_t vmm_create_aspace(vmm_aspace_t **aspace, const char *name, uint flags)
__NONNULL((1));

// Destroy everything in the address space. Switches the current thread off it
// first; fails with ERR_BUSY while another cpu still has it loaded.
status_t vmm_free_aspace(vmm_aspace_t *aspace)
__NONNULL((1));

// internal routine by the scheduler to swap mmu contexts
void vmm_context_switch(vmm_aspace_t *oldspace, vmm_aspace_t *newaspace);

// set the current user aspace as active on the current thread.
// NULL is a valid argument, which unmaps the current user address space
vmm_aspace_t* vmm_set_active_aspace(vmm_aspace_t *aspace);

__END_CDECLS

#endif // !ASSEMBLY
