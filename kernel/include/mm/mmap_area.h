/*
 * NeolyxOS mmap area: page bookkeeping for anonymous mappings (S3)
 *
 * Spec: docs/kernel/proposals/beta-process-abi.md, section 5.
 *
 * Each process that calls mmap gets an area of its private user window,
 * between the brk reserve and the stack, each side behind one guard page:
 *
 *   heap_max + 1 guard page                    area base
 *   ... mappings, first fit, lowest address ...
 *   stack bottom - 1 guard page                area end
 *
 * This module only tracks which pages of the area are in use (one bit per
 * page). It touches no page tables and allocates nothing, so it runs the
 * same in the kernel and in host tests (tests/host/mmap_area_test.c) and
 * in the nxlibc host emulation of the kernel (tests/host/libc_host_sys.c).
 * The caller provides the bitmap storage (MMAP_AREA_BITMAP_BYTES(pages)).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_MMAP_AREA_H
#define NEOLYX_MMAP_AREA_H

#include <stdint.h>

#define MMAP_AREA_PAGE              4096ULL

/* Bytes of bitmap storage for an area of `pages` pages (whole 64-bit words) */
#define MMAP_AREA_BITMAP_BYTES(pages) ((((uint64_t)(pages) + 63ULL) / 64ULL) * 8ULL)

typedef struct mmap_area {
    uint64_t  base;         /* first byte of the area (page aligned) */
    uint64_t  end;          /* one past the last byte (page aligned) */
    uint64_t  pages;        /* (end - base) / page */
    uint64_t  used;         /* pages marked in use */
    uint64_t *bits;         /* one bit per page; 1 = in use */
} mmap_area_t;

/**
 * Compute the area for a process from its brk reserve end and stack bottom.
 * One guard page is left after heap_max and one before the stack.
 *
 * @param heap_max      highest address brk may reach
 * @param stack_bottom  lowest address of the user stack
 * @param base_out      area base (page aligned)
 * @param end_out       area end (page aligned)
 * @return 0, or -1 when no page fits between the guards (or bad input)
 */
int mmap_area_bounds(uint64_t heap_max, uint64_t stack_bottom,
                     uint64_t *base_out, uint64_t *end_out);

/**
 * Set up an area over [base, end) with every page free.
 * bits must hold MMAP_AREA_BITMAP_BYTES((end - base) / page) bytes.
 *
 * @return 0, or -1 for a NULL argument, unaligned or empty range
 */
int mmap_area_init(mmap_area_t *a, uint64_t base, uint64_t end, uint64_t *bits);

/**
 * Round a byte length up to whole pages.
 * @return page count, or 0 when len is 0 or the rounding overflows
 */
uint64_t mmap_area_len_pages(uint64_t len);

/**
 * Find the lowest run of `count` free pages (first fit). Marks nothing.
 *
 * @return 0 and the run's address in *va_out, or -1 when no run fits
 */
int mmap_area_find(const mmap_area_t *a, uint64_t count, uint64_t *va_out);

/**
 * Whether [va, va + count pages) lies inside the area. va must be page
 * aligned. Overflow is rejected.
 */
int mmap_area_contains(const mmap_area_t *a, uint64_t va, uint64_t count);

/**
 * Mark count pages at va in use. The range must be inside the area.
 * @return pages that changed from free to in use, or -1 for a bad range
 */
int64_t mmap_area_set(mmap_area_t *a, uint64_t va, uint64_t count);

/**
 * Mark count pages at va free. The range must be inside the area; pages
 * already free are skipped.
 * @return pages that changed from in use to free, or -1 for a bad range
 */
int64_t mmap_area_clear(mmap_area_t *a, uint64_t va, uint64_t count);

/** Whether the page at va (inside the area) is in use. 0 outside the area. */
int mmap_area_test(const mmap_area_t *a, uint64_t va);

#endif /* NEOLYX_MMAP_AREA_H */
