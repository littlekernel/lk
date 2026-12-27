/*
 * Copyright (c) 2008-2014 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

#ifndef ASSEMBLY

/* before arch/ops.h so it leaves out its own versions of these */
#define ARCH_HAS_SPINLOOP_PAUSE 1
#define ARCH_HAS_RANDOM_SEED    1
#include <arch/ops.h>
#include <stdbool.h>
#include <lk/compiler.h>
#include <lk/reg.h>
#include <arch/arm64.h>
#include <arch/arm64/mp.h>


__BEGIN_CDECLS

#define ENABLE_CYCLE_COUNTER 1

extern bool arm64_cycle_counter_enabled;

static inline void arch_enable_fiqs(void) {
    CF;
    __asm__ volatile("msr daifclr, #1" ::: "memory");
}

static inline void arch_disable_fiqs(void) {
    __asm__ volatile("msr daifset, #1" ::: "memory");
    CF;
}

static inline bool arch_fiqs_disabled(void) {
    unsigned long state;

    __asm__ volatile("mrs %0, daif" : "=r"(state));
    state &= (1<<6);

    return !!state;
}

#define mb()        __asm__ volatile("dsb sy" : : : "memory")
#define rmb()       __asm__ volatile("dsb ld" : : : "memory")
#define wmb()       __asm__ volatile("dsb st" : : : "memory")

#if WITH_SMP
#define smp_mb()    __asm__ volatile("dmb ish" : : : "memory")
#define smp_rmb()   __asm__ volatile("dmb ishld" : : : "memory")
#define smp_wmb()   __asm__ volatile("dmb ishst" : : : "memory")
#else
#define smp_mb()    CF
#define smp_wmb()   CF
#define smp_rmb()   CF
#endif

static inline void arch_spinloop_pause(void) {
    __asm__ volatile("yield" ::: "memory");
}

/* FEAT_RNG */
bool arch_random_seed(ulong *out);

static inline ulong arch_cycle_count(void) {
    if (!arm64_cycle_counter_enabled) {
        return 0;
    }

    return ARM64_READ_SYSREG(pmccntr_el0);
}

/* use the cpu local thread context pointer to store current_thread */
static inline struct thread *arch_get_current_thread(void) {
    return (struct thread *)ARM64_READ_SYSREG(tpidr_el1);
}

static inline void arch_set_current_thread(struct thread *t) {
    ARM64_WRITE_SYSREG(tpidr_el1, (uint64_t)t);
}

__END_CDECLS

#endif // ASSEMBLY
