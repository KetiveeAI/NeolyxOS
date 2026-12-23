/*
 * Host unit test for RAM above 4 GB (D7, docs/kernel/proposals/
 * beta-memory-layout.md): the PMM (kernel/src/mm/pmm.c) and the kernel
 * identity map (kernel/src/arch/x86_64/paging.c) together.
 *
 * Checks:
 *   - which RAM is recorded from a UEFI memory map: types, merging of
 *     adjacent, unsorted and overlapping entries, holes, the 64 GB limit,
 *     memory that cannot be cached, invalid entries, a full range table;
 *   - the page tables built from it: every RAM page above 4 GB is mapped to
 *     itself, kernel only, write-back, with 2 MB pages except at the edges;
 *     holes and device memory are not mapped;
 *   - every page the PMM hands out above 4 GB is mapped, also when page
 *     tables run out part way (the rest is taken away from the PMM);
 *   - pmm_alloc_pages_below never returns memory at or above its limit;
 *   - a device range that overlaps RAM is not mapped over it.
 *
 * The page tables are real host memory: paging.c reaches them through their
 * "physical" address, which is the host pointer here.
 *
 * Build and run from the repository root:
 *   gcc -std=c11 -O1 -Wall -Wextra -DPMM_HOST_TEST -Ikernel/include -no-pie \
 *       -Wl,--defsym=_kernel_end=0x200000 -o /tmp/pmm_high_test tests/host/pmm_high_test.c
 *   /tmp/pmm_high_test
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static int g_fail, g_checks, g_lock_errors;

static void pmm_host_lock_error(void) { g_lock_errors++; }

/* Kernel symbols; the log is kept so that messages can be counted */
static char g_log[1 << 20];
static size_t g_log_len;
void serial_putc(char c) { if (g_log_len + 1 < sizeof g_log) { g_log[g_log_len++] = c; g_log[g_log_len] = 0; } }
void serial_puts(const char *s) { while (*s) serial_putc(*s++); }
static void log_clear(void) { g_log_len = 0; g_log[0] = 0; }
static int log_count(const char *what) {
    int n = 0;
    for (const char *p = g_log; (p = strstr(p, what)) != NULL; p++) n++;
    return n;
}
void addrspace_reserve_window(void) { }

#include "../../kernel/src/mm/pmm.c"

/* Page tables come from host memory, with a limit to test running out */
static long g_tables_left = -1;             /* -1: no limit */
static uint64_t table_page(void) {
    if (g_tables_left == 0) return 0;
    if (g_tables_left > 0) g_tables_left--;
    void *p = aligned_alloc(4096, 4096);
    if (!p) { perror("aligned_alloc"); exit(2); }
    return (uint64_t)(uintptr_t)p;          /* never freed: a short test */
}
#define pmm_alloc_page  table_page
#define serial_hex64    paging_serial_hex64
#include "../../kernel/src/arch/x86_64/paging.c"
#undef pmm_alloc_page
#undef serial_hex64

#define MB (1ULL << 20)
#define GB (1ULL << 30)

static void check(int ok, const char *what) {
    g_checks++;
    if (!ok) {
        printf("FAIL %s\n", what);
        g_fail = 1;
    }
}

static uefi_memory_descriptor_t g_map[256];
static int g_n;
static void map_reset(void) {
    memset(g_map, 0, sizeof g_map);
    g_n = 0;
}
static void map_add(uint32_t type, uint64_t start, uint64_t size, uint64_t attr) {
    g_map[g_n].type = type;
    g_map[g_n].physical_start = start;
    g_map[g_n].num_pages = size / PAGE_SIZE;
    g_map[g_n].attribute = attr;
    g_n++;
}
static void boot(void) {
    log_clear();
    pmm_init(g_map, (uint64_t)g_n * sizeof g_map[0], sizeof g_map[0]);
    g_mmio_count = 0;
    g_kernel_tables_built = 0;
    g_tables_left = -1;
    g_pml4_phys = alloc_page_table();
}
static int range_is(int i, uint64_t base, uint64_t end) {
    pmm_range_t r;
    return pmm_high_ram_range(i, &r) && r.base == base && r.end == end;
}
static int range_count(void) {
    pmm_range_t r;
    int n = 0;
    while (pmm_high_ram_range(n, &r)) n++;
    return n;
}

/* The leaf entry that maps virt, and the page size; 0 when unmapped */
static uint64_t leaf(uint64_t virt, uint64_t *size) {
    uint64_t table = g_pml4_phys;
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t e = ((uint64_t *)table)[(virt >> shift) & 511];
        if (!(e & PAGE_PRESENT)) return 0;
        if (shift == 12 || (e & PAGE_LARGE)) { *size = 1ULL << shift; return e; }
        table = e & PHYS_ADDR_MASK;
    }
    return 0;
}
/* Mapped to itself, writable, kernel only, write-back */
static int good_ram(uint64_t addr) {
    uint64_t size = 0, e = leaf(addr, &size);
    if (!e) return 0;
    uint64_t phys = (e & PHYS_ADDR_MASK & ~(size - 1)) + (addr & (size - 1));
    return phys == addr && (e & PAGE_WRITE) && !(e & (PAGE_USER | PAGE_NOCACHE | PAGE_WRITETHROUGH));
}
static int unmapped(uint64_t addr) { uint64_t s; return leaf(addr, &s) == 0; }

/* Compare the whole map above 4 GB with the recorded ranges, page by page */
static int map_equals_ranges(uint64_t up_to) {
    for (uint64_t a = PMM_4GB; a < up_to; a += PAGE_SIZE) {
        int ram = pmm_kernel_reachable(a, PAGE_SIZE);
        if (ram ? !good_ram(a) : !unmapped(a)) {
            printf("     differs at 0x%llx (ram %d)\n", (unsigned long long)a, ram);
            return 0;
        }
    }
    return 1;
}
/* No free page above 4 GB may be outside the map */
static int free_pages_mapped(void) {
    for (uint64_t p = PMM_4GB / PAGE_SIZE; p < MAX_PAGES; p++) {
        if (!bitmap_test(p) && !good_ram(p * PAGE_SIZE)) return 0;
    }
    return 1;
}

static void test_8gb(void) {
    map_reset();
    map_add(UEFI_CONVENTIONAL, 0, 2 * GB, UEFI_MEMORY_WB);
    map_add(UEFI_RESERVED, 0xB0000000ULL, 256 * MB, 0);
    map_add(UEFI_CONVENTIONAL, 4 * GB, 6 * GB, UEFI_MEMORY_WB | 0x7);
    map_add(UEFI_RESERVED, 0xFD00000000ULL, 12 * GB, 0);
    boot();
    check(range_count() == 1 && range_is(0, 4 * GB, 10 * GB), "8 GB: one range 4-10 GB");
    ram_map_above_4gb();
    check(map_equals_ranges(11 * GB), "8 GB: map equals the RAM ranges");
    uint64_t s = 0;
    leaf(4 * GB, &s);
    check(s == SIZE_2MB, "8 GB: 2 MB pages used");
    check(unmapped(0xFD00000000ULL), "8 GB: reserved range near 1 TB not mapped");
    check(free_pages_mapped(), "8 GB: every free page is mapped");
    check(log_count("KB of RAM above") == 0 && log_count("GB limit") == 0, "8 GB: no warnings");
    /* one PDPT is shared with nothing here, plus one PD per GB */
    check(log_count("Page tables for RAM above 4 GB: 28 KB") == 1, "8 GB: 6 PDs and the PDPT");
}

static void test_edges(void) {
    /* Unsorted, adjacent and overlapping entries, odd sizes, holes, types */
    map_reset();
    map_add(UEFI_CONVENTIONAL, 0, 64 * MB, 0);
    map_add(UEFI_CONVENTIONAL, 4 * GB + 9 * MB, 3 * MB + 12288, 0);        /* D */
    map_add(UEFI_LOADER_DATA, 4 * GB + 3 * MB, 5 * MB, 0);                 /* B */
    map_add(UEFI_CONVENTIONAL, 4 * GB, 3 * MB, 0);                         /* A, touches B */
    map_add(UEFI_BOOT_SERVICES_DATA, 4 * GB + 7 * MB, 1 * MB + 4096, 0);   /* C, overlaps B */
    map_add(UEFI_MMIO, 4 * GB + 20 * MB, 2 * MB, 0);
    map_add(UEFI_RUNTIME_SERVICES_DATA, 4 * GB + 22 * MB, 16384, 0);
    map_add(UEFI_ACPI_NVS, 4 * GB + 24 * MB, 8192, 0);
    map_add(UEFI_PERSISTENT, 4 * GB + 30 * MB, 2 * MB, 0);
    map_add(UEFI_UNUSABLE, 4 * GB + 40 * MB, 2 * MB, 0);
    map_add(UEFI_CONVENTIONAL, 4 * GB + 50 * MB, 2 * MB, 0x1);             /* uncacheable only */
    map_add(UEFI_CONVENTIONAL, 4 * GB + 60 * MB + 123, 2 * MB, 0);         /* unaligned */
    map_add(UEFI_CONVENTIONAL, 0xFFFFFFFFFFFFF000ULL, 8192, 0);            /* wraps */
    boot();
    check(range_count() == 4, "edges: four ranges");
    check(range_is(0, 4 * GB, 4 * GB + 8 * MB + 4096), "edges: A, B and C merged");
    check(range_is(1, 4 * GB + 9 * MB, 4 * GB + 12 * MB + 12288), "edges: D separate");
    check(range_is(2, 4 * GB + 22 * MB, 4 * GB + 22 * MB + 16384), "edges: runtime services recorded");
    check(range_is(3, 4 * GB + 24 * MB, 4 * GB + 24 * MB + 8192), "edges: ACPI NVS recorded");
    check(pmm_stats.free_pages == (63 * MB - 1 * MB + 8 * MB + 4096 + 3 * MB + 12288) / PAGE_SIZE,
          "edges: overlapping pages counted once, others not free");
    check(bitmap_test((4 * GB + 22 * MB) / PAGE_SIZE) && bitmap_test((4 * GB + 24 * MB) / PAGE_SIZE),
          "edges: runtime services and ACPI NVS never handed out");
    check(log_count("invalid memory map entry") == 2, "edges: two invalid entries reported");
    check(log_count("KB of RAM above 4 GB left out") == 1, "edges: uncacheable RAM reported");
    ram_map_above_4gb();
    check(map_equals_ranges(4 * GB + 128 * MB), "edges: map equals the RAM ranges");
    check(free_pages_mapped(), "edges: every free page is mapped");
    uint64_t s = 0;
    leaf(4 * GB + 9 * MB, &s);
    check(s == 4096, "edges: 4 KB pages at an unaligned start");
    leaf(4 * GB + 10 * MB, &s);
    check(s == SIZE_2MB, "edges: 2 MB page inside the same range");
    check(!pmm_kernel_reachable(4 * GB + 8 * MB, 2 * MB), "edges: a span over a hole is not reachable");
    check(pmm_kernel_reachable(4 * GB - 4096, 8192), "edges: a span over 4 GB is reachable");
    check(!pmm_kernel_reachable(4096, 0) && !pmm_kernel_reachable(~0ULL - 10, 4096),
          "edges: empty and wrapping spans are not reachable");
    uint64_t before = pmm_stats.free_pages;
    pmm_free_page(4 * GB + 20 * MB);
    check(pmm_stats.free_pages == before, "edges: freeing device memory is refused");
}

static void test_limit(void) {
    map_reset();
    map_add(UEFI_CONVENTIONAL, 0, 2 * GB, 0);
    map_add(UEFI_CONVENTIONAL, 4 * GB, 70 * GB, 0);         /* 10 GB too much */
    map_add(UEFI_CONVENTIONAL, 80 * GB, 2 * GB, 0);
    boot();
    check(range_count() == 1 && range_is(0, 4 * GB, 64 * GB), "limit: range ends at 64 GB");
    check(log_count("12288 MB of RAM above the 64 GB limit ignored") == 1, "limit: reported once");
    check(pmm_stats.total_memory == 62 * GB, "limit: ignored RAM is not in the total");
    ram_map_above_4gb();
    check(good_ram(64 * GB - 4096) && unmapped(64 * GB) && unmapped(80 * GB), "limit: map ends at 64 GB");
    check(free_pages_mapped(), "limit: every free page is mapped");
    check(log_count("Page tables for RAM above 4 GB: 244 KB") == 1, "limit: 60 PDs and the PDPT");
    /* The top page can be handed out and given back */
    uint64_t rest = pmm_alloc_pages(60 * GB / PAGE_SIZE);
    check(rest == 4 * GB, "limit: one run of 60 GB");
    pmm_free_pages(rest, 60 * GB / PAGE_SIZE);
}

static void test_below(void) {
    map_reset();
    map_add(UEFI_CONVENTIONAL, 0, 4 * MB, 0);               /* 2 MB free: kernel ends at 2 MB */
    map_add(UEFI_CONVENTIONAL, 4 * GB, 16 * MB, 0);
    boot();
    uint64_t start = pmm_stats.free_pages;
    uint64_t a = pmm_alloc_pages_below(16, PMM_4GB);
    check(a == 2 * MB, "below: lowest run");
    check(pmm_alloc_pages_below(1024, PMM_4GB) == 0, "below: too large for low memory fails");
    check(pmm_alloc_pages_below(1, 2 * MB + 16 * 4096) == 0, "below: nothing free under the limit");
    uint64_t b = pmm_alloc_pages_below(1, 2 * MB + 17 * 4096);
    check(b == 2 * MB + 16 * 4096, "below: last page under the limit");
    uint64_t c = pmm_alloc_pages_below(1, 2 * MB + 18 * 4096 + 4095);
    check(c == 2 * MB + 17 * 4096, "below: limit rounded down");
    check(pmm_alloc_pages_below(0, PMM_4GB) == 0 && pmm_alloc_pages_below(1, 0) == 0 &&
          pmm_alloc_pages_below((size_t)-1, ~0ULL) == 0, "below: zero and huge requests refused");
    uint64_t low = 0, p;
    while ((p = pmm_alloc_page()) != 0 && p < PMM_4GB) low++;
    check(p == 4 * GB && low == 512 - 18, "below: ordinary allocation moves on to high memory");
    check(pmm_alloc_pages_below(1, PMM_4GB) == 0, "below: no fallback to high memory");
    uint64_t h = pmm_alloc_pages_below(2, ~0ULL);
    check(h == 4 * GB + 4096, "below: a high limit allows high memory");
    pmm_free_pages(h, 2);
    pmm_free_page(p);
    pmm_free_pages(a, 16);
    check(pmm_alloc_pages_below(16, PMM_4GB) == a, "below: freed run is found again");
    pmm_free_pages(a, 16);
    pmm_free_page(b);
    pmm_free_page(c);
    for (uint64_t i = 18; i < 512; i++) pmm_free_page(2 * MB + i * 4096);
    check(pmm_stats.free_pages == start, "below: free count restored");
}

static void test_no_tables(void) {
    /* Page tables run out after 3 GB of the 6 GB */
    map_reset();
    map_add(UEFI_CONVENTIONAL, 0, 1 * GB, 0);
    map_add(UEFI_CONVENTIONAL, 4 * GB, 6 * GB, 0);
    boot();
    uint64_t start = pmm_stats.free_pages;
    g_tables_left = 4;                                      /* PDPT and three PDs */
    ram_map_above_4gb();
    check(range_is(0, 4 * GB, 7 * GB), "no tables: range cut at the mapped part");
    check(start - pmm_stats.free_pages == 3 * GB / PAGE_SIZE, "no tables: the rest is not free");
    check(map_equals_ranges(10 * GB) && free_pages_mapped(), "no tables: free pages are mapped");
    check(!pmm_kernel_reachable(7 * GB, 4096), "no tables: the rest is not reachable");

    boot();
    g_tables_left = 0;
    ram_map_above_4gb();
    check(!pmm_kernel_reachable(4 * GB, 4096) && free_pages_mapped() &&
          pmm_stats.free_pages == start - 6 * GB / PAGE_SIZE, "no tables at all: no high memory used");
}

static void test_many_ranges(void) {
    map_reset();
    map_add(UEFI_CONVENTIONAL, 0, 64 * MB, 0);
    for (int i = PMM_HIGH_RANGES_MAX + 5; i > 0; i--) {     /* highest first */
        map_add(UEFI_CONVENTIONAL, 4 * GB + (uint64_t)i * 8 * MB, 4 * MB, 0);
    }
    boot();
    check(range_count() == PMM_HIGH_RANGES_MAX, "many: table full");
    check(log_count("20480 KB of RAM above 4 GB left out") == 1, "many: the rest reported");
    int sorted = 1;
    for (int i = 1; i < pmm_high_count; i++) if (pmm_high[i - 1].end >= pmm_high[i].base) sorted = 0;
    check(sorted, "many: sorted and disjoint");
    ram_map_above_4gb();
    check(map_equals_ranges(5 * GB) && free_pages_mapped(), "many: map equals the RAM ranges");
    /* One entry that covers them all merges everything */
    map_add(UEFI_CONVENTIONAL, 4 * GB, 1 * GB, 0);
    boot();
    check(range_count() == 1 && range_is(0, 4 * GB, 5 * GB), "many: merged into one");
}

static void test_mmio(void) {
    map_reset();
    map_add(UEFI_CONVENTIONAL, 0, 64 * MB, 0);
    map_add(UEFI_CONVENTIONAL, 4 * GB, 1 * GB, 0);
    boot();
    check(paging_mmio_register(8 * GB, 16384) == 0, "mmio: device above RAM registered");
    check(paging_mmio_register(5 * GB - 4096, 8192) == 0, "mmio: overlapping device registered");
    ram_map_above_4gb();
    mmio_map_registered();
    uint64_t s = 0, e = leaf(8 * GB, &s);
    check((e & PAGE_NOCACHE) && s == 4096 && !pmm_kernel_reachable(8 * GB, 4096),
          "mmio: device mapped uncached and not RAM");
    check(good_ram(5 * GB - 4096) && unmapped(5 * GB) && log_count("overlaps RAM") == 1,
          "mmio: a device range over RAM is refused");
}

static void test_bad_map(void) {
    pmm_init(NULL, 0, 48);
    check(pmm_alloc_page() == 0, "bad map: no memory without a map");
    map_reset();
    map_add(UEFI_CONVENTIONAL, 0, 64 * MB, 0);
    pmm_init(g_map, sizeof g_map[0], 0);
    check(pmm_alloc_page() == 0 && pmm_alloc_pages(4) == 0, "bad map: descriptor size 0 refused");
}

int main(void) {
    test_8gb();
    test_edges();
    test_limit();
    test_below();
    test_no_tables();
    test_many_ranges();
    test_mmio();
    test_bad_map();
    check(pmm_lock == 0 && g_lock_errors == 0, "lock always released");
    printf("%d checks\nRESULT: %s\n", g_checks, g_fail ? "FAIL" : "PASS");
    return g_fail;
}
