/*
 * Copyright (c) 2020 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#if RISCV_MMU

#include "arch/riscv/mmu.h"

#include <assert.h>
#include <atomic>
#include <string.h>
#include <lk/debug.h>
#include <lk/err.h>
#include <lk/trace.h>
#include <arch/ops.h>
#include <arch/mmu.h>
#include <arch/riscv.h>
#include <arch/riscv/csr.h>
#include <arch/riscv/feature.h>
#include <kernel/mp.h>
#include <kernel/vm.h>
#include <kernel/vm/asid.h>

#include "riscv_priv.h"

#define LOCAL_TRACE 0

// global, generally referenced in start.S

// the one main kernel top page table, used by the kernel address space
// when no user space is active. bottom user space parts are empty.
riscv_pte_t kernel_pgtable[RISCV_MMU_PT_ENTRIES] __ALIGNED(PAGE_SIZE);
paddr_t kernel_pgtable_phys; // filled in by start.S

// trampoline top level page table is like the kernel page table but additionally
// holds an identity map of the bottom RISCV_MMU_PHYSMAP_SIZE bytes of ram.
// used at early bootup and when starting secondary processors.
riscv_pte_t trampoline_pgtable[RISCV_MMU_PT_ENTRIES] __ALIGNED(PAGE_SIZE);
paddr_t trampoline_pgtable_phys; // filled in by start.S

// pre-allocated second level page tables, one page sized table per kernel
// entry of the top level table that no boot mapping fills with leaves. Every
// kernel top level entry is populated at boot, so user space top level tables
// stay in sync with the kernel's by simply taking a copy of those entries.
constexpr size_t kernel_l2_pgtable_count =
    RISCV_MMU_KERNEL_PT_ENTRIES - RISCV_MMU_PHYSMAP_PAGE_COUNT - RISCV_MMU_PERIPHERAL_PAGE_COUNT;
riscv_pte_t kernel_l2_pgtable[kernel_l2_pgtable_count][RISCV_MMU_PT_ENTRIES] __ALIGNED(PAGE_SIZE);
static_assert(sizeof(kernel_l2_pgtable[0]) == PAGE_SIZE, "");
paddr_t kernel_l2_pgtable_phys; // filled in by start.S

// initial memory mappings. VM uses to construct mappings after the fact
struct mmu_initial_mapping mmu_initial_mappings[] = {
    // all of memory, mapped in start.S
    {
        .phys = RISCV_MMU_PHYSMAP_BASE_PHYS,
        .virt = RISCV_MMU_PHYSMAP_BASE_VIRT,
        .size = RISCV_MMU_PHYSMAP_SIZE,
        .flags = 0,
        .name = "memory"
    },

#ifdef RISCV_MMU_PERIPHERAL_SIZE
    // the platform's devices, mapped in riscv_early_mmu_init()
    {
        .phys = RISCV_MMU_PERIPHERAL_BASE_PHYS,
        .virt = RISCV_MMU_PERIPHERAL_BASE_VIRT,
        .size = RISCV_MMU_PERIPHERAL_SIZE,
        .flags = MMU_INITIAL_MAPPING_FLAG_DEVICE,
        .name = "peripherals"
    },
#endif

    // null entry to terminate the list
    { }
};

namespace {

// local state
ulong riscv_asid_mask;
arch_aspace_t *kernel_aspace;

// User aspaces each get their own asid when the cpu implements all 16 bits of
// the satp field, so their TLB entries survive context switches. With fewer
// bits everything runs on asid 0 and each switch flushes the non-global entries
// on the local cpu. Decided once the asid width has been probed in
// riscv_early_mmu_init().
bool riscv_use_asids;
asid_allocator_t riscv_asid_allocator;

// the asid the kernel aspace runs under: ASID_KERNEL when asids are in use,
// else 0 like everyone else, which fits a cpu with no asid bits at all
uint16_t kernel_asid() {
    return riscv_use_asids ? ASID_KERNEL : 0;
}

// Every cpu translating through the kernel's page tables, whether or not it
// has joined the scheduler yet: the shootdowns go to these. A cpu adds itself
// just before it leaves the boot trampoline for kernel_pgtable, and never
// leaves.
static std::atomic<mp_cpu_mask_t> riscv_mmu_cpus;

// flush one asid on every cpu, from interrupt context on the remote ones
void flush_asid_task(void *arg) {
    riscv_tlb_flush_asid(*static_cast<const uint16_t *>(arg));
}

// given a va address and the level, compute the index in the current PT
constexpr uint vaddr_to_index(vaddr_t va, uint level) {
    // levels count down from PT_LEVELS - 1
    DEBUG_ASSERT(level < RISCV_MMU_PT_LEVELS);

    // canonicalize the address
    va &= RISCV_MMU_CANONICAL_MASK;

    uint index = ((va >> PAGE_SIZE_SHIFT) >> (level * RISCV_MMU_PT_SHIFT)) & (RISCV_MMU_PT_ENTRIES - 1);
    LTRACEF_LEVEL(3, "canonical va %#lx, level %u = index %#x\n", va, level, index);

    return index;
}

uintptr_t constexpr page_size_per_level(uint level) {
    // levels count down from PT_LEVELS - 1
    DEBUG_ASSERT(level < RISCV_MMU_PT_LEVELS);

    return 1UL << (PAGE_SIZE_SHIFT + level * RISCV_MMU_PT_SHIFT);
}

uintptr_t constexpr page_mask_per_level(uint level) {
    return page_size_per_level(level) - 1;
}

// compute the starting and stopping index of the kernel aspace
constexpr uint kernel_start_index = vaddr_to_index(KERNEL_ASPACE_BASE, RISCV_MMU_PT_LEVELS - 1);
constexpr uint kernel_end_index = vaddr_to_index(KERNEL_ASPACE_BASE + KERNEL_ASPACE_SIZE - 1UL, RISCV_MMU_PT_LEVELS - 1);

static_assert(kernel_end_index >= kernel_start_index && kernel_end_index < RISCV_MMU_PT_ENTRIES, "");
static_assert(kernel_end_index - kernel_start_index + 1 == RISCV_MMU_KERNEL_PT_ENTRIES, "");

// point this cpu's translation at a root table under an asid. Callers decide
// what, if anything, to flush around it.
void riscv_set_satp(uint asid, paddr_t pt) {
    ulong satp;

#if RISCV_MMU == 48
    satp = RISCV_SATP_MODE_SV48 << RISCV_SATP_MODE_SHIFT;
#elif RISCV_MMU == 39
    satp = RISCV_SATP_MODE_SV39 << RISCV_SATP_MODE_SHIFT;
#elif RISCV_MMU == 32
    satp = RISCV_SATP_MODE_SV32 << RISCV_SATP_MODE_SHIFT;
#else
#error implement
#endif

    // make sure the asid is in range
    DEBUG_ASSERT_MSG((asid & riscv_asid_mask) == asid, "asid %#x mask %#lx\n", asid, riscv_asid_mask);
    satp |= (ulong)asid << RISCV_SATP_ASID_SHIFT;

    // make sure the page table is aligned
    DEBUG_ASSERT(IS_PAGE_ALIGNED(pt));
    satp |= pt >> PAGE_SIZE_SHIFT;

    riscv_csr_write(RISCV_CSR_SATP, satp);
}

// TLB shootdown of a range of pages in one aspace, run on every cpu. Kernel
// entries are global, so they are matched under every asid; user entries under
// the aspace's own. A run longer than this many pages, or one that linked or
// freed a page table (whose cached intermediate entries a per page fence need
// not cover), is flushed as a whole instead.
constexpr size_t tlb_shootdown_max_pages = 16;

struct tlb_shootdown_args {
    vaddr_t base;
    size_t count;
    uint16_t asid;
    bool global;
    bool full;
};

void tlb_shootdown_task(void *arg) {
    const auto *args = static_cast<const tlb_shootdown_args *>(arg);

    if (args->full || args->count > tlb_shootdown_max_pages) {
        if (args->global) {
            riscv_tlb_flush_all();
        } else {
            riscv_tlb_flush_asid(args->asid);
        }
        return;
    }

    for (size_t i = 0; i < args->count; i++) {
        const vaddr_t va = args->base + i * PAGE_SIZE;
        if (args->global) {
            riscv_tlb_flush_va_all_asids(va);
        } else {
            riscv_tlb_flush_va_asid(va, args->asid);
        }
    }
}

// Run a fence task on every cpu in riscv_mmu_cpus, this one included, and
// return once all have run it. That includes a secondary that already
// translates through the kernel's tables but has not joined the scheduler: it
// runs the task when it first enables interrupts, and the call waits until
// then. A cpu that adds itself and then never enables interrupts, parked or
// panicked, stalls every later shootdown. Interrupts must be enabled when
// other cpus are up.
void sync_exec_all(mp_sync_task_t fn, void *arg) {
    // The page table stores must be visible to the other harts before their
    // fences run, and before the mask is read: a cpu adding itself fences
    // between its bit and its switch to the kernel's tables, so either it is
    // in the mask read here or its first walk sees these stores.
    smp_mb();
    const mp_cpu_mask_t cpus = riscv_mmu_cpus.load(std::memory_order_relaxed);
    DEBUG_ASSERT(cpus & (1u << arch_curr_cpu_num()));
    DEBUG_ASSERT((mp_get_active_mask() & ~cpus) == 0);
    mp_sync_exec_cpus(cpus, fn, arg);
}

// Make every cpu drop what it may have cached for [base, base + count pages) of
// this aspace, or everything it holds for the aspace when a table was linked or
// unlinked along the way.
void riscv_tlb_shootdown(const arch_aspace_t *aspace, vaddr_t base, size_t count, bool tables_changed) {
    tlb_shootdown_args args = {
        .base = base,
        .count = count,
        .asid = aspace->asid,
        .global = (aspace->flags & ARCH_ASPACE_FLAG_KERNEL) != 0,
        .full = tables_changed,
    };

    LTRACEF("base %#lx count %zu asid %#x global %d full %d\n", base, count, args.asid, args.global, args.full);

    sync_exec_all(tlb_shootdown_task, &args);
}

volatile riscv_pte_t *alloc_ptable(arch_aspace_t *aspace, addr_t *pa) {
    if (!vm_ptable_budget_take()) {
        return NULL;
    }

    // grab a page from the pmm
    vm_page_t *p = pmm_alloc_page();
    if (!p) {
        return NULL;
    }

    // get the physical and virtual mappings of the page
    *pa = vm_page_to_paddr(p);
    riscv_pte_t *pte = (riscv_pte_t *)paddr_to_kvaddr(*pa);

    // zero it out
    memset(pte, 0, PAGE_SIZE);

    smp_wmb();

    // add it to the aspace list
    list_add_head(&aspace->pt_list, &p->node);

    LTRACEF_LEVEL(3, "returning pa %#lx, va %p\n", *pa, pte);
    return pte;
}

riscv_pte_t mmu_flags_to_pte(uint flags) {
    riscv_pte_t pte = 0;

    pte |= (flags & ARCH_MMU_FLAG_PERM_USER) ? RISCV_PTE_U : 0;
    pte |= (flags & ARCH_MMU_FLAG_PERM_READ) ? RISCV_PTE_R : 0;
    pte |= (flags & ARCH_MMU_FLAG_PERM_WRITE) ? RISCV_PTE_W : 0;
    pte |= (flags & ARCH_MMU_FLAG_PERM_EXECUTE) ? RISCV_PTE_X : 0;

    return pte;
}

uint pte_flags_to_mmu_flags(riscv_pte_t pte) {
    uint f = 0;
    f |= (pte & RISCV_PTE_R) ? ARCH_MMU_FLAG_PERM_READ : 0;
    f |= (pte & RISCV_PTE_W) ? ARCH_MMU_FLAG_PERM_WRITE : 0;
    f |= (pte & RISCV_PTE_X) ? ARCH_MMU_FLAG_PERM_EXECUTE : 0;
    f |= (pte & RISCV_PTE_U) ? ARCH_MMU_FLAG_PERM_USER : 0;
    return f;
}

} // namespace

// public api

// initialize per address space
status_t arch_mmu_init_aspace(arch_aspace_t *aspace, vaddr_t base, size_t size, uint flags) {
    LTRACEF("aspace %p, base %#lx, size %#zx, flags %#x\n", aspace, base, size, flags);

    DEBUG_ASSERT(aspace);

    // validate that the base + size is sane and doesn't wrap
    DEBUG_ASSERT(size > PAGE_SIZE);
    DEBUG_ASSERT(base + size - 1 > base);

    aspace->magic = RISCV_ASPACE_MAGIC;
    aspace->flags = flags;
    atomic_init(&aspace->active_cpus, 0);
    list_initialize(&aspace->pt_list);
    if (flags & ARCH_ASPACE_FLAG_KERNEL) {
        // kernel aspace is special and should be constructed once
        DEBUG_ASSERT(base == KERNEL_ASPACE_BASE);
        DEBUG_ASSERT(size == KERNEL_ASPACE_SIZE);
        DEBUG_ASSERT(!kernel_aspace);

        aspace->base = base;
        aspace->size = size;
        aspace->pt_virt = kernel_pgtable;
        aspace->pt_phys = kernel_pgtable_phys;
        aspace->asid = kernel_asid();
        kernel_aspace = aspace;

        // the kernel aspace comes first, before any user aspace can ask for an asid
        asid_allocator_init(&riscv_asid_allocator, RISCV_SATP_ASID_MASK);

        // TODO: allocate and attach kernel page tables here instead of prealloced
    } else {
        // at the moment can only deal with user aspaces that perfectly
        // cover the predefined range
        DEBUG_ASSERT(base == USER_ASPACE_BASE);
        DEBUG_ASSERT(size == USER_ASPACE_SIZE);
        DEBUG_ASSERT(kernel_aspace);

        aspace->base = base;
        aspace->size = size;

        if (riscv_use_asids) {
            status_t err = asid_alloc(&riscv_asid_allocator, &aspace->asid);
            if (err < 0) {
                aspace->magic = 0;
                return err;
            }
        } else {
            aspace->asid = 0;
        }

        // allocate a top level page table
        aspace->pt_virt = alloc_ptable(aspace, &aspace->pt_phys);
        if (!aspace->pt_virt) {
            if (riscv_use_asids) {
                asid_free(&riscv_asid_allocator, aspace->asid);
            }
            aspace->magic = 0; // not a properly constructed aspace
            return ERR_NO_MEMORY;
        }

        // copy the top part of the top page table from the kernel's
        for (auto i = kernel_start_index; i <= kernel_end_index; i++) {
            aspace->pt_virt[i] = kernel_pgtable[i];
        }
        smp_wmb();
    }

    LTRACEF("pt phys %#lx, pt virt %p, asid %#x\n", aspace->pt_phys, aspace->pt_virt, aspace->asid);

    return NO_ERROR;
}

status_t arch_mmu_destroy_aspace(arch_aspace_t *aspace) {
    LTRACEF("aspace %p\n", aspace);

    DEBUG_ASSERT(aspace);
    DEBUG_ASSERT(aspace->magic == RISCV_ASPACE_MAGIC);

    if (aspace->flags & ARCH_ASPACE_FLAG_KERNEL) {
        panic("trying to destroy kernel aspace\n");
    } else {
        // no cpu may still be running on these tables, and every mapping must
        // already be gone: unmapping is what reclaims the lower tables, so only
        // the root should be left
        DEBUG_ASSERT(arch_aspace_active_cpus(aspace) == 0);
        for (uint i = 0; i < kernel_start_index; i++) {
            DEBUG_ASSERT_MSG(aspace->pt_virt[i] == 0, "user root entry %u still %#lx\n", i, aspace->pt_virt[i]);
        }
        DEBUG_ASSERT(list_length(&aspace->pt_list) == 1);

        if (riscv_use_asids) {
            // Drop whatever every cpu still holds under this asid before it can
            // be handed to another aspace. Without per aspace asids nothing is
            // needed: every switch flushes asid 0 on the cpu doing it, and no cpu
            // has this aspace loaded any more.
            uint16_t asid = aspace->asid;
            sync_exec_all(flush_asid_task, &asid);
            asid_free(&riscv_asid_allocator, asid);
        }
        aspace->asid = 0;

        // mass free all of the page tables in the aspace
        DEBUG_ASSERT(!list_is_empty(&aspace->pt_list)); // should be at least one page
        LTRACEF("freeing %zu page tables\n", list_length(&aspace->pt_list));
        pmm_free(&aspace->pt_list);

        // free the top level page table
        aspace->pt_virt = nullptr;
        aspace->pt_phys = 0;
    }

    aspace->magic = 0;

    return NO_ERROR;
}

namespace {

enum class walk_action {
    HALT,        // stop the walk and return err
    NEXT,        // move past this entry
    COMMIT_NEXT, // store new_pte over this entry, then move past it
    ALLOC_PT,    // hang a fresh table off this empty entry and descend into it
};

// what a walk callback asks the walker to do with the entry it was shown
struct walk_cb_ret {
    static walk_cb_ret Halt(int err) { return { walk_action::HALT, err, 0 }; }
    static walk_cb_ret Next() { return { walk_action::NEXT, NO_ERROR, 0 }; }
    static walk_cb_ret CommitNext(riscv_pte_t pte) { return { walk_action::COMMIT_NEXT, NO_ERROR, pte }; }
    static walk_cb_ret AllocPT() { return { walk_action::ALLOC_PT, NO_ERROR, 0 }; }

    walk_action action;
    int err;             // HALT
    riscv_pte_t new_pte; // COMMIT_NEXT; 0 clears the entry
};

// the page table an entry lives in; tables are page sized and page aligned
inline volatile riscv_pte_t *table_of(volatile riscv_pte_t *ptep) {
    return reinterpret_cast<volatile riscv_pte_t *>(reinterpret_cast<uintptr_t>(ptep) & ~(PAGE_SIZE - 1));
}

bool table_is_empty(volatile riscv_pte_t *table) {
    for (uint i = 0; i < RISCV_MMU_PT_ENTRIES; i++) {
        if (table[i] != 0) {
            return false;
        }
    }
    return true;
}

// Called as a walk leaves the table at level. If the walk cleared entries in
// it (its dirty bit) and it is now empty, unlink it from the parent entry and
// collect its page on freed_tables, which marks the parent's table dirty in
// turn. Levels above highest are never unlinked (highest -1: none is), nor is
// anything without a list to collect on.
void leave_table(volatile riscv_pte_t *const ptep_at_level[], uint level, int highest,
                 uint *dirty, struct list_node *freed_tables) {
    if (!(*dirty & (1u << level))) {
        return;
    }
    *dirty &= ~(1u << level);
    if (!freed_tables || (int)level > highest) {
        return;
    }

    volatile riscv_pte_t *table = table_of(ptep_at_level[level]);
    if (!table_is_empty(table)) {
        return;
    }

    // the table's address comes from the link about to be cut
    volatile riscv_pte_t *link = ptep_at_level[level + 1];
    const paddr_t pa = RISCV_PTE_PPN(*link);
    LTRACEF_LEVEL(2, "level %u table %p (pa %#lx) empty, unlinking from %p\n", level, table, pa, link);
    *link = 0;
    *dirty |= 1u << (level + 1);

    vm_page_t *page = paddr_to_vm_page(pa);
    DEBUG_ASSERT(page);
    DEBUG_ASSERT(list_in_list(&page->node));
    list_delete(&page->node);
    list_add_tail(freed_tables, &page->node);
}

// what a walk did, for the caller's fence and rollback decisions
struct walk_stats {
    size_t walked;      // pages stepped past
    uint tables_linked; // fresh tables hung into the tree
};

// One walk over [vaddr, vaddr + count pages) of an aspace, which must already
// have been range checked. Descends to the first entry that is not a table
// link, shows it to the callback as (vaddr, level, pte), and moves past
// whatever that entry covers, resuming in the current table rather than from
// the root. ptep_at_level[l] is the entry walked through at level l and is
// valid at and above the current level.
//
// Tables emptied along the way are unlinked once the walk leaves them, or
// when it ends, and collected on freed_tables for the caller to release after
// the TLB shootdown. Without a list nothing is reclaimed. The top level table
// is never unlinked, and neither is the kernel aspace's level below it: those
// are the static kernel_l2_pgtable pages every user root shares. The kernel's
// top level entries are never written at all: user roots copy them once.
//
// Returns the callback's HALT error, ERR_NO_MEMORY if a table could not be
// allocated (the empty tables linked for it are unlinked again), or NO_ERROR
// once the range is exhausted. stats, when given, is filled on every exit path.
template <typename F>
int riscv_pt_walk(arch_aspace_t *aspace, vaddr_t vaddr, size_t count, F callback,
                  struct list_node *freed_tables, walk_stats *stats) {
    LTRACEF("vaddr %#lx count %zu\n", vaddr, count);

    DEBUG_ASSERT(aspace);

    // the highest level whose tables may be unlinked: below the root, and for
    // the kernel below the static tables it links, so none at all at two levels
    constexpr uint top = RISCV_MMU_PT_LEVELS - 1;
    const int highest = (aspace->flags & ARCH_ASPACE_FLAG_KERNEL) ? (int)top - 2 : (int)top - 1;

    volatile riscv_pte_t *ptep_at_level[RISCV_MMU_PT_LEVELS];
    uint dirty = 0; // bit per level: an entry in that level's table was cleared
    uint tables_linked = 0;
    size_t remaining = count;
    int err = NO_ERROR;

    uint level = top;
    ptep_at_level[top] = aspace->pt_virt + vaddr_to_index(vaddr, top);

    while (remaining > 0) {
        volatile riscv_pte_t *ptep = ptep_at_level[level];
        const riscv_pte_t pte = *ptep;

        LTRACEF_LEVEL(2, "level %u, pte %p (%#lx) va %#lx remaining %zu\n",
                      level, ptep, pte, vaddr, remaining);

        if (level > 0 && (pte & RISCV_PTE_V) && !(pte & RISCV_PTE_PERM_MASK)) {
            // link to the next level table (RWX == 0). At level 0 that encoding
            // faults on the hart, so it goes to the callback as a leaf instead.
            const paddr_t ptp = RISCV_PTE_PPN(pte);
            volatile riscv_pte_t *table = (riscv_pte_t *)paddr_to_kvaddr(ptp);
            DEBUG_ASSERT(table);
            LTRACEF_LEVEL(2, "next level page table at %p, pa %#lx\n", table, ptp);

            level--;
            ptep_at_level[level] = table + vaddr_to_index(vaddr, level);
            continue;
        }

        // an empty entry or a leaf: the callback decides
        const walk_cb_ret ret = callback(vaddr, level, pte);
        if (ret.action == walk_action::HALT) {
            err = ret.err;
            break;
        }

        if (ret.action == walk_action::ALLOC_PT) {
            DEBUG_ASSERT(level > 0);
            DEBUG_ASSERT((pte & RISCV_PTE_V) == 0);
            // the kernel's top level is copied into every user root and never changes after
            DEBUG_ASSERT(level < top || !(aspace->flags & ARCH_ASPACE_FLAG_KERNEL));

            paddr_t ptp;
            volatile riscv_pte_t *table = alloc_ptable(aspace, &ptp);
            if (!table) {
                // the table this entry is in may have been linked by this
                // walk and be empty; the exit path takes it out again
                dirty |= 1u << level;
                err = ERR_NO_MEMORY;
                break;
            }
            LTRACEF_LEVEL(2, "new page table %p, pa %#lx\n", table, ptp);

            // link it in. RWX == 0 marks a table
            *ptep = RISCV_PTE_PPN_TO_PTE(ptp) | RISCV_PTE_V;
            tables_linked++;

            level--;
            ptep_at_level[level] = table + vaddr_to_index(vaddr, level);
            continue;
        }

        if (ret.action == walk_action::COMMIT_NEXT) {
            *ptep = ret.new_pte;
            if (ret.new_pte == 0) {
                dirty |= 1u << level;
            }
        }

        // step past what this entry covers, or to the end of the range
        const size_t block_pages = (size_t)1 << (level * RISCV_MMU_PT_SHIFT);
        const size_t page_in_block = (vaddr >> PAGE_SIZE_SHIFT) & (block_pages - 1);
        const size_t step = MIN(block_pages - page_in_block, remaining);
        vaddr += step * PAGE_SIZE; // wraps to 0 past the kernel's last page, with nothing remaining
        remaining -= step;
        if (remaining == 0) {
            break;
        }

        // vaddr is the next entry at this level. Leave every table whose
        // entries ran out and resume in the first that has more.
        while (vaddr_to_index(vaddr, level) == 0) {
            DEBUG_ASSERT(level < top); // the range check keeps the top level from wrapping
            leave_table(ptep_at_level, level, highest, &dirty, freed_tables);
            level++;
        }
        ptep_at_level[level] = table_of(ptep_at_level[level]) + vaddr_to_index(vaddr, level);
    }

    // The walk stopped inside a chain of tables; each that lost an entry gets
    // its check. Nothing below the current level can be dirty, which is what
    // keeps ptep_at_level valid at every level the sweep looks at.
    DEBUG_ASSERT((dirty & ((1u << level) - 1)) == 0);
    if (dirty) {
        for (int l = 0; l <= highest; l++) {
            leave_table(ptep_at_level, l, highest, &dirty, freed_tables);
        }
    }

    if (stats) {
        stats->walked = count - remaining;
        stats->tables_linked = tables_linked;
    }
    return err;
}

// the widest physical address a leaf can hold
#if __riscv_xlen == 64
constexpr uint phys_addr_bits = 56;
#else
constexpr uint phys_addr_bits = 34;
#endif

// the leaf covering vaddr and its level; pte is 0 where nothing does
struct leaf {
    riscv_pte_t pte;
    uint level;
};

leaf leaf_at(arch_aspace_t *aspace, vaddr_t vaddr) {
    leaf l = {};
    auto leaf_cb = [&l](vaddr_t, uint level, riscv_pte_t pte) -> walk_cb_ret {
        l = { pte, level };
        return walk_cb_ret::Halt(NO_ERROR);
    };
    riscv_pt_walk(aspace, vaddr, 1, leaf_cb, nullptr, nullptr);
    return l;
}

// Whether unmap or protect may change [vaddr, vaddr + count pages), decided
// before either touches anything. The top level leaves of the boot mappings
// (the physmap, and the peripheral window where there is one) are fixed:
// every user root holds a copy of them. Nor may a large page be split, and
// only the two ends of the range can cut one.
status_t check_range_ends(arch_aspace_t *aspace, vaddr_t vaddr, size_t count) {
    const vaddr_t last = vaddr + (count - 1) * PAGE_SIZE;

    if (aspace->flags & ARCH_ASPACE_FLAG_KERNEL) {
        for (const mmu_initial_mapping *m = mmu_initial_mappings; m->size > 0; m++) {
            if (vaddr <= m->virt + (m->size - 1) && last >= m->virt) {
                LTRACEF("range at %#lx touches the boot mapping '%s'\n", vaddr, m->name);
                return ERR_NOT_SUPPORTED;
            }
        }
    }

    const vaddr_t ends[] = { vaddr, last };
    for (const vaddr_t va : ends) {
        const leaf l = leaf_at(aspace, va);
        if (!(l.pte & RISCV_PTE_V) || l.level == 0) {
            continue;
        }
        const vaddr_t block = ROUNDDOWN(va, page_size_per_level(l.level));
        const vaddr_t block_last = block + page_mask_per_level(l.level);
        if (block < vaddr || block_last > last + (PAGE_SIZE - 1)) {
            LTRACEF("range at %#lx covers part of a large page at %#lx (level %u)\n", vaddr, block, l.level);
            return ERR_NOT_SUPPORTED;
        }
    }
    return NO_ERROR;
}

// the pages from the first entry changed to the end of the last, for the shootdown
struct changed_span {
    vaddr_t first = 0;
    size_t pages = 0;

    void add(vaddr_t vaddr, size_t block_pages) {
        if (pages == 0) {
            first = vaddr;
        }
        pages = (vaddr - first) / PAGE_SIZE + block_pages;
    }
};

} // namespace

// routines to map/unmap/query mappings per address space
status_t arch_mmu_map(arch_aspace_t *aspace, const vaddr_t _vaddr, const paddr_t _paddr, const uint count, const uint flags) {
    LTRACEF("vaddr %#lx paddr %#lx count %u flags %#x\n", _vaddr, _paddr, count, flags);

    DEBUG_ASSERT(aspace);
    DEBUG_ASSERT(aspace->magic == RISCV_ASPACE_MAGIC);

    if (!IS_PAGE_ALIGNED(_vaddr) || !IS_PAGE_ALIGNED(_paddr) ||
        !arch_mmu_paddr_range_valid(_paddr, count, phys_addr_bits) || !arch_mmu_flags_valid(flags)) {
        return ERR_INVALID_ARGS;
    }

    if (!arch_mmu_range_in_aspace(aspace, _vaddr, count)) {
        return ERR_OUT_OF_RANGE;
    }

    if (count == 0) {
        return NO_ERROR;
    }

    const bool kernel = (aspace->flags & ARCH_ASPACE_FLAG_KERNEL) != 0;
    const riscv_pte_t leaf_bits = mmu_flags_to_pte(flags) | RISCV_PTE_A | RISCV_PTE_D | RISCV_PTE_V |
                                  (kernel ? RISCV_PTE_G : 0);

    // An empty entry gets a leaf when the address, its backing and what is
    // left of the range all line up with the size of page that level holds,
    // else a table to go further down. The top level never gets a leaf, and
    // the kernel's top level is never written at all: user roots copy it once,
    // when they are created, so every kernel entry there is filled at boot.
    auto map_cb = [_vaddr, _paddr, count, leaf_bits, kernel](vaddr_t vaddr, uint level, riscv_pte_t pte) -> walk_cb_ret {
        LTRACEF("vaddr %#lx level %u pte %#lx\n", vaddr, level, pte);

        if (pte & RISCV_PTE_V) {
            // a page or large page already covers this address
            DEBUG_ASSERT(pte & RISCV_PTE_PERM_MASK);
            LTRACEF("mapping already exists at %#lx (level %u pte %#lx)\n", vaddr, level, pte);
            return walk_cb_ret::Halt(ERR_ALREADY_EXISTS);
        }

        const paddr_t paddr = _paddr + (vaddr - _vaddr);
        if (level > 0) {
            if (level == RISCV_MMU_PT_LEVELS - 1) {
                if (kernel) {
                    TRACEF("kernel top level entry for %#lx is empty\n", vaddr);
                    return walk_cb_ret::Halt(ERR_NOT_SUPPORTED);
                }
                return walk_cb_ret::AllocPT();
            }
            const size_t block = page_size_per_level(level);
            const size_t pages_left = count - (vaddr - _vaddr) / PAGE_SIZE;
            if (!IS_ALIGNED(vaddr, block) || !IS_ALIGNED(paddr, block) || pages_left < block / PAGE_SIZE) {
                return walk_cb_ret::AllocPT();
            }
        }

        const riscv_pte_t new_pte = RISCV_PTE_PPN_TO_PTE(paddr) | leaf_bits;
        LTRACEF_LEVEL(2, "new leaf at level %u: pte %#lx\n", level, new_pte);
        return walk_cb_ret::CommitNext(new_pte);
    };

    struct list_node freed_tables = LIST_INITIAL_VALUE(freed_tables);
    walk_stats stats = {};
    int ret = riscv_pt_walk(aspace, _vaddr, count, map_cb, &freed_tables, &stats);
    if (ret < 0) {
        // leave nothing behind: the pages that did go in, and any table that
        // was linked for one that did not. Only whole blocks were committed,
        // so the unmap never meets a large page it would have to split.
        if (stats.walked > 0) {
            __UNUSED status_t err = arch_mmu_unmap(aspace, _vaddr, stats.walked);
            DEBUG_ASSERT(err == NO_ERROR);
        }
        if (!list_is_empty(&freed_tables)) {
            // a cpu may have cached the link to an orphaned table
            riscv_tlb_shootdown(aspace, _vaddr, 0, true);
            vm_ptable_freed(pmm_free(&freed_tables));
        }
        return ret;
    }
    DEBUG_ASSERT(list_is_empty(&freed_tables));

    // A cpu may hold a cached translation for a page that was invalid when it
    // last looked, so the new entries need a fence on every cpu before they
    // are usable; a cached invalid link to a table is only covered by the
    // full form, so a walk that linked one gets that. Svvptc promises that an
    // entry made valid, leaf or link, is seen by every hart within a bounded
    // time: a fault inside that window is caught by riscv_mmu_fault_is_stale()
    // and retried, and no barrier is issued here at all, the caller's lock
    // release is what publishes the entries.
    if (!riscv_feature_test(RISCV_FEAT_SVVPTC)) {
        riscv_tlb_shootdown(aspace, _vaddr, stats.walked, stats.tables_linked > 0);
    }

    return NO_ERROR;
}

// Reads the tables without a lock, which is safe under the same contract the
// hardware walker relies on: writers publish entries with single word stores,
// link a table only after zeroing and fencing it, and free an unlinked table
// only after a shootdown that every hart translating through these tables,
// active or not, must acknowledge. With interrupts off this hart cannot
// acknowledge, so nothing it reads can be freed under it.
// A fault path that writes entries would need more: A/D updates as atomic
// read-modify-writes on the leaf, structural changes under a per aspace lock.
bool riscv_mmu_fault_is_stale(arch_aspace_t *aspace, vaddr_t vaddr, long cause, ulong status) {
    DEBUG_ASSERT(aspace);
    DEBUG_ASSERT(aspace->magic == RISCV_ASPACE_MAGIC);
    DEBUG_ASSERT(arch_ints_disabled());

    if (!arch_mmu_range_in_aspace(aspace, vaddr, 1)) {
        return false;
    }

    // the raw leaf, if any, and its level: the access is judged on the bits the hart uses
    riscv_pte_t pte = 0;
    uint pte_level = 0;
    auto leaf_cb = [&pte, &pte_level](vaddr_t, uint level, riscv_pte_t entry) -> walk_cb_ret {
        pte = entry;
        pte_level = level;
        return walk_cb_ret::Halt(NO_ERROR);
    };
    riscv_pt_walk(aspace, vaddr, 1, leaf_cb, nullptr, nullptr);

    if (!(pte & RISCV_PTE_V)) {
        return false;
    }

    // An entry the hart rejects whatever its permission bits say is a real
    // fault: bits this kernel never sets (reserved, Svpbmt, Svnapot), write
    // without read, a link where only a leaf may be, or a large page whose
    // address is not aligned to its size.
    if ((pte & (RISCV_PTE_RSVD_MASK | RISCV_PTE_PBMT_MASK | RISCV_PTE_N)) ||
        (pte & (RISCV_PTE_R | RISCV_PTE_W)) == RISCV_PTE_W ||
        !(pte & RISCV_PTE_PERM_MASK) ||
        (RISCV_PTE_PPN(pte) & page_mask_per_level(pte_level))) {
        return false;
    }

    // user pages are open to supervisor loads and stores through SUM alone and
    // never to supervisor fetches; kernel pages are closed to user mode
    const bool from_kernel = status & RISCV_CSR_XSTATUS_SPP;
    const bool user_page = pte & RISCV_PTE_U;
    if (from_kernel) {
        if (user_page && (cause == RISCV_EXCEPTION_INS_PAGE_FAULT || !(status & RISCV_CSR_XSTATUS_SUM))) {
            return false;
        }
    } else if (!user_page) {
        return false;
    }

    // A is set on every leaf the kernel writes, and D as well; a leaf without
    // them faults for real on a cpu that does not update them itself
    switch (cause) {
        case RISCV_EXCEPTION_INS_PAGE_FAULT:
            return (pte & (RISCV_PTE_X | RISCV_PTE_A)) == (RISCV_PTE_X | RISCV_PTE_A);
        case RISCV_EXCEPTION_LOAD_PAGE_FAULT:
            return (pte & (RISCV_PTE_R | RISCV_PTE_A)) == (RISCV_PTE_R | RISCV_PTE_A);
        case RISCV_EXCEPTION_STORE_PAGE_FAULT:
            return (pte & (RISCV_PTE_W | RISCV_PTE_A | RISCV_PTE_D)) == (RISCV_PTE_W | RISCV_PTE_A | RISCV_PTE_D);
    }
    return false;
}

status_t arch_mmu_query(arch_aspace_t *aspace, const vaddr_t _vaddr, paddr_t *paddr, uint *flags) {
    LTRACEF("aspace %p, vaddr %#lx\n", aspace, _vaddr);

    DEBUG_ASSERT(aspace);
    DEBUG_ASSERT(aspace->magic == RISCV_ASPACE_MAGIC);

    if (!arch_mmu_range_in_aspace(aspace, _vaddr, 1)) {
        return ERR_OUT_OF_RANGE;
    }

    // a single entry walk: report the leaf covering the address, or its absence
    auto query_cb = [paddr, flags](vaddr_t vaddr, uint level, riscv_pte_t pte) -> walk_cb_ret {
        LTRACEF("vaddr %#lx level %u pte %#lx\n", vaddr, level, pte);

        if (!(pte & RISCV_PTE_V)) {
            return walk_cb_ret::Halt(ERR_NOT_FOUND);
        }
        DEBUG_ASSERT(pte & RISCV_PTE_PERM_MASK);

        if (paddr) {
            // the ppn plus the offset within a page of this level's size
            const paddr_t pa = RISCV_PTE_PPN(pte);
            const uintptr_t page_mask = page_mask_per_level(level);
            *paddr = pa | (vaddr & page_mask);
            LTRACEF_LEVEL(3, "raw pa %#lx, page_mask %#lx, final pa %#lx\n", pa, page_mask, *paddr);
        }
        if (flags) {
            *flags = pte_flags_to_mmu_flags(pte);
            LTRACEF_LEVEL(3, "computed flags %#x\n", *flags);
        }
        return walk_cb_ret::Halt(NO_ERROR);
    };

    return riscv_pt_walk(aspace, _vaddr, 1, query_cb, nullptr, nullptr);
}

status_t arch_mmu_unmap(arch_aspace_t *aspace, const vaddr_t _vaddr, const uint count) {
    LTRACEF("vaddr %#lx count %u\n", _vaddr, count);

    DEBUG_ASSERT(aspace);
    DEBUG_ASSERT(aspace->magic == RISCV_ASPACE_MAGIC);

    if (!IS_PAGE_ALIGNED(_vaddr)) {
        return ERR_INVALID_ARGS;
    }

    if (!arch_mmu_range_in_aspace(aspace, _vaddr, count)) {
        return ERR_OUT_OF_RANGE;
    }

    if (count == 0) {
        return NO_ERROR;
    }

    status_t err = check_range_ends(aspace, _vaddr, count);
    if (err != NO_ERROR) {
        return err;
    }

    // Pages are cleared and holes stepped over. A large page goes as a whole:
    // the check above made sure the range covers every one it meets. The span
    // from the first to the last page cleared is what the shootdown must cover.
    changed_span cleared;
    auto unmap_cb = [_vaddr, count, &cleared](vaddr_t vaddr, uint level, riscv_pte_t pte) -> walk_cb_ret {
        LTRACEF("vaddr %#lx level %u pte %#lx\n", vaddr, level, pte);

        if (!(pte & RISCV_PTE_V)) {
            return walk_cb_ret::Next();
        }
        DEBUG_ASSERT(pte & RISCV_PTE_PERM_MASK);

        const size_t block_pages = page_size_per_level(level) / PAGE_SIZE;
        if (level > 0) {
            const size_t pages_left = count - (vaddr - _vaddr) / PAGE_SIZE;
            if (level == RISCV_MMU_PT_LEVELS - 1 ||
                !IS_ALIGNED(vaddr, page_size_per_level(level)) || pages_left < block_pages) {
                DEBUG_ASSERT_MSG(false, "unmap met a large page at %#lx (level %u) past the check\n", vaddr, level);
                return walk_cb_ret::Halt(ERR_NOT_SUPPORTED);
            }
        }

        cleared.add(vaddr, block_pages);
        return walk_cb_ret::CommitNext(0);
    };

    struct list_node freed_tables = LIST_INITIAL_VALUE(freed_tables);
    err = riscv_pt_walk(aspace, _vaddr, count, unmap_cb, &freed_tables, nullptr);

    // Shoot down the span that was cleared, then and only then hand back any
    // tables that emptied: a cpu may still be walking them until its fence
    // has run.
    const bool tables_freed = !list_is_empty(&freed_tables);
    if (cleared.pages > 0 || tables_freed) {
        riscv_tlb_shootdown(aspace, cleared.first, cleared.pages, tables_freed);
    }
    if (tables_freed) {
        LTRACEF("freeing %zu emptied page tables\n", list_length(&freed_tables));
        vm_ptable_freed(pmm_free(&freed_tables));
    }

    return err;
}

status_t arch_mmu_protect(arch_aspace_t *aspace, const vaddr_t _vaddr, const uint count, const uint flags) {
    LTRACEF("vaddr %#lx count %u flags %#x\n", _vaddr, count, flags);

    DEBUG_ASSERT(aspace);
    DEBUG_ASSERT(aspace->magic == RISCV_ASPACE_MAGIC);

    if (!IS_PAGE_ALIGNED(_vaddr) || !arch_mmu_protect_flags_valid(flags)) {
        return ERR_INVALID_ARGS;
    }

    if (!arch_mmu_range_in_aspace(aspace, _vaddr, count)) {
        return ERR_OUT_OF_RANGE;
    }

    if (count == 0) {
        return NO_ERROR;
    }

    status_t err = check_range_ends(aspace, _vaddr, count);
    if (err != NO_ERROR) {
        return err;
    }

    // Without Svpbmt every page is cached, so EXECUTE is never refused. Each
    // leaf keeps everything but R, W and X, including the A and D bits map
    // presets; a permission change never needs the entry invalid in between.
    const riscv_pte_t perms = mmu_flags_to_pte(flags);
    changed_span changed;
    auto protect_cb = [perms, &changed](vaddr_t vaddr, uint level, riscv_pte_t pte) -> walk_cb_ret {
        LTRACEF("vaddr %#lx level %u pte %#lx\n", vaddr, level, pte);

        if (!(pte & RISCV_PTE_V)) {
            return walk_cb_ret::Next();
        }
        DEBUG_ASSERT(pte & RISCV_PTE_PERM_MASK);
        DEBUG_ASSERT(level < RISCV_MMU_PT_LEVELS - 1);

        const riscv_pte_t new_pte = (pte & ~RISCV_PTE_PERM_MASK) | perms;
        if (new_pte == pte) {
            return walk_cb_ret::Next();
        }
        changed.add(vaddr, page_size_per_level(level) / PAGE_SIZE);
        return walk_cb_ret::CommitNext(new_pte);
    };

    // a non-zero entry never empties a table, so there is nothing to free
    err = riscv_pt_walk(aspace, _vaddr, count, protect_cb, nullptr, nullptr);
    DEBUG_ASSERT(err == NO_ERROR);

    // Svvptc covers only entries made valid, so upgrades are fenced as well
    if (changed.pages > 0) {
        riscv_tlb_shootdown(aspace, changed.first, changed.pages, false);
    }

    return err;
}

// load a new user address space context.
// aspace argument NULL should load kernel-only context
void arch_mmu_context_switch(arch_aspace_t *old_aspace, arch_aspace_t *aspace) {
    LTRACEF("old aspace %p, aspace %p\n", old_aspace, aspace);

    DEBUG_ASSERT(!old_aspace || old_aspace->magic == RISCV_ASPACE_MAGIC);
    DEBUG_ASSERT(!aspace || aspace->magic == RISCV_ASPACE_MAGIC);

    if (aspace) {
        DEBUG_ASSERT((aspace->flags & ARCH_ASPACE_FLAG_KERNEL) == 0);
        riscv_set_satp(aspace->asid, aspace->pt_phys);
    } else {
        // kernel only: the kernel root has no user half
        riscv_set_satp(kernel_asid(), kernel_aspace->pt_phys);
    }

    // Every user aspace shares asid 0 when asids are not in use, so the
    // outgoing aspace's entries must not survive the switch. Global kernel
    // entries are untouched by the asid form.
    if (!riscv_use_asids && old_aspace != aspace) {
        riscv_tlb_flush_asid(0);
    }

    if (old_aspace) {
        __UNUSED int prev =
            atomic_fetch_sub_explicit(&old_aspace->active_cpus, 1, memory_order_relaxed);
        DEBUG_ASSERT(prev > 0);
    }
    if (aspace) {
        __UNUSED int prev =
            atomic_fetch_add_explicit(&aspace->active_cpus, 1, memory_order_relaxed);
        DEBUG_ASSERT(prev < SMP_MAX_CPUS);
    }
}

bool arch_mmu_supports_nx_mappings(void) { return true; }
bool arch_mmu_supports_ns_mappings(void) { return false; }
bool arch_mmu_supports_user_aspaces(void) { return true; }

extern "C"
void riscv_mmu_init_secondaries() {
    // Join the shootdowns before touching the kernel's tables. Until now this
    // cpu ran on the trampoline, whose only entries it used are the fixed top
    // level ones (the kernel image and the physmap), so a shootdown it missed
    // cannot matter; the full flush below drops whatever it cached anyway.
    // From here on every shootdown reaches it and waits for it, which also
    // covers a secondary that is not yet active. The fence pairs with the one
    // in sync_exec_all(): either the other side reads this bit, or the first
    // walk below sees the other side's page table stores.
    riscv_mmu_cpus.fetch_or(1u << arch_curr_cpu_num(), std::memory_order_relaxed);
    smp_mb();

    // switch to the proper kernel pgtable, with the trampoline parts unmapped.
    // The trampoline's identity map is global, so everything must go.
    riscv_set_satp(kernel_asid(), kernel_pgtable_phys);
    riscv_tlb_flush_all();

    // set the SUM bit so we can access user space directly (for now)
    riscv_csr_set(RISCV_CSR_XSTATUS, RISCV_CSR_XSTATUS_SUM);
}

// called once on the boot cpu during very early (single threaded) init
extern "C"
void riscv_early_mmu_init() {
    // figure out the number of support ASID bits by writing all 1s to
    // the asid field in satp and seeing which ones 'stick'
    auto satp_orig = riscv_csr_read(satp);
    auto satp = satp_orig | (RISCV_SATP_ASID_MASK << RISCV_SATP_ASID_SHIFT);
    riscv_csr_write(satp, satp);
    riscv_asid_mask = (riscv_csr_read(satp) >> RISCV_SATP_ASID_SHIFT) & RISCV_SATP_ASID_MASK;
    riscv_csr_write(satp, satp_orig);

    // only a full width field is worth allocating from
    riscv_use_asids = !RISCV_ASID_FALLBACK && (riscv_asid_mask == RISCV_SATP_ASID_MASK);

    // Map the boot mappings past the physmap, which start.S did, with top level
    // leaves like it: the kernel's top level is never written after this, since
    // every user root copies it.
    for (const mmu_initial_mapping *m = &mmu_initial_mappings[1]; m->size > 0; m++) {
        constexpr size_t leaf_size = page_size_per_level(RISCV_MMU_PT_LEVELS - 1);
        if (!IS_ALIGNED(m->virt, leaf_size) || !IS_ALIGNED(m->phys, leaf_size) || !IS_ALIGNED(m->size, leaf_size) ||
            m->virt < KERNEL_ASPACE_BASE || m->virt + (m->size - 1) > KERNEL_ASPACE_BASE + (KERNEL_ASPACE_SIZE - 1)) {
            panic("boot mapping '%s' is not made of whole kernel top level entries\n", m->name);
        }
        const riscv_pte_t perms = (m->flags & MMU_INITIAL_MAPPING_FLAG_DEVICE) ? (RISCV_PTE_R | RISCV_PTE_W)
                                                                              : (RISCV_PTE_R | RISCV_PTE_W | RISCV_PTE_X);
        for (size_t off = 0; off < m->size; off += leaf_size) {
            const uint i = vaddr_to_index(m->virt + off, RISCV_MMU_PT_LEVELS - 1);
            if (trampoline_pgtable[i] & RISCV_PTE_V) {
                panic("boot mapping '%s' overlaps another at %#lx\n", m->name, m->virt + off);
            }
            trampoline_pgtable[i] = RISCV_PTE_PPN_TO_PTE(m->phys + off) | perms |
                                    RISCV_PTE_A | RISCV_PTE_D | RISCV_PTE_G | RISCV_PTE_V;
        }
    }

    // install zeroed page tables to the unused portions of the kernel page tables
    size_t l2_used = 0;
    for (auto i = kernel_start_index; i <= kernel_end_index; i++) {
        if ((trampoline_pgtable[i] & RISCV_PTE_V) == 0) {
            if (l2_used == kernel_l2_pgtable_count) {
                panic("more empty kernel top level entries than static tables\n");
            }
            trampoline_pgtable[i] = RISCV_PTE_PPN_TO_PTE(kernel_l2_pgtable_phys + l2_used * PAGE_SIZE) | RISCV_PTE_V;
            l2_used++;
        }
    }
    DEBUG_ASSERT(l2_used == kernel_l2_pgtable_count);

    // copy the top parts of the kernel page table from the trampoline page table
    for (auto i = kernel_start_index; i <= kernel_end_index; i++) {
        kernel_pgtable[i] = trampoline_pgtable[i];
    }
    smp_wmb();

    // switch to the new kernel pagetable
    riscv_mmu_init_secondaries();
}

// called a bit later once on the boot cpu
extern "C"
void riscv_mmu_init() {
    dprintf(INFO, "RISCV: MMU ASID mask %#lx, %s\n", riscv_asid_mask,
            riscv_use_asids ? "one asid per user aspace" : "user aspaces share asid 0 and flush on switch");
    dprintf(INFO, "RISCV: MMU %s\n", riscv_feature_test(RISCV_FEAT_SVVPTC) ?
            "svvptc, new mappings need no fence" : "fencing every cpu after each new mapping");
}

#endif
