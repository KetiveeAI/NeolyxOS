/*
 * Host unit test for the mmap area bookkeeping (kernel/src/mm/mmap_area.c),
 * which places and accounts anonymous mappings for mmap (11) / munmap (12).
 *
 * Checks:
 *   - area bounds: one guard page after the heap reserve and one below the
 *     stack; no area when the reserve reaches the stack; for an image under
 *     40 MiB with the real window constants the area is at least 128 MiB
 *     (docs/kernel/proposals/beta-process-abi.md, section 5);
 *   - length rounding to pages, and 0 / overflowing lengths refused;
 *   - first fit at the lowest address, reuse of freed holes, refusal when
 *     no run is long enough (fragmentation) or the area is full;
 *   - range checks: unaligned, outside, straddling the end, overflow;
 *   - partial unmaps (trimming the head, the tail and the middle) and
 *     unmapping pages that are already free;
 *   - the used-page count against a reference model over 200,000 random
 *     map/unmap operations, ending with everything returned.
 *
 * Build and run from the repository root:
 *   gcc -std=c11 -O1 -Wall -Wextra -Ikernel/include \
 *       -o /tmp/mmap_area_test tests/host/mmap_area_test.c kernel/src/mm/mmap_area.c
 *   /tmp/mmap_area_test
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "mm/mmap_area.h"
#include "mm/addrspace.h"

static int g_fail, g_checks;

#define CHECK(cond, ...) do {                                   \
    g_checks++;                                                 \
    if (!(cond)) {                                              \
        g_fail++;                                               \
        printf("FAIL %s:%d: ", __FILE__, __LINE__);             \
        printf(__VA_ARGS__);                                    \
        printf("\n");                                           \
    }                                                           \
} while (0)

#define PG 4096ULL

/* Biggest area the kernel can have: the whole window */
#define MAX_PAGES ((USER_WINDOW_END - USER_WINDOW_BASE) / PG)
static uint64_t g_bits[MMAP_AREA_BITMAP_BYTES(MAX_PAGES) / 8];

static void test_bounds(void) {
    uint64_t b = 0, e = 0;
    CHECK(mmap_area_bounds(0x2000000, 0x3000000, &b, &e) == 0, "simple bounds");
    CHECK(b == 0x2001000 && e == 0x2FFF000, "guards: base %llx end %llx",
          (unsigned long long)b, (unsigned long long)e);

    /* Unaligned heap_max rounds up before the guard */
    CHECK(mmap_area_bounds(0x2000001, 0x3000000, &b, &e) == 0 && b == 0x2002000,
          "unaligned heap_max");

    /* Reserve reaching the stack (heap_max clamped by init_heap): no area */
    uint64_t stack_bottom = USER_STACK_TOP - USER_STACK_SIZE_MAX;
    CHECK(mmap_area_bounds(stack_bottom - PG, stack_bottom, &b, &e) != 0, "no room");
    CHECK(mmap_area_bounds(stack_bottom - 2 * PG, stack_bottom, &b, &e) != 0, "guards only");
    CHECK(mmap_area_bounds(stack_bottom - 3 * PG, stack_bottom, &b, &e) == 0 && e - b == PG,
          "one page between the guards");
    CHECK(mmap_area_bounds(~0ULL - PG, stack_bottom, &b, &e) != 0, "overflowing heap_max");
    CHECK(mmap_area_bounds(0x2000000, 0x3000000, NULL, &e) != 0, "NULL out");

    /* Real layout: image ends below 40 MiB, heap reserve 64 MiB */
    uint64_t brk = USER_WINDOW_BASE + 24ULL * 1024 * 1024;     /* 40 MiB */
    CHECK(mmap_area_bounds(brk + USER_HEAP_RESERVE, stack_bottom, &b, &e) == 0, "real layout");
    CHECK(e - b >= 128ULL * 1024 * 1024, "area for a 24 MiB image is %llu KiB, want >= 128 MiB",
          (unsigned long long)((e - b) / 1024));
    CHECK(MMAP_AREA_BITMAP_BYTES((e - b) / PG) <= 8192, "bitmap is %llu bytes",
          (unsigned long long)MMAP_AREA_BITMAP_BYTES((e - b) / PG));
}

static void test_lengths(void) {
    CHECK(mmap_area_len_pages(0) == 0, "len 0");
    CHECK(mmap_area_len_pages(1) == 1, "len 1");
    CHECK(mmap_area_len_pages(PG) == 1, "len page");
    CHECK(mmap_area_len_pages(PG + 1) == 2, "len page+1");
    CHECK(mmap_area_len_pages(~0ULL) == 0, "len overflow");
    CHECK(mmap_area_len_pages(~0ULL - PG + 2) == 0, "len overflow edge");
}

static void test_init(void) {
    mmap_area_t a;
    CHECK(mmap_area_init(NULL, 0x1000, 0x2000, g_bits) != 0, "NULL area");
    CHECK(mmap_area_init(&a, 0x1000, 0x2000, NULL) != 0, "NULL bits");
    CHECK(mmap_area_init(&a, 0x1001, 0x2000, g_bits) != 0, "unaligned base");
    CHECK(mmap_area_init(&a, 0x1000, 0x2001, g_bits) != 0, "unaligned end");
    CHECK(mmap_area_init(&a, 0x2000, 0x2000, g_bits) != 0, "empty");
    memset(g_bits, 0xFF, sizeof g_bits);
    CHECK(mmap_area_init(&a, 0x10000000, 0x10000000 + 130 * PG, g_bits) == 0, "init");
    CHECK(a.pages == 130 && a.used == 0, "pages %llu used %llu",
          (unsigned long long)a.pages, (unsigned long long)a.used);
    uint64_t va = 0;
    CHECK(mmap_area_find(&a, 130, &va) == 0 && va == a.base, "init clears every bit");
}

static void test_placement(void) {
    mmap_area_t a;
    const uint64_t base = 0x5000000;
    mmap_area_init(&a, base, base + 100 * PG, g_bits);
    uint64_t va = 0;

    CHECK(mmap_area_find(&a, 0, &va) != 0, "count 0");
    CHECK(mmap_area_find(&a, 101, &va) != 0, "larger than the area");
    CHECK(mmap_area_find(&a, 10, NULL) != 0, "NULL out");

    uint64_t x, y, z;
    CHECK(mmap_area_find(&a, 10, &x) == 0 && x == base, "first at base");
    CHECK(mmap_area_set(&a, x, 10) == 10, "set 10");
    CHECK(mmap_area_find(&a, 20, &y) == 0 && y == base + 10 * PG, "second follows");
    CHECK(mmap_area_set(&a, y, 20) == 20, "set 20");
    CHECK(mmap_area_find(&a, 5, &z) == 0 && z == base + 30 * PG, "third follows");
    CHECK(mmap_area_set(&a, z, 5) == 5, "set 5");
    CHECK(a.used == 35, "used 35");

    /* Free the first: a 10-page hole at the bottom */
    CHECK(mmap_area_clear(&a, x, 10) == 10, "clear 10");
    CHECK(mmap_area_find(&a, 10, &va) == 0 && va == base, "hole reused (first fit)");
    CHECK(mmap_area_find(&a, 11, &va) == 0 && va == base + 35 * PG, "too big for the hole");
    CHECK(mmap_area_set(&a, x, 10) == 10, "refill");

    /* Setting pages already in use changes nothing */
    CHECK(mmap_area_set(&a, x, 10) == 0 && a.used == 35, "double set");

    /* Fill to the end, then nothing fits */
    CHECK(mmap_area_find(&a, 65, &va) == 0 && va == base + 35 * PG, "rest");
    CHECK(mmap_area_set(&a, va, 65) == 65 && a.used == 100, "full");
    CHECK(mmap_area_find(&a, 1, &va) != 0, "full area refuses");

    /* Fragmentation: free every other page; 50 free pages but no run of 2 */
    for (uint64_t i = 0; i < 100; i += 2) mmap_area_clear(&a, base + i * PG, 1);
    CHECK(a.used == 50, "half used");
    CHECK(mmap_area_find(&a, 1, &va) == 0 && va == base, "single page fits");
    CHECK(mmap_area_find(&a, 2, &va) != 0, "no run of two");
    mmap_area_clear(&a, base, 100 * PG / PG);
    CHECK(a.used == 0, "all clear");
}

static void test_ranges(void) {
    mmap_area_t a;
    const uint64_t base = 0x6000000, end = base + 64 * PG;
    mmap_area_init(&a, base, end, g_bits);

    CHECK(!mmap_area_contains(&a, base + 1, 1), "unaligned");
    CHECK(!mmap_area_contains(&a, base - PG, 1), "below");
    CHECK(!mmap_area_contains(&a, end, 1), "at end");
    CHECK(!mmap_area_contains(&a, end - PG, 2), "straddles end");
    CHECK(!mmap_area_contains(&a, base, 0), "count 0");
    CHECK(!mmap_area_contains(&a, base, ~0ULL), "count overflow");
    CHECK(!mmap_area_contains(&a, ~0ULL & ~(PG - 1), 1), "high address");
    CHECK(mmap_area_contains(&a, base, 64), "whole area");
    CHECK(mmap_area_contains(&a, end - PG, 1), "last page");
    CHECK(mmap_area_set(&a, end - PG, 2) == -1, "set past end refused");
    CHECK(mmap_area_clear(&a, base - PG, 1) == -1, "clear below refused");
    CHECK(a.used == 0, "refusals change nothing");

    /* Partial unmaps of one 16-page mapping */
    uint64_t m = base + 8 * PG;
    CHECK(mmap_area_set(&a, m, 16) == 16, "map 16");
    CHECK(mmap_area_clear(&a, m, 2) == 2, "trim head");
    CHECK(mmap_area_clear(&a, m + 14 * PG, 2) == 2, "trim tail");
    CHECK(mmap_area_clear(&a, m + 6 * PG, 4) == 4, "punch middle");
    CHECK(a.used == 8, "8 left, got %llu", (unsigned long long)a.used);
    CHECK(mmap_area_test(&a, m + 2 * PG) && !mmap_area_test(&a, m + 6 * PG), "test bits");
    CHECK(!mmap_area_test(&a, end), "test outside");
    /* Unmapping a range that is partly free only counts what was in use */
    CHECK(mmap_area_clear(&a, m, 16) == 8 && a.used == 0, "clear mixed range");
    CHECK(mmap_area_clear(&a, m, 16) == 0, "clear free range");
}

/* Reference model: random maps and unmaps, checked page by page */
static uint8_t g_model[2048];

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;
static uint64_t rng(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static void test_random(void) {
    mmap_area_t a;
    const uint64_t n = sizeof g_model, base = 0x7000000;
    mmap_area_init(&a, base, base + n * PG, g_bits);
    memset(g_model, 0, sizeof g_model);
    uint64_t model_used = 0;
    int bad = 0;

    for (int op = 0; op < 200000 && !bad; op++) {
        if (rng() % 3 != 0) {
            uint64_t count = 1 + rng() % 64;
            uint64_t va = 0;
            int r = mmap_area_find(&a, count, &va);
            /* Model's first fit */
            uint64_t run = 0, want = ~0ULL;
            for (uint64_t i = 0; i < n; i++) {
                run = g_model[i] ? 0 : run + 1;
                if (run == count) { want = i + 1 - count; break; }
            }
            if (want == ~0ULL) {
                if (r == 0) { bad = 1; CHECK(0, "op %d: found a run the model has not", op); }
                continue;
            }
            if (r != 0 || va != base + want * PG) {
                bad = 1;
                CHECK(0, "op %d: find %d at %llx, model page %llu", op, r,
                      (unsigned long long)va, (unsigned long long)want);
                break;
            }
            if (mmap_area_set(&a, va, count) != (int64_t)count) { bad = 1; CHECK(0, "op %d: set", op); }
            memset(&g_model[want], 1, count);
            model_used += count;
        } else {
            uint64_t first = rng() % n;
            uint64_t count = 1 + rng() % 96;
            if (count > n - first) count = n - first;
            uint64_t expect = 0;
            for (uint64_t i = first; i < first + count; i++) {
                expect += g_model[i];
                g_model[i] = 0;
            }
            int64_t got = mmap_area_clear(&a, base + first * PG, count);
            if (got != (int64_t)expect) {
                bad = 1;
                CHECK(0, "op %d: clear freed %lld, model %llu", op, (long long)got,
                      (unsigned long long)expect);
            }
            model_used -= expect;
        }
        if (a.used != model_used) {
            bad = 1;
            CHECK(0, "op %d: used %llu, model %llu", op, (unsigned long long)a.used,
                  (unsigned long long)model_used);
        }
    }
    CHECK(!bad, "random sequence matched the model");

    /* Process exit / full munmap: everything returns */
    CHECK(mmap_area_clear(&a, base, n) == (int64_t)model_used, "final clear");
    CHECK(a.used == 0, "nothing left");
    uint64_t va = 0;
    CHECK(mmap_area_find(&a, n, &va) == 0 && va == base, "whole area free again");
}

int main(void) {
    test_bounds();
    test_lengths();
    test_init();
    test_placement();
    test_ranges();
    test_random();
    printf("mmap_area_test: %d checks, %d failed\n", g_checks, g_fail);
    printf("RESULT: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
