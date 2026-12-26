/*
 * Copyright (c) 2026 Kelvin Zhang
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

#if ARCH_ARM64

#include <lk/asm.h>
#include <arch/arm64/cache_loop.h>

/* Field offsets into struct arm64_cache_loop_trace (checked by STATIC_ASSERT in cache_tests.c). */
#define TRACE_CLIDR               0
#define TRACE_MMFR2               8
#define TRACE_CCSIDR              16
#define TRACE_OPS                 72
#define TRACE_OPS_CAP             80
#define TRACE_OP_COUNT            84
#define TRACE_CUR_LEVEL           88
#define TRACE_DSB_BEFORE_FIRST_DC 92
#define TRACE_DSB_TOTAL           96
#define TRACE_DSB_SINCE_LAST_DC   100
#define TRACE_LEVEL_DSB_MASK      104
#define TRACE_BAD_SYSREG          108

.text

/*
 * Intercept system register reads/writes, DC ops, and DSBs emitted by the
 * production cache_way_set_op macro so cache_tests.c can verify both 32-bit
 * CCSIDR_EL1 and FEAT_CCIDX 64-bit CCSIDR_EL1 geometries without hardware
 * cache modeling in QEMU.
 *
 * Only x16 and x17 are used as scratch registers here; cache_way_set_op uses
 * x0-x14, and x19 holds the trace struct pointer.
 */
.macro mrs reg, sysreg
.ifc \sysreg, clidr_el1
    ldr     \reg, [x19, #TRACE_CLIDR]
.else
.ifc \sysreg, s3_0_c0_c7_2
    ldr     \reg, [x19, #TRACE_MMFR2]
.else
.ifc \sysreg, ccsidr_el1
    ldr     w16, [x19, #TRACE_CUR_LEVEL]
    cmp     w16, #7
    b.hs    1f
    add     x17, x19, #TRACE_CCSIDR
    ldr     \reg, [x17, x16, lsl #3]
    b       2f
1:
    ldr     w16, [x19, #TRACE_BAD_SYSREG]
    add     w16, w16, #1
    str     w16, [x19, #TRACE_BAD_SYSREG]
    mov     \reg, #0
2:
.else
    ldr     w16, [x19, #TRACE_BAD_SYSREG]
    add     w16, w16, #1
    str     w16, [x19, #TRACE_BAD_SYSREG]
    mov     \reg, #0
.endif
.endif
.endif
.endm

.macro msr sysreg, reg
.ifc \sysreg, csselr_el1
    lsr     x16, \reg, #1
    str     w16, [x19, #TRACE_CUR_LEVEL]
.else
    ldr     w16, [x19, #TRACE_BAD_SYSREG]
    add     w16, w16, #1
    str     w16, [x19, #TRACE_BAD_SYSREG]
.endif
.endm

.macro dc op, reg
.ifnc \op, csw
    ldr     w16, [x19, #TRACE_BAD_SYSREG]
    add     w16, w16, #1
    str     w16, [x19, #TRACE_BAD_SYSREG]
.endif
    ldr     w16, [x19, #TRACE_OP_COUNT]
    ldr     w17, [x19, #TRACE_OPS_CAP]
    cmp     w16, w17
    b.hs    1f
    ldr     x17, [x19, #TRACE_OPS]
    str     \reg, [x17, x16, lsl #3]
1:
    add     w16, w16, #1
    str     w16, [x19, #TRACE_OP_COUNT]
    str     wzr, [x19, #TRACE_DSB_SINCE_LAST_DC]
.endm

.macro dsb opt
.ifnc \opt, sy
    ldr     w16, [x19, #TRACE_BAD_SYSREG]
    add     w16, w16, #1
    str     w16, [x19, #TRACE_BAD_SYSREG]
.endif
    ldr     w16, [x19, #TRACE_DSB_TOTAL]
    add     w16, w16, #1
    str     w16, [x19, #TRACE_DSB_TOTAL]
    ldr     w16, [x19, #TRACE_OP_COUNT]
    cbnz    w16, 1f
    ldr     w17, [x19, #TRACE_DSB_BEFORE_FIRST_DC]
    add     w17, w17, #1
    str     w17, [x19, #TRACE_DSB_BEFORE_FIRST_DC]
    b       2f
1:
    ldr     w16, [x19, #TRACE_DSB_SINCE_LAST_DC]
    add     w16, w16, #1
    str     w16, [x19, #TRACE_DSB_SINCE_LAST_DC]
    ldr     w16, [x19, #TRACE_CUR_LEVEL]
    mov     w17, #1
    lsl     w17, w17, w16
    ldr     w16, [x19, #TRACE_LEVEL_DSB_MASK]
    orr     w16, w16, w17
    str     w16, [x19, #TRACE_LEVEL_DSB_MASK]
2:
.endm

/* void arm64_test_trace_cache_way_set_op(struct arm64_cache_loop_trace *trace); */
FUNCTION(arm64_test_trace_cache_way_set_op)
    stp     x29, x30, [sp, #-16]!
    str     x19, [sp, #-16]!
    mov     x19, x0

    cache_way_set_op csw, test_trace

    ldr     x19, [sp], #16
    ldp     x29, x30, [sp], #16
    ret
END_FUNCTION(arm64_test_trace_cache_way_set_op)

.purgem mrs
.purgem msr
.purgem dc
.purgem dsb

/*
 * Call fn() (one of arm64_local_*_cache_all) with recognizable values in
 * callee-saved registers x19-x28 and return 0 iff all are preserved.
 *
 * uint64_t arm64_test_call_preserving_regs(void (*fn)(void));
 */
FUNCTION(arm64_test_call_preserving_regs)
    stp     x29, x30, [sp, #-96]!
    stp     x19, x20, [sp, #16]
    stp     x21, x22, [sp, #32]
    stp     x23, x24, [sp, #48]
    stp     x25, x26, [sp, #64]
    stp     x27, x28, [sp, #80]

    mov     x19, #0x191
    mov     x20, #0x202
    mov     x21, #0x213
    mov     x22, #0x224
    mov     x23, #0x235
    mov     x24, #0x246
    mov     x25, #0x257
    mov     x26, #0x268
    mov     x27, #0x279
    mov     x28, #0x28a

    blr     x0

    mov     x0, #0
    sub     x1, x19, #0x191
    orr     x0, x0, x1
    sub     x1, x20, #0x202
    orr     x0, x0, x1
    sub     x1, x21, #0x213
    orr     x0, x0, x1
    sub     x1, x22, #0x224
    orr     x0, x0, x1
    sub     x1, x23, #0x235
    orr     x0, x0, x1
    sub     x1, x24, #0x246
    orr     x0, x0, x1
    sub     x1, x25, #0x257
    orr     x0, x0, x1
    sub     x1, x26, #0x268
    orr     x0, x0, x1
    sub     x1, x27, #0x279
    orr     x0, x0, x1
    sub     x1, x28, #0x28a
    orr     x0, x0, x1

    ldp     x27, x28, [sp, #80]
    ldp     x25, x26, [sp, #64]
    ldp     x23, x24, [sp, #48]
    ldp     x21, x22, [sp, #32]
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #96
    ret
END_FUNCTION(arm64_test_call_preserving_regs)

#endif /* ARCH_ARM64 */
