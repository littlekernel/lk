/*
 * Copyright (c) 2026 Kelvin Zhang
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */

#if ARCH_ARM64

#include <arch/arm64.h>
#include <arch/interrupts.h>
#include <inttypes.h>
#include <lib/unittest.h>
#include <lk/compiler.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

struct arm64_cache_loop_trace {
    uint64_t clidr;
    uint64_t mmfr2;
    uint64_t ccsidr[7];
    uint64_t *ops;
    uint32_t ops_cap;
    uint32_t op_count;
    uint32_t cur_level;
    uint32_t dsb_before_first_dc;
    uint32_t dsb_total;
    uint32_t dsb_since_last_dc;
    uint32_t level_dsb_mask;
    uint32_t bad_sysreg;
};

STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, clidr) == 0);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, mmfr2) == 8);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, ccsidr) == 16);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, ops) == 72);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, ops_cap) == 80);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, op_count) == 84);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, cur_level) == 88);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, dsb_before_first_dc) == 92);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, dsb_total) == 96);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, dsb_since_last_dc) == 100);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, level_dsb_mask) == 104);
STATIC_ASSERT(offsetof(struct arm64_cache_loop_trace, bad_sysreg) == 108);

extern void arm64_test_trace_cache_way_set_op(struct arm64_cache_loop_trace *trace);
extern uint64_t arm64_test_call_preserving_regs(void (*fn)(void));

#define CLIDR_CTYPE_ICACHE   1ULL
#define CLIDR_CTYPE_DCACHE   2ULL
#define CLIDR_CTYPE_SEPARATE 3ULL
#define CLIDR_CTYPE_UNIFIED  4ULL

#define CLIDR_LEVEL(level, ctype) ((ctype) << ((level) * 3))
#define CLIDR_LOC(loc)            ((uint64_t)(loc) << 24)
#define MMFR2_CCIDX_64BIT         (1ULL << 20)

static uint64_t make_ccsidr_32(uint32_t ways, uint32_t sets, uint32_t line_bytes) {
    uint32_t line_log2 = (uint32_t)__builtin_ctz(line_bytes);
    return ((uint64_t)(line_log2 - 4)) |
           ((uint64_t)(ways - 1) << 3) |
           ((uint64_t)(sets - 1) << 13);
}

static uint64_t make_ccsidr_ccidx(uint32_t ways, uint32_t sets, uint32_t line_bytes) {
    uint32_t line_log2 = (uint32_t)__builtin_ctz(line_bytes);
    return ((uint64_t)(line_log2 - 4)) |
           ((uint64_t)(ways - 1) << 3) |
           ((uint64_t)(sets - 1) << 32);
}

static uint64_t expected_dc_sw_operand(uint32_t level, uint32_t way, uint32_t ways,
                                       uint32_t set, uint32_t line_bytes) {
    uint32_t line_log2 = (uint32_t)__builtin_ctz(line_bytes);
    uint32_t way_shift = (ways > 1) ? (uint32_t)__builtin_clz(ways - 1) : 0;
    uint32_t op = (level << 1) | (set << line_log2);
    if (ways > 1) {
        op |= way << way_shift;
    }
    return op;
}

/* Verify that ops[offset .. offset + ways*sets) visits every (way, set) pair
 * at the given level in descending way, descending set order with RES0 high bits. */
static bool verify_level_ops(const uint64_t *ops, uint32_t *offset, uint32_t level,
                             uint32_t ways, uint32_t sets, uint32_t line_bytes) {
    uint32_t idx = *offset;
    for (uint32_t w = ways; w-- > 0;) {
        for (uint32_t s = sets; s-- > 0;) {
            uint64_t expected = expected_dc_sw_operand(level, w, ways, s, line_bytes);
            if (ops[idx] != expected) {
                unittest_printf("level %u way %u set %u: got %#" PRIx64 " expected %#" PRIx64 "\n",
                                level, w, s, ops[idx], expected);
                return false;
            }
            idx++;
        }
    }
    *offset = idx;
    return true;
}

static bool test_cache_way_set_legacy_ccsidr(void) {
    BEGIN_TEST;

    /* L1 separate 4-way 256-set 64B, L2 unified 8-way 512-set 64B, LoC = 2. */
    const uint32_t l1_ops = 4 * 256;
    const uint32_t l2_ops = 8 * 512;
    const uint32_t total_ops = l1_ops + l2_ops;

    uint64_t *ops = calloc(total_ops, sizeof(*ops));
    ASSERT_NONNULL(ops, "alloc ops");

    struct arm64_cache_loop_trace trace = {
        .clidr = CLIDR_LEVEL(0, CLIDR_CTYPE_SEPARATE) |
                 CLIDR_LEVEL(1, CLIDR_CTYPE_UNIFIED) |
                 CLIDR_LOC(2),
        .mmfr2 = 0,
        .ccsidr = {
            [0] = make_ccsidr_32(4, 256, 64),
            [1] = make_ccsidr_32(8, 512, 64),
        },
        .ops = ops,
        .ops_cap = total_ops,
    };

    arm64_test_trace_cache_way_set_op(&trace);

    EXPECT_EQ(0u, trace.bad_sysreg, "unexpected sysreg access");
    EXPECT_EQ(total_ops, trace.op_count, "total dc op count");
    EXPECT_GE(trace.dsb_before_first_dc, 1u, "dsb sy before first dc");
    EXPECT_GE(trace.dsb_since_last_dc, 1u, "dsb sy after final dc");
    EXPECT_EQ(0x3u, trace.level_dsb_mask, "dsb sy after each cache level");

    if (trace.op_count == total_ops) {
        uint32_t off = 0;
        EXPECT_TRUE(verify_level_ops(ops, &off, 0, 4, 256, 64), "L1 operands");
        EXPECT_TRUE(verify_level_ops(ops, &off, 1, 8, 512, 64), "L2 operands");
        EXPECT_EQ(total_ops, off, "consumed all ops");
    }

    free(ops);
    END_TEST;
}

static bool test_cache_way_set_feat_ccidx(void) {
    BEGIN_TEST;

    /*
     * Under FEAT_CCIDX, NumSets moves to bits [55:32], Associativity widens to
     * [23:3], and bits [27:13] are zero for typical associativities (<= 1024).
     * L3 exercises >1024 ways (1025-way, 1-set) to cover the widened way field.
     */
    const uint32_t l1_ops = 4 * 256;
    const uint32_t l2_ops = 8 * 2048;
    const uint32_t l3_ops = 1025 * 1;
    const uint32_t total_ops = l1_ops + l2_ops + l3_ops;

    uint64_t *ops = calloc(total_ops, sizeof(*ops));
    ASSERT_NONNULL(ops, "alloc ops");

    struct arm64_cache_loop_trace trace = {
        .clidr = CLIDR_LEVEL(0, CLIDR_CTYPE_SEPARATE) |
                 CLIDR_LEVEL(1, CLIDR_CTYPE_UNIFIED) |
                 CLIDR_LEVEL(2, CLIDR_CTYPE_UNIFIED) |
                 CLIDR_LOC(3),
        .mmfr2 = MMFR2_CCIDX_64BIT,
        .ccsidr = {
            [0] = make_ccsidr_ccidx(4, 256, 64),
            [1] = make_ccsidr_ccidx(8, 2048, 64),
            [2] = make_ccsidr_ccidx(1025, 1, 64),
        },
        .ops = ops,
        .ops_cap = total_ops,
    };

    arm64_test_trace_cache_way_set_op(&trace);

    EXPECT_EQ(0u, trace.bad_sysreg, "unexpected sysreg access");
    EXPECT_EQ(total_ops, trace.op_count, "total dc op count under FEAT_CCIDX");
    EXPECT_GE(trace.dsb_before_first_dc, 1u, "dsb sy before first dc");
    EXPECT_GE(trace.dsb_since_last_dc, 1u, "dsb sy after final dc");
    EXPECT_EQ(0x7u, trace.level_dsb_mask, "dsb sy after each cache level");

    if (trace.op_count == total_ops) {
        uint32_t off = 0;
        EXPECT_TRUE(verify_level_ops(ops, &off, 0, 4, 256, 64), "L1 FEAT_CCIDX operands");
        EXPECT_TRUE(verify_level_ops(ops, &off, 1, 8, 2048, 64), "L2 FEAT_CCIDX operands");
        EXPECT_TRUE(verify_level_ops(ops, &off, 2, 1025, 1, 64), "L3 >1024-way FEAT_CCIDX operands");
        EXPECT_EQ(total_ops, off, "consumed all ops");
    }

    free(ops);
    END_TEST;
}

static bool test_cache_way_set_edge_geometries(void) {
    BEGIN_TEST;

    /*
     * Exercise corner cases in one multi-level FEAT_CCIDX hierarchy:
     *   L1: I-cache only (skipped)
     *   L2: 1-way (direct-mapped), 4 sets, 64B lines
     *   L3: 2-way (way=1 sits at bit 31, tests unsigned b.hs), 1 set, 128B lines
     *   L4: 12-way (non-power-of-2 associativity), 16 sets, 64B lines
     *   L5: beyond LoC=4 (must not be touched)
     */
    const uint32_t total_ops = (1 * 4) + (2 * 1) + (12 * 16);
    uint64_t ops[256];
    ASSERT_LE(total_ops, countof(ops), "buffer fits");

    struct arm64_cache_loop_trace trace = {
        .clidr = CLIDR_LEVEL(0, CLIDR_CTYPE_ICACHE) |
                 CLIDR_LEVEL(1, CLIDR_CTYPE_DCACHE) |
                 CLIDR_LEVEL(2, CLIDR_CTYPE_UNIFIED) |
                 CLIDR_LEVEL(3, CLIDR_CTYPE_UNIFIED) |
                 CLIDR_LEVEL(4, CLIDR_CTYPE_UNIFIED) |
                 CLIDR_LOC(4),
        .mmfr2 = MMFR2_CCIDX_64BIT,
        .ccsidr = {
            [0] = make_ccsidr_ccidx(4, 64, 64),
            [1] = make_ccsidr_ccidx(1, 4, 64),
            [2] = make_ccsidr_ccidx(2, 1, 128),
            [3] = make_ccsidr_ccidx(12, 16, 64),
            [4] = make_ccsidr_ccidx(16, 64, 64),
        },
        .ops = ops,
        .ops_cap = countof(ops),
    };

    arm64_test_trace_cache_way_set_op(&trace);

    EXPECT_EQ(0u, trace.bad_sysreg, "unexpected sysreg access");
    EXPECT_EQ(total_ops, trace.op_count, "edge geometry op count");
    EXPECT_GE(trace.dsb_before_first_dc, 1u, "dsb sy before first dc");
    EXPECT_GE(trace.dsb_since_last_dc, 1u, "dsb sy after final dc");
    EXPECT_EQ((1u << 1) | (1u << 2) | (1u << 3), trace.level_dsb_mask,
              "dsb only for data/unified levels below LoC");

    uint32_t off = 0;
    EXPECT_TRUE(verify_level_ops(ops, &off, 1, 1, 4, 64), "L2 1-way operands");
    EXPECT_TRUE(verify_level_ops(ops, &off, 2, 2, 1, 128), "L3 2-way 1-set operands");
    EXPECT_TRUE(verify_level_ops(ops, &off, 3, 12, 16, 64), "L4 12-way operands");
    EXPECT_EQ(total_ops, off, "consumed all ops");

    /* LoC == 0: no DC ops emitted, pre-loop DSB still runs. */
    struct arm64_cache_loop_trace empty_trace = {
        .clidr = CLIDR_LEVEL(0, CLIDR_CTYPE_UNIFIED) | CLIDR_LOC(0),
        .mmfr2 = MMFR2_CCIDX_64BIT,
        .ccsidr = { [0] = make_ccsidr_ccidx(4, 64, 64) },
        .ops = ops,
        .ops_cap = countof(ops),
    };
    arm64_test_trace_cache_way_set_op(&empty_trace);
    EXPECT_EQ(0u, empty_trace.op_count, "LoC 0 emits no dc ops");
    EXPECT_EQ(1u, empty_trace.dsb_total, "LoC 0 still runs initial dsb");

    END_TEST;
}

static bool test_arm64_local_cache_all_live(void) {
    BEGIN_TEST;

    /*
     * Run the real clean / clean+invalidate entry points on this CPU with IRQs
     * masked so preemption cannot migrate the thread between writing CSSELR_EL1
     * and reading CCSIDR_EL1, and verify callee-saved registers and live memory
     * survive intact.
     */
    volatile uint64_t canary = 0x1122334455667788ULL;

    arch_interrupt_saved_state_t state = arch_interrupt_save();
    uint64_t clean_diff = arm64_test_call_preserving_regs(arm64_local_clean_cache_all);
    arch_interrupt_restore(state);

    EXPECT_EQ(0ULL, clean_diff,
              "arm64_local_clean_cache_all clobbered callee-saved registers");
    EXPECT_EQ(0x1122334455667788ULL, canary, "canary after clean");

    canary = 0x8877665544332211ULL;
    state = arch_interrupt_save();
    uint64_t clean_inv_diff =
        arm64_test_call_preserving_regs(arm64_local_clean_invalidate_cache_all);
    arch_interrupt_restore(state);

    EXPECT_EQ(0ULL, clean_inv_diff,
              "arm64_local_clean_invalidate_cache_all clobbered callee-saved registers");
    EXPECT_EQ(0x8877665544332211ULL, canary, "canary after clean+invalidate");

    END_TEST;
}

BEGIN_TEST_CASE(arm64_cache_tests)
RUN_TEST(test_cache_way_set_legacy_ccsidr);
RUN_TEST(test_cache_way_set_feat_ccidx);
RUN_TEST(test_cache_way_set_edge_geometries);
RUN_TEST(test_arm64_local_cache_all_live);
END_TEST_CASE(arm64_cache_tests)

#endif /* ARCH_ARM64 */
