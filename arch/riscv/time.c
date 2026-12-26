/*
 * Copyright (c) 2018 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lk/reg.h>
#include <lk/debug.h>
#include <lk/trace.h>
#include <lk/err.h>
#include <lk/trace.h>

#include <arch/riscv/feature.h>

#include <arch/riscv.h>
#include <arch/ops.h>

#include <platform.h>
#include <platform/timer.h>

#define LOCAL_TRACE 0

static platform_timer_callback timer_cb;
static void *timer_arg;

status_t platform_set_oneshot_timer (platform_timer_callback callback, void *arg, lk_time_t interval) {
    LTRACEF("cb %p, arg %p, interval %u\n", callback, arg, interval);

    // disable timer
    riscv_csr_clear(RISCV_CSR_XIE, RISCV_CSR_XIE_TIE);

    timer_cb = callback;
    timer_arg = arg;

    // enable the timer
    riscv_csr_set(RISCV_CSR_XIE, RISCV_CSR_XIE_TIE);

    // convert interval to ticks, rounding up so the timer never fires early
    uint64_t ticks = riscv_get_time() + (((uint64_t)interval * ARCH_RISCV_MTIME_RATE + 999u) / 1000u);
#if RISCV_M_MODE
    clint_set_timer(ticks);
#elif RISCV_S_MODE
    if (riscv_feature_test(RISCV_FEAT_SSTC)) {
#if __riscv_xlen == 64
        riscv_csr_write(RISCV_CSR_STIMECMP, ticks);
#else
        riscv_csr_write(RISCV_CSR_STIMECMPH, ticks >> 32);
        riscv_csr_write(RISCV_CSR_STIMECMP, ticks);
#endif
    } else {
        sbi_set_timer(ticks);
    }
#endif

    return NO_ERROR;
}


lk_bigtime_t current_time_hires(void) {
#if ARCH_RISCV_MTIME_RATE % 1000000 == 0
    return riscv_get_time() / (ARCH_RISCV_MTIME_RATE / 1000000u);
#else
    const uint64_t ticks = riscv_get_time();
    const uint64_t sec = ticks / ARCH_RISCV_MTIME_RATE;
    const uint64_t rem = ticks % ARCH_RISCV_MTIME_RATE;
    return sec * 1000000ULL + (rem * 1000000ULL) / ARCH_RISCV_MTIME_RATE;
#endif
}

lk_time_t current_time(void) {
#if ARCH_RISCV_MTIME_RATE % 1000 == 0
    return (lk_time_t)(riscv_get_time() / (ARCH_RISCV_MTIME_RATE / 1000u));
#else
    const uint64_t ticks = riscv_get_time();
    const uint64_t sec = ticks / ARCH_RISCV_MTIME_RATE;
    const uint64_t rem = ticks % ARCH_RISCV_MTIME_RATE;
    return (lk_time_t)(sec * 1000ULL + (rem * 1000ULL) / ARCH_RISCV_MTIME_RATE);
#endif
}

void platform_stop_timer(void) {
    riscv_csr_clear(RISCV_CSR_XIE, RISCV_CSR_XIE_TIE);
}

enum handler_return riscv_timer_exception(void) {
    LTRACEF("tick\n");

    riscv_csr_clear(RISCV_CSR_XIE, RISCV_CSR_XIE_TIE);

    enum handler_return ret = INT_NO_RESCHEDULE;
    if (timer_cb) {
        ret = timer_cb(timer_arg, current_time());
    }

    return ret;
}
