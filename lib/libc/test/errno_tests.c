/*
 * Copyright (c) 2026 Travis Geiselbrecht
 *
 * Use of this source code is governed by a MIT-style
 * license that can be found in the LICENSE file or at
 * https://opensource.org/licenses/MIT
 */
#include <errno.h>
#include <kernel/thread.h>
#include <lib/unittest.h>
#include <lk/err.h>

// returns the errno it started with
static int errno_thread(void *arg) {
    const int initial = errno;
    errno = EINVAL;
    return initial;
}

static bool errno_per_thread(void) {
    BEGIN_TEST;

    errno = ERANGE;
    EXPECT_EQ(ERANGE, errno, "readback");

    thread_t *t = thread_create("errno", &errno_thread, NULL, DEFAULT_PRIORITY,
                                DEFAULT_STACK_SIZE);
    ASSERT_NONNULL(t, "thread_create");
    thread_resume(t);
    int ret = -1;
    ASSERT_EQ(NO_ERROR, thread_join(t, &ret, INFINITE_TIME), "join");
    EXPECT_EQ(0, ret, "inherited from the creating thread");
    EXPECT_EQ(ERANGE, errno, "changed by another thread");

    errno = 0;

    END_TEST;
}

BEGIN_TEST_CASE(errno_tests)
RUN_TEST(errno_per_thread)
END_TEST_CASE(errno_tests)
