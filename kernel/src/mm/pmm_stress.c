/*
 * NeolyxOS PMM stress test (test builds only)
 *
 * Built only with "make -B PMM_STRESS=1" (or 2) in kernel/; a normal kernel
 * has none of this code. It runs once at boot, after the kernel page tables
 * are active and before the first process, and checks design rule 6 of
 * docs/kernel/proposals/beta-memory-layout.md: every page the PMM hands out
 * is memory the kernel can use, and no two pages are the same memory.
 *
 *   1. take every free page and fill it with a pattern made from its address
 *   2. check the pattern on every page, only after all of them were written,
 *      so two addresses that reach the same memory are found
 *   3. free every page and compare the free count with the start value
 *
 * It also reads 1 MB from the first disk into a buffer above 4 GB and compares
 * it with the same read below 4 GB: DMA must reach the high address, directly
 * or through the bounce buffer of a 32-bit controller (-DAHCI_TEST_32BIT,
 * which also writes the same data back from the high buffer).
 *
 * PMM_STRESS=2 then takes the free RAM below 4 GB again and keeps it, so
 * the desktop, its page tables, stacks and shared memory live above 4 GB.
 *
 * The taken pages form a list through their first word, so the test needs
 * no other memory.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "mm/pmm.h"
#include "mm/addrspace.h"

extern void serial_puts(const char *s);
extern void serial_putc(char c);
extern int ahci_read(int port, uint64_t lba, uint32_t count, void *buffer);
extern int ahci_write(int port, uint64_t lba, uint32_t count, const void *buffer);

#define WORDS   (PAGE_SIZE / 8)

static void st_dec(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    do { buf[--i] = (char)('0' + v % 10); v /= 10; } while (v > 0 && i > 0);
    serial_puts(&buf[i]);
}

static void st_hex(uint64_t v) {
    static const char hex[] = "0123456789ABCDEF";
    serial_puts("0x");
    for (int i = 60; i >= 0; i -= 4) serial_putc(hex[(v >> i) & 0xF]);
}

static uint64_t st_free_pages(void) {
    pmm_stats_t st;
    pmm_get_stats(&st);
    return st.free_pages;
}

static uint64_t st_pattern(uint64_t addr, uint64_t word) {
    return (addr + word * 8) * 0x9E3779B97F4A7C15ULL;
}

static void st_error(const char *what, uint64_t addr, uint64_t *errors) {
    if ((*errors)++ >= 10) return;      /* keep the log readable */
    serial_puts("[PMM-STRESS] ERROR: ");
    serial_puts(what);
    serial_puts(" at ");
    st_hex(addr);
    serial_puts("\n");
}

#define DMA_PAGES   256u                            /* 1 MB: more than one bounce */
#define DMA_SECTORS (DMA_PAGES * PAGE_SIZE / 512u)

static void st_fill(uint64_t addr, uint64_t value) {
    uint64_t *p = (uint64_t *)addr;
    for (uint64_t i = 0; i < DMA_PAGES * WORDS; i++) p[i] = value;
}

static int st_same(uint64_t a, uint64_t b) {
    const uint64_t *x = (const uint64_t *)a, *y = (const uint64_t *)b;
    for (uint64_t i = 0; i < DMA_PAGES * WORDS; i++) if (x[i] != y[i]) return 0;
    return 1;
}

/* Disk DMA to memory above 4 GB, compared with the same read below it */
static void st_dma(uint64_t *errors) {
    uint64_t low = pmm_alloc_pages_below(DMA_PAGES, PMM_4GB);
    pmm_range_t r;
    uint64_t high = 0;
    for (int i = 0; high == 0 && pmm_high_ram_range(i, &r); i++) {
        /* Nothing runs yet and every page above 4 GB was just freed: use
         * the end of the range without allocating it */
        if (r.end - r.base >= DMA_PAGES * PAGE_SIZE * 2) high = r.end - DMA_PAGES * PAGE_SIZE;
    }
    if (!low || !high) {
        serial_puts("[PMM-STRESS] disk DMA above 4 GB: not run (no RAM there)\n");
        if (low) pmm_free_pages(low, DMA_PAGES);
        return;
    }
    st_fill(low, 0x1111111111111111ULL);
    st_fill(high, 0x2222222222222222ULL);
    if (ahci_read(0, 0, DMA_SECTORS, (void *)low) != 0 ||
        ahci_read(0, 0, DMA_SECTORS, (void *)high) != 0) {
        st_error("disk read failed", high, errors);
    } else if (!st_same(low, high)) {
        st_error("disk read above 4 GB gave other data", high, errors);
    } else {
        serial_puts("[PMM-STRESS] disk read above 4 GB matches, buffer ");
        st_hex(high);
        serial_puts("\n");
    }
#ifdef AHCI_TEST_32BIT
    if (*errors == 0) {
        if (ahci_write(0, 0, DMA_SECTORS, (const void *)high) != 0) {
            st_error("disk write failed", high, errors);
        }
        st_fill(low, 0x3333333333333333ULL);
        if (ahci_read(0, 0, DMA_SECTORS, (void *)low) != 0 || !st_same(low, high)) {
            st_error("disk write above 4 GB wrote other data", high, errors);
        } else {
            serial_puts("[PMM-STRESS] disk write above 4 GB matches\n");
        }
    }
#endif
    pmm_free_pages(low, DMA_PAGES);
}

int pmm_stress_run(void) {
    uint64_t errors = 0, taken = 0, high = 0, top = 0, list = 0;
    uint64_t before = st_free_pages();

    serial_puts("[PMM-STRESS] start: ");
    st_dec(before);
    serial_puts(" free pages\n");

    for (;;) {
        uint64_t page = pmm_alloc_page();
        if (page == 0) break;
        if (!pmm_kernel_reachable(page, PAGE_SIZE) || (page & (PAGE_SIZE - 1)) ||
            (page >= USER_WINDOW_BASE && page < USER_WINDOW_END)) {
            /* Never touch it: it stays allocated and the count will differ */
            st_error("unusable page handed out", page, &errors);
            continue;
        }
        if (page >= PMM_4GB && high++ == 0) {
            /* Low memory is used up: a limited request must fail, not
             * return a page above its limit */
            uint64_t low = pmm_alloc_pages_below(1, PMM_4GB);
            if (low != 0) {
                st_error("page below 4 GB although none was free", low, &errors);
                pmm_free_page(low);
            }
        }
        uint64_t *p = (uint64_t *)page;
        p[0] = list;
        for (uint64_t i = 1; i < WORDS; i++) p[i] = st_pattern(page, i);
        list = page;
        if (page > top) top = page;
        taken++;
    }
    serial_puts("[PMM-STRESS] taken and written: ");
    st_dec(taken);
    serial_puts(" pages, ");
    st_dec(high);
    serial_puts(" above 4 GB, highest ");
    st_hex(top);
    serial_puts("\n");
    if (taken != before) st_error("page count differs from the free count", taken, &errors);
    if (st_free_pages() != 0) st_error("pages still counted as free", 0, &errors);

    uint64_t freed = 0;
    while (list != 0 && freed < taken) {
        uint64_t *p = (uint64_t *)list;
        uint64_t next = p[0];
        for (uint64_t i = 1; i < WORDS; i++) {
            if (p[i] != st_pattern(list, i)) {
                st_error("wrong data", (uint64_t)&p[i], &errors);
                break;
            }
        }
        if (next != 0 && !pmm_kernel_reachable(next, PAGE_SIZE)) {
            st_error("list damaged", list, &errors);
            break;
        }
        pmm_free_page(list);
        list = next;
        freed++;
    }
    uint64_t after = st_free_pages();
    serial_puts("[PMM-STRESS] verified and freed: ");
    st_dec(freed);
    serial_puts(" pages; free pages ");
    st_dec(before);
    serial_puts(" before, ");
    st_dec(after);
    serial_puts(" after\n");
    if (freed != taken || after != before) st_error("free count not restored", after, &errors);

    st_dma(&errors);

#if PMM_STRESS_TEST >= 2
    /* Only while there is plenty above 4 GB to run on */
    if (high >= (512ULL << 20) / PAGE_SIZE) {
        uint64_t held = 0;
        for (;;) {
            uint64_t page = pmm_alloc_page();
            if (page == 0) break;
            if (page >= PMM_4GB) { pmm_free_page(page); break; }
            held++;
        }
        serial_puts("[PMM-STRESS] holding ");
        st_dec(held);
        serial_puts(" pages: no free RAM below 4 GB from here on\n");
    } else {
        serial_puts("[PMM-STRESS] not holding low RAM: too little above 4 GB\n");
    }
#endif

    serial_puts(errors ? "[PMM-STRESS] RESULT: FAIL\n" : "[PMM-STRESS] RESULT: PASS\n");
    return errors ? -1 : 0;
}
