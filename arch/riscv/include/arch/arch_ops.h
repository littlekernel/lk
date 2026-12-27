/*
 * Copyright (c) 2015 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#pragma once

/* before arch/ops.h so it leaves out its own versions of these */
#define ARCH_HAS_SPINLOOP_PAUSE 1
#define ARCH_HAS_RANDOM_SEED    1
#include <arch/ops.h>
#include <lk/compiler.h>
#include <lk/debug.h>
#include <arch/riscv.h>
#include <arch/riscv/csr.h>
#include <arch/riscv/clint.h>


static inline struct thread *arch_get_current_thread(void) {
    return riscv_get_current_thread();
}

static inline void arch_set_current_thread(struct thread *t) {
    riscv_set_current_thread(t);
}

static inline void arch_spinloop_pause(void) {
    /* Zihintpause "pause", spelled out so it assembles without the extension in
     * -march; a core without the extension executes it as an empty fence */
    __asm__ volatile(".insn i 0x0f, 0, x0, x0, 0x010" ::: "memory");
}

/* Zkr */
__BEGIN_CDECLS
bool arch_random_seed(ulong *out);
__END_CDECLS

static inline ulong arch_cycle_count(void) {
#if RISCV_M_MODE
    // use M version of the cycle if we're in machine mode. Some
    // cpus dont have a U mode alias for this.
    return riscv_csr_read(RISCV_CSR_MCYCLE);
#else
    return riscv_csr_read(RISCV_CSR_CYCLE);
#endif
}

static inline uint arch_curr_cpu_num(void) {
#if WITH_SMP
    return riscv_get_percpu()->cpu_num;
#else
    return 0;
#endif
}

// i/o: device input/output, which includes CSR reads/writes for FENCE purposes
#define mb()        __asm__ volatile("fence iorw,iorw" ::: "memory")
#define wmb()       __asm__ volatile("fence ow,ow" ::: "memory")
#define rmb()       __asm__ volatile("fence ir,ir" ::: "memory")

#if WITH_SMP
#define smp_mb()    __asm__ volatile("fence rw,rw" ::: "memory")
#define smp_wmb()   __asm__ volatile("fence w,w" ::: "memory")
#define smp_rmb()   __asm__ volatile("fence r,r" ::: "memory")
#else
#define smp_mb()    CF
#define smp_wmb()   CF
#define smp_rmb()   CF
#endif


