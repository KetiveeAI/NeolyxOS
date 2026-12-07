/*
 * NeolyxOS anonymous memory: mmap (11) / munmap (12)
 *
 * Spec: docs/kernel/proposals/beta-process-abi.md, section 5 (approved,
 * Beta ABI batch D2). Public constants: core/nx_file.h.
 *
 * Mappings are anonymous, private and zero-filled, and live in the mmap
 * area of the private user window: from one guard page above the brk
 * reserve (heap_max) to one guard page below the stack. Nothing else is
 * ever mapped there, so unmapping a range of the area can only remove
 * mmap pages. mm/mmap_area.c keeps one bit per page of the area for
 * placement (first fit, lowest address) and accounting; the bitmap is
 * allocated on a process's first mmap.
 *
 * Pages are mapped eagerly (no demand paging), so the memory class limit
 * and the PMM reserve (addrspace_map_alloc) refuse a mapping up front with
 * -ENOMEM instead of faulting later. Frames are freed by munmap, and by
 * addrspace_destroy when the process exits, is killed or calls exec; the
 * bookkeeping goes with nx_mmap_release() at the same points.
 *
 * Syscalls run with interrupts masked (process.c), so the per-process
 * state and the system-wide counter need no extra locking.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/nx_mmap.h"
#include "core/nx_file.h"
#include "core/process.h"
#include "core/syscall.h"
#include "mm/addrspace.h"
#include "mm/kheap.h"
#include "mm/mmap_area.h"

extern void serial_puts(const char *s);

#define PG MMAP_AREA_PAGE

/* Logs this many refusals per process, then one in REFUSAL_LOG_EVERY, so a
 * program that keeps retrying cannot flood the serial log */
#define REFUSAL_LOG_FIRST   8u
#define REFUSAL_LOG_EVERY   64u

typedef struct nx_mmap {
    mmap_area_t area;
    uint64_t    refusals;       /* -ENOMEM results, for log rate limiting */
    uint64_t    bits[];         /* MMAP_AREA_BITMAP_BYTES(area.pages) */
} nx_mmap_t;

static uint64_t g_mmap_pages;   /* pages mapped by mmap, all processes */

/* ============ Logging ============ */

static void mm_dec(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    if (v == 0) buf[--i] = '0';
    while (v > 0 && i > 0) { buf[--i] = (char)('0' + v % 10); v /= 10; }
    serial_puts(&buf[i]);
}

static void mm_hex(uint64_t v) {
    static const char hex[] = "0123456789ABCDEF";
    char buf[19];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; i++) buf[2 + i] = hex[(v >> (60 - 4 * i)) & 0xF];
    buf[18] = '\0';
    serial_puts(buf);
}

static void log_pid(const process_t *proc) {
    serial_puts("[MMAP] PID ");
    mm_dec(proc ? proc->pid : 0);
    serial_puts(": ");
}

/* -ENOMEM with a rate-limited log line naming the reason */
static int64_t refuse(process_t *proc, nx_mmap_t *st, uint64_t pages, const char *why) {
    uint64_t n = st ? ++st->refusals : 1;
    if (n <= REFUSAL_LOG_FIRST || (n % REFUSAL_LOG_EVERY) == 0) {
        log_pid(proc);
        serial_puts("mmap of ");
        mm_dec(pages * PG / 1024);
        serial_puts(" KB refused: ");
        serial_puts(why);
        if (n > REFUSAL_LOG_FIRST) {
            serial_puts(" (refusal ");
            mm_dec(n);
            serial_puts(")");
        }
        serial_puts("\n");
    }
    return -ENOMEM;
}

/* ============ Area ============ */

static uint64_t stack_bottom(void) {
    return USER_STACK_TOP - USER_STACK_SIZE_MAX;
}

/* The caller's area, set up on first use. NULL (logged) when the process
 * has no room for one or the kernel heap is out of memory. */
static nx_mmap_t *area_get(process_t *proc) {
    if (proc->mmap) return proc->mmap;

    uint64_t base = 0, end = 0;
    if (mmap_area_bounds(proc->heap_max, stack_bottom(), &base, &end) != 0) {
        log_pid(proc);
        serial_puts("no mmap area (the image and heap reserve reach the stack)\n");
        return NULL;
    }
    uint64_t pages = (end - base) / PG;
    uint64_t bytes = sizeof(nx_mmap_t) + MMAP_AREA_BITMAP_BYTES(pages);
    nx_mmap_t *st = (nx_mmap_t *)kzalloc((size_t)bytes);
    if (!st) {
        log_pid(proc);
        serial_puts("cannot allocate the mmap bitmap\n");
        return NULL;
    }
    if (mmap_area_init(&st->area, base, end, st->bits) != 0) {
        log_pid(proc);
        serial_puts("bad mmap area bounds\n");
        kfree(st);
        return NULL;
    }
    proc->mmap = st;

    log_pid(proc);
    serial_puts("mmap area ");
    mm_hex(base);
    serial_puts("-");
    mm_hex(end);
    serial_puts(" (");
    mm_dec((end - base) / 1024);
    serial_puts(" KB)\n");
    return st;
}

/* ============ Syscalls ============ */

/*
 * void *mmap(uint64_t hint, uint64_t len, uint32_t prot, uint32_t flags)
 *
 * Maps len bytes, rounded up to whole pages, of zero-filled private memory
 * and returns its page-aligned address. Errors: -EINVAL (len 0, hint not
 * 0, flags not exactly NX_MAP_ANON, prot not READ or READ|WRITE), -ENOMEM
 * (no free run large enough, or the memory class limit / PMM reserve
 * refused the pages). Addresses lie below USER_WINDOW_END, so a result is
 * never in the error range -4095..-1.
 */
int64_t sys_mmap_impl(uint64_t hint, uint64_t len, uint64_t prot, uint64_t flags, uint64_t a5) {
    (void)a5;

    if (hint != 0 || flags != NX_MAP_ANON) return -EINVAL;
    if (prot != NX_PROT_READ && prot != (NX_PROT_READ | NX_PROT_WRITE)) return -EINVAL;
    uint64_t pages = mmap_area_len_pages(len);
    if (pages == 0) return -EINVAL;

    process_t *proc = process_current();
    if (!proc || !proc->as || proc->heap_start == 0) {
        serial_puts("[MMAP] ERROR: caller has no user address space\n");
        return -ENOMEM;
    }

    nx_mmap_t *st = area_get(proc);
    if (!st) return -ENOMEM;
    if (pages > st->area.pages - st->area.used) {
        return refuse(proc, st, pages, "mmap area full");
    }

    uint64_t va = 0;
    if (mmap_area_find(&st->area, pages, &va) != 0) {
        return refuse(proc, st, pages, "no free range that large (fragmented)");
    }

    uint32_t asflags = (prot & NX_PROT_WRITE) ? AS_MAP_WRITE : 0;
    if (addrspace_map_alloc(proc->as, va, pages * PG, asflags) != 0) {
        /* Partial maps are undone: the range was free, so everything mapped
         * in it now came from this call */
        int64_t undone = addrspace_unmap_range(proc->as, va, pages * PG);
        if (undone < 0) {
            log_pid(proc);
            serial_puts("ERROR: cannot undo a partial mapping at ");
            mm_hex(va);
            serial_puts("\n");
        }
        return refuse(proc, st, pages, "out of memory (class limit or reserve)");
    }

    int64_t marked = mmap_area_set(&st->area, va, pages);
    if (marked != (int64_t)pages) {
        /* Cannot happen: find() returned a free run inside the area */
        log_pid(proc);
        serial_puts("ERROR: mmap bookkeeping disagrees at ");
        mm_hex(va);
        serial_puts("\n");
    }
    if (marked > 0) g_mmap_pages += (uint64_t)marked;
    return (int64_t)va;
}

/*
 * int munmap(uint64_t addr, uint64_t len)
 *
 * Removes every mapped page in [addr, addr + len) (len rounded up) and
 * gives the frames back to the PMM. addr must be page aligned and the
 * whole range inside the caller's mmap area (-EINVAL): this protects the
 * image, the heap and the stack. Pages in the range that are not mapped
 * are skipped, so an allocator may trim part of a mapping. Returns 0.
 */
int64_t sys_munmap_impl(uint64_t addr, uint64_t len, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;

    if (addr & (PG - 1)) return -EINVAL;
    uint64_t pages = mmap_area_len_pages(len);
    if (pages == 0) return -EINVAL;

    process_t *proc = process_current();
    if (!proc || !proc->as || proc->heap_start == 0) return -EINVAL;

    nx_mmap_t *st = proc->mmap;
    if (!st) {
        /* Nothing was ever mapped: check the range against the area the
         * process would get, so callers see the same errors either way */
        uint64_t base = 0, end = 0;
        if (mmap_area_bounds(proc->heap_max, stack_bottom(), &base, &end) != 0) return -EINVAL;
        if (addr < base || addr >= end || pages > (end - addr) / PG) return -EINVAL;
        return 0;
    }
    if (!mmap_area_contains(&st->area, addr, pages)) return -EINVAL;

    int64_t freed = addrspace_unmap_range(proc->as, addr, pages * PG);
    if (freed < 0) {
        log_pid(proc);
        serial_puts("ERROR: munmap could not release ");
        mm_hex(addr);
        serial_puts("; keeping the pages\n");
        return -EINVAL;
    }
    int64_t cleared = mmap_area_clear(&st->area, addr, pages);
    if (cleared < 0) cleared = 0;
    if (cleared != freed) {
        log_pid(proc);
        serial_puts("ERROR: munmap freed ");
        mm_dec((uint64_t)freed);
        serial_puts(" pages but ");
        mm_dec((uint64_t)cleared);
        serial_puts(" were recorded\n");
    }
    if ((uint64_t)cleared <= g_mmap_pages) {
        g_mmap_pages -= (uint64_t)cleared;
    } else {
        g_mmap_pages = 0;
    }
    return 0;
}

/* ============ Process lifetime ============ */

void nx_mmap_release(process_t *proc) {
    if (!proc || !proc->mmap) return;
    nx_mmap_t *st = proc->mmap;
    proc->mmap = NULL;

    uint64_t used = st->area.used;
    if (used <= g_mmap_pages) {
        g_mmap_pages -= used;
    } else {
        serial_puts("[MMAP] ERROR: system-wide mmap count below a process's pages\n");
        g_mmap_pages = 0;
    }
    if (used > 0) {
        log_pid(proc);
        serial_puts("released ");
        mm_dec(used * PG / 1024);
        serial_puts(" KB of mappings\n");
    }
    kfree(st);
}

uint64_t nx_mmap_total_bytes(void) {
    return g_mmap_pages * PG;
}
