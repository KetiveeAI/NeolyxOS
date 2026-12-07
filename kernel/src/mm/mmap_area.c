/*
 * NeolyxOS mmap area: page bookkeeping for anonymous mappings (S3)
 *
 * See include/mm/mmap_area.h. Pure bookkeeping: no page tables, no
 * allocation, no logging, so it builds unchanged for host tests.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "mm/mmap_area.h"

#define PG MMAP_AREA_PAGE

int mmap_area_bounds(uint64_t heap_max, uint64_t stack_bottom,
                     uint64_t *base_out, uint64_t *end_out) {
    if (!base_out || !end_out) return -1;
    if (heap_max > (~0ULL) - 2 * PG) return -1;
    uint64_t base = ((heap_max + PG - 1) & ~(PG - 1)) + PG;    /* guard after the heap */
    uint64_t end = stack_bottom & ~(PG - 1);
    if (end < PG) return -1;
    end -= PG;                                                  /* guard below the stack */
    if (end <= base) return -1;
    *base_out = base;
    *end_out = end;
    return 0;
}

int mmap_area_init(mmap_area_t *a, uint64_t base, uint64_t end, uint64_t *bits) {
    if (!a || !bits) return -1;
    if ((base & (PG - 1)) || (end & (PG - 1)) || end <= base) return -1;
    a->base = base;
    a->end = end;
    a->pages = (end - base) / PG;
    a->used = 0;
    a->bits = bits;
    uint64_t words = MMAP_AREA_BITMAP_BYTES(a->pages) / 8;
    for (uint64_t i = 0; i < words; i++) bits[i] = 0;
    return 0;
}

uint64_t mmap_area_len_pages(uint64_t len) {
    if (len == 0 || len > (~0ULL) - (PG - 1)) return 0;
    return (len + PG - 1) / PG;
}

static inline int bit_get(const mmap_area_t *a, uint64_t i) {
    return (int)((a->bits[i / 64] >> (i % 64)) & 1ULL);
}

int mmap_area_find(const mmap_area_t *a, uint64_t count, uint64_t *va_out) {
    if (!a || !a->bits || !va_out || count == 0 || count > a->pages) return -1;
    uint64_t run = 0;
    uint64_t i = 0;
    while (i < a->pages) {
        /* Skip whole words that are full, at a word boundary */
        if ((i % 64) == 0 && a->bits[i / 64] == ~0ULL) {
            run = 0;
            i += 64;
            continue;
        }
        if (bit_get(a, i)) {
            run = 0;
        } else if (++run == count) {
            *va_out = a->base + (i + 1 - count) * PG;
            return 0;
        }
        i++;
    }
    return -1;
}

int mmap_area_contains(const mmap_area_t *a, uint64_t va, uint64_t count) {
    if (!a || count == 0 || (va & (PG - 1))) return 0;
    if (va < a->base || va >= a->end) return 0;
    uint64_t first = (va - a->base) / PG;
    return count <= a->pages - first;
}

int64_t mmap_area_set(mmap_area_t *a, uint64_t va, uint64_t count) {
    if (!a || !a->bits || !mmap_area_contains(a, va, count)) return -1;
    uint64_t first = (va - a->base) / PG;
    int64_t changed = 0;
    for (uint64_t i = first; i < first + count; i++) {
        uint64_t m = 1ULL << (i % 64);
        if (!(a->bits[i / 64] & m)) {
            a->bits[i / 64] |= m;
            changed++;
        }
    }
    a->used += (uint64_t)changed;
    return changed;
}

int64_t mmap_area_clear(mmap_area_t *a, uint64_t va, uint64_t count) {
    if (!a || !a->bits || !mmap_area_contains(a, va, count)) return -1;
    uint64_t first = (va - a->base) / PG;
    int64_t changed = 0;
    for (uint64_t i = first; i < first + count; i++) {
        uint64_t m = 1ULL << (i % 64);
        if (a->bits[i / 64] & m) {
            a->bits[i / 64] &= ~m;
            changed++;
        }
    }
    a->used -= (uint64_t)changed;
    return changed;
}

int mmap_area_test(const mmap_area_t *a, uint64_t va) {
    if (!mmap_area_contains(a, va & ~(PG - 1), 1)) return 0;
    return bit_get(a, (va - a->base) / PG);
}
