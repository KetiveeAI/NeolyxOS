/*
 * Host unit test for the kernel's clock (kernel/include/drivers/pit_clock.h)
 * and for Unix time between two readings of the CMOS clock (wall_clock.h).
 *
 * Checks ops #783: the time is right when timer interrupts are missed or
 * repeated, it counts interrupts when there is no usable cycle counter, and it
 * never goes backwards whatever the counter does.
 *
 * Build and run from the repository root:
 *   gcc -std=c11 -O1 -Wall -Wextra -Ikernel/include -o /tmp/kernel_clock_test \
 *       tests/host/kernel_clock_test.c
 *   /tmp/kernel_clock_test
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <stdio.h>
#include "drivers/pit_clock.h"
#include "drivers/wall_clock.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond, msg) do { \
    checks++; \
    if (!(cond)) { failures++; printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

#define PER_MS 3494400ull

static void test_counter(void) {
    printf("[with a cycle counter]\n");
    pit_clock_t c = { 0 };
    uint64_t t = 123456789;
    for (int i = 0; i < 7; i++) pit_clock_tick(&c, 0);
    CHECK(c.ms == 7, "before calibration: interrupts count");
    pit_clock_calibrated(&c, PER_MS, t);
    CHECK(pit_clock_now(&c, t) == 7, "calibration does not move the time");

    /* An interrupt every 0.99985 ms, as the PIT's divisor gives, for 100 s */
    for (int i = 0; i < 100000; i++) { t += 3493876; pit_clock_tick(&c, t); }
    CHECK(c.ms == 7 + 100000ull * 3493876 / PER_MS, "regular interrupts: no part of a millisecond is lost");

    uint64_t before = c.ms;
    t += 18700 * PER_MS;
    CHECK(pit_clock_now(&c, t) == before + 18700, "18.7 s without interrupts: the time went on");
    for (int i = 0; i < 18700; i++) { t += 100; pit_clock_tick(&c, t); }
    CHECK(c.ms <= before + 18701, "18700 repeated interrupts do not count again");

    /* Reading much more often than once a millisecond */
    before = c.ms;
    uint64_t start = c.at;
    for (t = c.last; t < start + 50 * PER_MS; t += 997) (void)pit_clock_now(&c, t);
    CHECK(pit_clock_now(&c, start + 50 * PER_MS) == before + 50, "many readings lose nothing");
}

static void test_no_counter(void) {
    printf("[without a cycle counter]\n");
    pit_clock_t c = { 0 };
    for (int i = 0; i < 1000; i++) pit_clock_tick(&c, (uint64_t)i * 977 % 13);
    CHECK(c.ms == 1000, "each interrupt is a millisecond");
    CHECK(pit_clock_now(&c, 1ull << 60) == 1000, "the counter is not looked at");
}

static void test_bad_counter(void) {
    printf("[a counter that goes back or stops]\n");
    pit_clock_t c = { 0 };
    pit_clock_calibrated(&c, PER_MS, 1000 * PER_MS);
    CHECK(pit_clock_now(&c, 1500 * PER_MS) == 500, "runs");
    CHECK(pit_clock_now(&c, 20 * PER_MS) == 500, "counter went back: the time stands still");
    CHECK(pit_clock_now(&c, 30 * PER_MS) == 510, "and goes on from there");
    pit_clock_tick(&c, 5 * PER_MS);
    CHECK(c.ms == 511, "found by an interrupt: one millisecond");
    for (int i = 0; i < 100; i++) {
        pit_clock_tick(&c, 5 * PER_MS);
        (void)pit_clock_now(&c, 5 * PER_MS);
    }
    CHECK(c.ms == 611, "a counter that stopped: interrupts count");

    /* Anything at all: never backwards */
    uint64_t x = 88172645463325252ull, last = c.ms;
    int back = 0;
    for (int i = 0; i < 1000000; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        uint64_t cycles = x >> (x & 31);
        if (x & 64) pit_clock_tick(&c, cycles); else (void)pit_clock_now(&c, cycles);
        if (c.ms < last) back = 1;
        last = c.ms;
    }
    CHECK(!back, "random counter values: never backwards");
}

static void test_wall(void) {
    printf("[Unix time]\n");
    const uint64_t s = 1798173634;
    wall_clock_t w;
    wall_clock_start(&w, s, 5000);
    CHECK(wall_clock_now(&w, 5999) == s && wall_clock_now(&w, 6000) == s + 1, "runs by the kernel clock");
    CHECK(!wall_clock_check_due(&w, 64999) && wall_clock_check_due(&w, 65000), "compared once a minute");

    wall_clock_check(&w, 1, s + 61, 65000);
    CHECK(wall_clock_now(&w, 65000) == s + 60, "one second off is rounding: no change");
    CHECK(!wall_clock_check_due(&w, 65001), "the next comparison is a minute later");
    wall_clock_check(&w, 0, 0, 125000);
    CHECK(wall_clock_now(&w, 125000) == s + 120, "CMOS clock not readable: goes on");

    wall_clock_check(&w, 1, s + 200, 185000);
    CHECK(wall_clock_now(&w, 185000) == s + 200, "behind: corrected");

    wall_clock_check(&w, 1, s + 257, 245000);
    CHECK(wall_clock_now(&w, 245000) == s + 257 && wall_clock_now(&w, 246000) == s + 258, "3 s fast, not yet given out");
    CHECK(wall_clock_now(&w, 305000) == s + 317, "goes on");
    wall_clock_check(&w, 1, s + 312, 305000);
    CHECK(wall_clock_now(&w, 305000) == s + 317, "5 s fast: does not go back");
    CHECK(wall_clock_now(&w, 309000) == s + 317, "stands still meanwhile");
    CHECK(wall_clock_now(&w, 311000) == s + 318, "and goes on when the time is reached");

    wall_clock_check(&w, 1, s - 86400, 371000);
    CHECK(wall_clock_now(&w, 371000) == s - 86400, "somebody set the clock to yesterday: followed");
    CHECK(wall_clock_now(&w, 372000) == s - 86399, "and runs");
}

int main(void) {
    test_counter();
    test_no_counter();
    test_bad_counter();
    test_wall();
    printf("%d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
