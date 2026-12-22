/*
 * NeolyxOS host test - log rate limit for refused display and input calls
 *
 * Tests nx_deny_log_step (kernel/include/core/nx_display.h): the first
 * refusals are all logged, a looping app then gets at most one line per
 * period, and no refusal goes uncounted.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include "core/nx_display.h"

static int g_failed;

#define CHECK(cond) do { \
    if (!(cond)) { printf("FAIL line %d: %s\n", __LINE__, #cond); g_failed = 1; } \
} while (0)

int main(void) {
    nx_deny_log_t l = { 0 };
    uint64_t skipped = 99;

    /* The first NX_DENY_LOG_FULL refusals are logged, even at one instant */
    for (unsigned i = 0; i < NX_DENY_LOG_FULL; i++) {
        CHECK(nx_deny_log_step(&l, 1000, &skipped) == 1);
        CHECK(skipped == 0);
    }

    /* Then silence until a full period has passed since the last line */
    for (unsigned i = 0; i < 500; i++) CHECK(nx_deny_log_step(&l, 1000, &skipped) == 0);
    CHECK(nx_deny_log_step(&l, 1000 + NX_DENY_LOG_PERIOD_MS - 1, &skipped) == 0);
    CHECK(skipped == 0);
    CHECK(nx_deny_log_step(&l, 1000 + NX_DENY_LOG_PERIOD_MS, &skipped) == 1);
    CHECK(skipped == 501);

    /* The count starts again after each line */
    CHECK(nx_deny_log_step(&l, 1000 + 2 * NX_DENY_LOG_PERIOD_MS, &skipped) == 1);
    CHECK(skipped == 0);

    /* A minute of refusals every millisecond: at most one line per period,
     * and lines plus skipped refusals add up to all of them */
    nx_deny_log_t m = { 0 };
    uint64_t lines = 0, counted = 0;
    for (uint64_t t = 0; t < 60000; t++) {
        if (nx_deny_log_step(&m, t, &skipped)) { lines++; counted += 1 + skipped; }
    }
    CHECK(lines <= NX_DENY_LOG_FULL + 60000 / NX_DENY_LOG_PERIOD_MS);
    CHECK(lines > NX_DENY_LOG_FULL);
    CHECK(counted + m.skipped == 60000);

    printf("nx_display_test: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed;
}
