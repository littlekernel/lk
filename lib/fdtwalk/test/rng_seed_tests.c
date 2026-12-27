/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <lib/fdtwalk.h>
#include <lib/unittest.h>
#include <libfdt.h>
#include <lk/err.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define FDT_SIZE 512

static bool rng_seed_is_replaced(void) {
    BEGIN_TEST;

    void *fdt = malloc(FDT_SIZE);
    ASSERT_NONNULL(fdt, "alloc");

    ASSERT_EQ(0, fdt_create_empty_tree(fdt, FDT_SIZE), "create");
    EXPECT_EQ(ERR_NOT_FOUND, fdtwalk_setup_rng_seed(fdt), "no /chosen");

    const int chosen = fdt_add_subnode(fdt, 0, "chosen");
    ASSERT_GE(chosen, 0, "/chosen");
    EXPECT_EQ(ERR_NOT_FOUND, fdtwalk_setup_rng_seed(fdt), "no seed");

    // Less than RAND_SEED_SIZE, so the system does not count this as a seed. The properties around
    // it are there to see that they are left alone.
    uint8_t seed[16];
    memset(seed, 0xa5, sizeof(seed));
    ASSERT_EQ(0, fdt_setprop_string(fdt, chosen, "before", "one"), "");
    ASSERT_EQ(0, fdt_setprop(fdt, chosen, "rng-seed", seed, sizeof(seed)), "");
    ASSERT_EQ(0, fdt_setprop_string(fdt, chosen, "after", "two"), "");

    EXPECT_EQ(NO_ERROR, fdtwalk_setup_rng_seed(fdt), "seed");

    int len = 0;
    const uint8_t *prop = fdt_getprop(fdt, chosen, "rng-seed", &len);
    ASSERT_NONNULL(prop, "still there");
    ASSERT_EQ((int)sizeof(seed), len, "same size");
    // one byte can come out the same, any 4 in a row not
    for (size_t i = 0; i < sizeof(seed); i += 4) {
        EXPECT_NE(0, memcmp(prop + i, seed + i, 4), "part of the old seed");
    }

    prop = fdt_getprop(fdt, chosen, "before", NULL);
    EXPECT_TRUE(prop && !strcmp((const char *)prop, "one"), "property before the seed");
    prop = fdt_getprop(fdt, chosen, "after", NULL);
    EXPECT_TRUE(prop && !strcmp((const char *)prop, "two"), "property after the seed");

    free(fdt);

    END_TEST;
}

BEGIN_TEST_CASE(fdtwalk_rng_seed_tests)
RUN_TEST(rng_seed_is_replaced)
END_TEST_CASE(fdtwalk_rng_seed_tests)
