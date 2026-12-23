/*
 * NeolyxOS Physical Memory Manager Implementation
 * 
 * Bitmap-based page frame allocator.
 * Production-quality, security-focused, clean code.
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "mm/addrspace.h"
#include "mm/pmm.h"

/* ============ External Dependencies ============ */

/* Serial debug output (from minimal kernel) */
extern void serial_puts(const char *s);
extern void serial_putc(char c);

/* Memory operations (we implement these ourselves - no libc) */
static void *pmm_memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    while (n--) *p++ = (uint8_t)c;
    return s;
}

/* ============ PMM State ============ */

/* Initialization flag - catch bugs early */
static int pmm_initialized = 0;

/* Bitmap: 1 bit per page, 0 = free, 1 = used/reserved */
static uint8_t pmm_bitmap[BITMAP_SIZE];

/* Statistics */
static pmm_stats_t pmm_stats;

/* Highest usable physical address */
static uint64_t pmm_max_address = 0;

/* RAM ranges above 4 GB, sorted and disjoint. Filled by pmm_init (the UEFI
 * map itself sits in memory the PMM may hand out later), read by
 * paging_init, and constant once the kernel page tables are active. */
static pmm_range_t pmm_high[PMM_HIGH_RANGES_MAX];
static int pmm_high_count = 0;

_Static_assert(MAX_PHYSICAL_MEMORY <= AS_SHARED_BASE,
               "identity-mapped RAM must stay below the shared-memory region");

/* Spinlock for bitmap and statistics.
 * Interrupts are disabled while it is held and the caller's interrupt
 * flag is restored on release: a caller that runs with interrupts off
 * (IRQ handlers, irq_save regions, early boot) keeps them off. The old
 * lock always executed STI on release, which re-enabled interrupts inside
 * such regions. Single core today; the test-and-set keeps it correct
 * once SMP arrives (a ticket lock would add fairness). */
static volatile int pmm_lock = 0;

#define PMM_RFLAGS_IF 0x200ULL

#ifndef PMM_HOST_TEST
static inline uint64_t pmm_spin_lock(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    while (__sync_lock_test_and_set(&pmm_lock, 1)) {
        __asm__ volatile("pause");
    }
    return flags;
}

static inline void pmm_spin_unlock(uint64_t flags) {
    __sync_lock_release(&pmm_lock);
    if (flags & PMM_RFLAGS_IF) __asm__ volatile("sti" : : : "memory");
}
#else
/* tests/host/pmm_test.c: CLI/STI are privileged in a host process. The
 * test checks that every lock is released (pmm_lock back to 0). */
static inline uint64_t pmm_spin_lock(void) {
    if (__sync_lock_test_and_set(&pmm_lock, 1)) pmm_host_lock_error();
    return PMM_RFLAGS_IF;
}

static inline void pmm_spin_unlock(uint64_t flags) {
    (void)flags;
    __sync_lock_release(&pmm_lock);
}
#endif

/* Lowest bitmap byte that may still contain a free page. Invariant:
 * every byte below it is 0xFF. Allocation searches from here instead of
 * from page 0, and a free moves it back down, so the result is exactly
 * the lowest free page, as before, without rescanning the used prefix.
 * Low-first placement also keeps early driver allocations below 4 GB. */
static uint64_t pmm_hint_byte = 0;

/* One past the last bitmap byte that can hold a free page. Searches stop
 * here, so a small machine does not scan the bitmap of a 64 GB one. */
static uint64_t pmm_top_byte = 0;

/* Memory reserve (K0b): free pages ordinary user allocations may not
 * take. Set once in pmm_init: max(32 MiB, 2% of usable RAM), at most
 * 128 MiB and at most a quarter of usable RAM. System-class processes
 * may use its upper half; the lower half is left to the kernel (kernel
 * stacks, kernel heap, page tables, DMA buffers). */
#define PMM_RESERVE_MIN_PAGES   ((32ULL * 1024 * 1024) / PAGE_SIZE)
#define PMM_RESERVE_MAX_PAGES   ((128ULL * 1024 * 1024) / PAGE_SIZE)
static uint64_t pmm_reserve = 0;

/* K1 memory pressure level (NX_MEM_*), derived from free pages against the
 * reserve with hysteresis (pmm_pressure_next). Changed only under the PMM
 * lock; pmm_pressure_seq counts changes and pmm_pressure_dirty tells the
 * timer tick to log and wake waiters outside the lock. */
static uint32_t pmm_pressure = PMM_PRESSURE_NORMAL;
static uint64_t pmm_pressure_seq_no = 0;
static volatile int pmm_pressure_dirty = 0;

/* Kernel end symbol from linker script */
extern uint8_t _kernel_end[];

/* ============ Helper Functions ============ */

/* Convert physical address to page index */
static inline uint64_t addr_to_page(uint64_t addr) {
    return addr >> PAGE_SHIFT;
}

/* Convert page index to physical address */
static inline uint64_t page_to_addr(uint64_t page) {
    return page << PAGE_SHIFT;
}

/* Set bit in bitmap (mark page as used) */
static inline void bitmap_set(uint64_t page) {
    if (page < MAX_PAGES) {
        pmm_bitmap[page / 8] |= (1 << (page % 8));
    }
}

/* Clear bit in bitmap (mark page as free) */
static inline void bitmap_clear(uint64_t page) {
    if (page < MAX_PAGES) {
        pmm_bitmap[page / 8] &= ~(1 << (page % 8));
    }
}

/* Test bit in bitmap (1 = used, 0 = free) */
static inline int bitmap_test(uint64_t page) {
    if (page >= MAX_PAGES) return 1;  /* Out of range = used */
    return (pmm_bitmap[page / 8] >> (page % 8)) & 1;
}

/* Print hex value to serial */
static void serial_hex64(uint64_t val) {
    const char hex[] = "0123456789ABCDEF";
    serial_puts("0x");
    for (int i = 60; i >= 0; i -= 4) {
        serial_putc(hex[(val >> i) & 0xF]);
    }
}

static void serial_dec(uint64_t val) {
    char buf[21];
    int i = 20;
    buf[i--] = '\0';
    if (val == 0) {
        serial_putc('0');
        return;
    }
    while (val > 0 && i >= 0) {
        buf[i--] = '0' + (val % 10);
        val /= 10;
    }
    serial_puts(&buf[i + 1]);
}

/* ============ PMM Implementation ============ */

uint32_t pmm_pressure_next(uint32_t cur, uint64_t free_pages, uint64_t reserve) {
    /* Enter WARN at 3R (leave above 4R), CRITICAL at 1.5R (leave above 2R) */
    if (reserve == 0) return PMM_PRESSURE_NORMAL;
    if (free_pages <= reserve + reserve / 2) return PMM_PRESSURE_CRITICAL;
    if (cur == PMM_PRESSURE_CRITICAL && free_pages <= 2 * reserve) return PMM_PRESSURE_CRITICAL;
    if (free_pages <= 3 * reserve) return PMM_PRESSURE_WARN;
    if (cur != PMM_PRESSURE_NORMAL && free_pages <= 4 * reserve) return PMM_PRESSURE_WARN;
    return PMM_PRESSURE_NORMAL;
}

/* Caller holds the PMM lock */
static inline void pmm_pressure_update_locked(void) {
    uint32_t next = pmm_pressure_next(pmm_pressure, pmm_stats.free_pages, pmm_reserve);
    if (next != pmm_pressure) {
        pmm_pressure = next;
        pmm_pressure_seq_no++;
        pmm_pressure_dirty = 1;
    }
}

/* ============ RAM above 4 GB ============ */

/*
 * Types that are RAM: mapped write-back above 4 GB. Everything else (holes,
 * MMIO, reserved, unusable, persistent) stays unmapped there, because a
 * write-back mapping lets the CPU read device registers speculatively.
 */
static int pmm_type_is_ram(uint32_t type) {
    switch (type) {
    case UEFI_LOADER_CODE:
    case UEFI_LOADER_DATA:
    case UEFI_BOOT_SERVICES_CODE:
    case UEFI_BOOT_SERVICES_DATA:
    case UEFI_RUNTIME_SERVICES_CODE:
    case UEFI_RUNTIME_SERVICES_DATA:
    case UEFI_CONVENTIONAL:
    case UEFI_ACPI_RECLAIM:
    case UEFI_ACPI_NVS:
        return 1;
    default:
        return 0;
    }
}

/*
 * Record a RAM range above 4 GB. The table stays sorted, and ranges that
 * touch or overlap are merged, so paging_init() sees disjoint ranges with a
 * gap between them. Returns 1 when recorded, 0 when the table is full.
 */
static int pmm_high_add(uint64_t base, uint64_t end) {
    int i = 0;
    while (i < pmm_high_count && pmm_high[i].end < base) i++;

    int j = i;              /* [i, j) touch or overlap the new range */
    while (j < pmm_high_count && pmm_high[j].base <= end) {
        if (pmm_high[j].base < base) base = pmm_high[j].base;
        if (pmm_high[j].end > end) end = pmm_high[j].end;
        j++;
    }

    if (j == i) {
        if (pmm_high_count >= PMM_HIGH_RANGES_MAX) return 0;
        for (int k = pmm_high_count; k > i; k--) pmm_high[k] = pmm_high[k - 1];
        pmm_high_count++;
    } else {
        int gone = j - i - 1;
        for (int k = i + 1; k + gone < pmm_high_count; k++) pmm_high[k] = pmm_high[k + gone];
        pmm_high_count -= gone;
    }
    pmm_high[i].base = base;
    pmm_high[i].end = end;
    return 1;
}

int pmm_high_ram_range(int index, pmm_range_t *out) {
    if (!out || index < 0 || index >= pmm_high_count) return 0;
    *out = pmm_high[index];
    return 1;
}

int pmm_kernel_reachable(uint64_t addr, uint64_t size) {
    uint64_t end = addr + size;
    if (size == 0 || end < addr) return 0;
    if (end <= PMM_4GB) return 1;
    if (addr < PMM_4GB) addr = PMM_4GB;     /* the part below is always mapped */
    for (int i = 0; i < pmm_high_count; i++) {
        if (addr >= pmm_high[i].base && end <= pmm_high[i].end) return 1;
    }
    return 0;
}

void pmm_drop_high_ram(uint64_t from) {
    for (int i = 0; i < pmm_high_count; i++) {
        uint64_t end = pmm_high[i].end;
        if (from < pmm_high[i].base || from >= end) continue;
        /* Take the pages out of the allocator before the range shrinks */
        pmm_reserve_region(from, end - from);
        pmm_high[i].end = from;             /* may leave an empty range */
        serial_puts("[PMM] WARNING: RAM ");
        serial_hex64(from);
        serial_puts(" - ");
        serial_hex64(end);
        serial_puts(" is not mapped and will not be used\n");
        return;
    }
}

/* Mark usable pages [start, end) free. A page listed twice counts once. */
static void pmm_add_free(uint64_t start, uint64_t end) {
    for (uint64_t page = addr_to_page(start); page < addr_to_page(end); page++) {
        if (page < MAX_PAGES && bitmap_test(page)) {
            bitmap_clear(page);
            pmm_stats.free_pages++;
            if (page / 8 >= pmm_top_byte) pmm_top_byte = page / 8 + 1;
        }
    }
}

void pmm_init(void *memory_map, uint64_t map_size, uint64_t descriptor_size) {
    serial_puts("[PMM] Initializing physical memory manager...\n");
    
    /* Initialize bitmap - mark all pages as used initially */
    pmm_memset(pmm_bitmap, 0xFF, BITMAP_SIZE);
    
    /* Initialize statistics */
    pmm_memset(&pmm_stats, 0, sizeof(pmm_stats));
    pmm_max_address = 0;
    pmm_top_byte = 0;
    pmm_high_count = 0;
    
    if (!memory_map || descriptor_size < sizeof(uefi_memory_descriptor_t)) {
        serial_puts("[PMM] ERROR: no usable UEFI memory map, no memory available\n");
        return;
    }
    
    /* Parse UEFI memory map */
    uint8_t *entry = (uint8_t *)memory_map;
    uint64_t entries = map_size / descriptor_size;
    uint64_t ignored_pages = 0;     /* RAM above MAX_PHYSICAL_MEMORY */
    uint64_t dropped_pages = 0;     /* RAM above 4 GB that cannot be mapped */
    
    serial_puts("[PMM] Memory map entries: ");
    serial_dec(entries);
    serial_puts("\n");
    
    for (uint64_t i = 0; i < entries; i++, entry += descriptor_size) {
        uefi_memory_descriptor_t *desc = (uefi_memory_descriptor_t *)entry;
        
        uint64_t start = desc->physical_start;
        uint64_t pages = desc->num_pages;
        
        if (pages == 0) continue;
        if (!IS_PAGE_ALIGNED(start) || pages > (~0ULL - start) / PAGE_SIZE) {
            serial_puts("[PMM] WARNING: invalid memory map entry at ");
            serial_hex64(start);
            serial_puts(" skipped\n");
            continue;
        }
        uint64_t end = start + (pages * PAGE_SIZE);
        
        /* RAM above the limit is left out of every count */
        int ram = pmm_type_is_ram(desc->type);
        if (ram && end > MAX_PHYSICAL_MEMORY) {
            uint64_t from = start > MAX_PHYSICAL_MEMORY ? start : MAX_PHYSICAL_MEMORY;
            ignored_pages += (end - from) / PAGE_SIZE;
            if (from == start) continue;
            end = from;
            pages = (end - start) / PAGE_SIZE;
        }
        
        /* RAM above 4 GB: record it for the identity map. What cannot be
         * mapped is not handed out either. */
        uint64_t free_end = end;
        if (ram && end > PMM_4GB) {
            uint64_t high = start > PMM_4GB ? start : PMM_4GB;
            int cacheable = desc->attribute == 0 || (desc->attribute & UEFI_MEMORY_WB);
            if (!cacheable || !pmm_high_add(high, end)) {
                dropped_pages += (end - high) / PAGE_SIZE;
                free_end = high;
            }
        }
        
        /* Track highest address */
        if (end > pmm_max_address) {
            pmm_max_address = end;
        }
        
        /* Update total pages count */
        pmm_stats.total_pages += pages;
        
        /* Check if this memory is usable */
        int usable = 0;
        const char *type_name = "Unknown";
        
        switch (desc->type) {
            case UEFI_LOADER_CODE:
            case UEFI_LOADER_DATA:
            case UEFI_BOOT_SERVICES_CODE:
            case UEFI_BOOT_SERVICES_DATA:
            case UEFI_CONVENTIONAL:
                /* These are usable after ExitBootServices */
                usable = 1;
                type_name = "Usable";
                break;
                
            case UEFI_ACPI_RECLAIM:
                type_name = "ACPI Reclaim";
                /* Usable after ACPI tables are processed */
                usable = 1;
                break;
                
            case UEFI_RUNTIME_SERVICES_CODE:
            case UEFI_RUNTIME_SERVICES_DATA:
                type_name = "Runtime Services";
                /* NEVER free - firmware needs this forever */
                pmm_stats.reserved_pages += pages;
                break;
                
            case UEFI_RESERVED:
            case UEFI_UNUSABLE:
            case UEFI_ACPI_NVS:
            case UEFI_MMIO:
            case UEFI_MMIO_PORT:
            case UEFI_PAL_CODE:
                type_name = "Reserved/MMIO";
                pmm_stats.reserved_pages += pages;
                break;
                
            default:
                pmm_stats.reserved_pages += pages;
                break;
        }
        
        /* Mark usable pages as free in bitmap */
        if (usable) {
            pmm_add_free(start, free_end);
            pmm_stats.reserved_pages += (end - free_end) / PAGE_SIZE;
        }
        
        /* Debug output for significant regions (> 4MB) */
        if (pages > 1024) {
            serial_puts("  ");
            serial_hex64(start);
            serial_puts(" - ");
            serial_hex64(end);
            serial_puts(" (");
            serial_dec(pages * PAGE_SIZE / 1024 / 1024);
            serial_puts(" MB) ");
            serial_puts(type_name);
            serial_puts("\n");
        }
    }
    
    if (ignored_pages) {
        serial_puts("[PMM] WARNING: ");
        serial_dec(ignored_pages * PAGE_SIZE / 1024 / 1024);
        serial_puts(" MB of RAM above the ");
        serial_dec(MAX_PHYSICAL_MEMORY / 1024 / 1024 / 1024);
        serial_puts(" GB limit ignored\n");
    }
    if (dropped_pages) {
        serial_puts("[PMM] WARNING: ");
        serial_dec(dropped_pages * PAGE_SIZE / 1024);
        serial_puts(" KB of RAM above 4 GB left out (not cacheable, or too many ranges)\n");
    }
    
    /* Reserve first 1 MB (legacy BIOS area, VGA, etc.) */
    pmm_reserve_region(0, 1024 * 1024);
    
    /* Reserve kernel binary region (0x100000 to _kernel_end)
     * Without this, pmm_alloc_page could hand out pages
     * that overlap kernel code/data — instant corruption. */
    uint64_t kernel_start = 0x100000;  /* Must match linker.ld */
    uint64_t kernel_end_addr = (uint64_t)_kernel_end;
    if (kernel_end_addr > kernel_start) {
        pmm_reserve_region(kernel_start, kernel_end_addr - kernel_start);
        serial_puts("[PMM] Reserved kernel region: 0x100000 - ");
        serial_hex64(kernel_end_addr);
        serial_puts("\n");
    }
    
    /* Physical alias of the per-process user window: never allocate here,
     * user address spaces map their own frames at these virtual addresses.
     * Reserving it this early also keeps the kernel heap and per-process
     * kernel stacks (both allocated from the PMM) out of the window. */
    if (kernel_end_addr > USER_WINDOW_BASE) {
        serial_puts("[PMM] WARNING: kernel image extends into the user window base\n");
    }
    addrspace_reserve_window();
    
    /* Calculate final stats */
    pmm_stats.total_memory = pmm_stats.total_pages * PAGE_SIZE;
    pmm_stats.free_memory = pmm_stats.free_pages * PAGE_SIZE;
    pmm_stats.used_pages = pmm_stats.total_pages - pmm_stats.free_pages - pmm_stats.reserved_pages;
    
    serial_puts("[PMM] Ready: ");
    serial_dec(pmm_stats.free_memory / 1024 / 1024);
    serial_puts(" MB free, ");
    serial_dec(pmm_stats.total_memory / 1024 / 1024);
    serial_puts(" MB total\n");
    
    /* Mark as initialized */
    pmm_hint_byte = 0;
    
    /* Memory reserve: see pmm_user_alloc_allowed() */
    {
        uint64_t usable = pmm_stats.free_pages;
        uint64_t r = usable / 50;                       /* 2% */
        if (r < PMM_RESERVE_MIN_PAGES) r = PMM_RESERVE_MIN_PAGES;
        if (r > PMM_RESERVE_MAX_PAGES) r = PMM_RESERVE_MAX_PAGES;
        if (r > usable / 4) r = usable / 4;
        pmm_reserve = r;
        pmm_pressure = pmm_pressure_next(PMM_PRESSURE_NORMAL, pmm_stats.free_pages, r);
        serial_puts("[PMM] Reserve: ");
        serial_dec(r * PAGE_SIZE / 1024 / 1024);
        serial_puts(" MB kept from user allocations (system processes may use half)\n");
    }
    pmm_initialized = 1;
}

uint64_t pmm_alloc_page(void) {
    uint64_t flags = pmm_spin_lock();
    
    /* Find the lowest free page, starting at the hint */
    for (uint64_t byte = pmm_hint_byte; byte < pmm_top_byte; byte++) {
        if (pmm_bitmap[byte] != 0xFF) {
            pmm_hint_byte = byte;
            for (int bit = 0; bit < 8; bit++) {
                uint64_t page = byte * 8 + bit;
                if (!bitmap_test(page)) {
                    bitmap_set(page);
                    pmm_stats.free_pages--;
                    pmm_stats.used_pages++;
                    pmm_pressure_update_locked();
                    uint64_t addr = page_to_addr(page);
                    pmm_spin_unlock(flags);
                    return addr;
                }
            }
        }
    }
    pmm_hint_byte = pmm_top_byte;
    
    pmm_spin_unlock(flags);
    serial_puts("[PMM] ERROR: Out of physical memory!\n");
    return 0;
}

/*
 * Take the lowest run of `count` free pages that ends at or below
 * `limit_page`. Returns its address, or 0 when there is none (not logged).
 */
static uint64_t pmm_take_run(uint64_t count, uint64_t limit_page) {
    uint64_t flags = pmm_spin_lock();
    
    /* Pages below the hint are all in use, so the search starts there */
    uint64_t stop = pmm_top_byte * 8;
    if (stop > limit_page) stop = limit_page;
    uint64_t consecutive = 0;
    
    for (uint64_t page = pmm_hint_byte * 8; page < stop; page++) {
        if ((page % 8) == 0 && pmm_bitmap[page / 8] == 0xFF) {
            consecutive = 0;
            page += 7;              /* eight used pages at once */
            continue;
        }
        if (bitmap_test(page)) {
            consecutive = 0;
            continue;
        }
        if (++consecutive < count) continue;
        
        uint64_t start_page = page + 1 - count;
        for (uint64_t p = 0; p < count; p++) {
            bitmap_set(start_page + p);
        }
        pmm_stats.free_pages -= count;
        pmm_stats.used_pages += count;
        pmm_pressure_update_locked();
        pmm_spin_unlock(flags);
        
        /* Not zeroed: the caller must clear the pages */
        return page_to_addr(start_page);
    }
    
    pmm_spin_unlock(flags);
    return 0;
}

uint64_t pmm_alloc_pages(size_t count) {
    if (count == 0) return 0;
    if (count == 1) return pmm_alloc_page();
    
    if (count > MAX_PAGES) {
        serial_puts("[PMM] ERROR: contiguous request larger than physical memory\n");
        return 0;
    }
    
    uint64_t addr = pmm_take_run(count, MAX_PAGES);
    if (addr == 0) {
        serial_puts("[PMM] ERROR: Cannot allocate ");
        serial_dec(count);
        serial_puts(" contiguous pages!\n");
    }
    return addr;
}

uint64_t pmm_alloc_pages_below(size_t count, uint64_t limit) {
    if (count == 0) return 0;
    
    uint64_t limit_page = addr_to_page(limit);
    if (limit_page > MAX_PAGES) limit_page = MAX_PAGES;
    
    uint64_t addr = count <= limit_page ? pmm_take_run(count, limit_page) : 0;
    if (addr == 0) {
        serial_puts("[PMM] ERROR: Cannot allocate ");
        serial_dec(count);
        serial_puts(" contiguous pages below ");
        serial_hex64(limit);
        serial_puts("!\n");
    }
    return addr;
}

void pmm_free_page(uint64_t page_addr) {
    if (page_addr == 0) return;
    if (page_addr & (PAGE_SIZE - 1)) {
        serial_puts("[PMM] WARNING: Freeing unaligned address!\n");
        return;
    }
    
    uint64_t page = addr_to_page(page_addr);
    
    /* Never let a hole or device memory into the allocator */
    if (page >= MAX_PAGES || !pmm_kernel_reachable(page_addr, PAGE_SIZE)) {
        serial_puts("[PMM] WARNING: Freeing invalid address!\n");
        return;
    }
    
    uint64_t flags = pmm_spin_lock();
    
    /* Check for double-free (security) */
    if (!bitmap_test(page)) {
        pmm_spin_unlock(flags);
        serial_puts("[PMM] WARNING: Double-free detected at ");
        serial_hex64(page_addr);
        serial_puts("!\n");
        return;
    }
    
    bitmap_clear(page);
    pmm_stats.free_pages++;
    pmm_stats.used_pages--;
    if (page / 8 < pmm_hint_byte) pmm_hint_byte = page / 8;
    if (page / 8 >= pmm_top_byte) pmm_top_byte = page / 8 + 1;
    pmm_pressure_update_locked();
    pmm_spin_unlock(flags);
}

void pmm_free_pages(uint64_t page_addr, size_t count) {
    for (size_t i = 0; i < count; i++) {
        pmm_free_page(page_addr + i * PAGE_SIZE);
    }
}

void pmm_reserve_region(uint64_t start, uint64_t size) {
    uint64_t start_page = addr_to_page(start);
    uint64_t pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    
    uint64_t flags = pmm_spin_lock();
    for (uint64_t p = 0; p < pages; p++) {
        uint64_t page = start_page + p;
        if (page < MAX_PAGES && !bitmap_test(page)) {
            bitmap_set(page);
            if (pmm_stats.free_pages > 0) {
                pmm_stats.free_pages--;
            }
            pmm_stats.reserved_pages++;
        }
    }
    pmm_pressure_update_locked();
    pmm_spin_unlock(flags);
}

void pmm_get_stats(pmm_stats_t *stats) {
    if (stats) {
        uint64_t flags = pmm_spin_lock();
        stats->total_pages = pmm_stats.total_pages;
        stats->used_pages = pmm_stats.used_pages;
        stats->free_pages = pmm_stats.free_pages;
        stats->reserved_pages = pmm_stats.reserved_pages;
        stats->total_memory = pmm_stats.total_memory;
        stats->free_memory = pmm_stats.free_pages * PAGE_SIZE;
        pmm_spin_unlock(flags);
    }
}

uint64_t pmm_reserve_pages(void) {
    return pmm_reserve;
}

uint32_t pmm_pressure_level(void) {
    uint64_t flags = pmm_spin_lock();
    uint32_t level = pmm_pressure;
    pmm_spin_unlock(flags);
    return level;
}

uint64_t pmm_pressure_seq(void) {
    uint64_t flags = pmm_spin_lock();
    uint64_t seq = pmm_pressure_seq_no;
    pmm_spin_unlock(flags);
    return seq;
}

int pmm_pressure_take_change(void) {
    if (!pmm_pressure_dirty) return 0;
    uint64_t flags = pmm_spin_lock();
    int changed = pmm_pressure_dirty;
    pmm_pressure_dirty = 0;
    pmm_spin_unlock(flags);
    return changed;
}

uint64_t pmm_user_floor_pages(uint32_t user_class) {
    switch (user_class) {
    case PMM_USER_SYSTEM: return pmm_reserve / 2;
    case PMM_USER_NORMAL: return pmm_reserve;
    default:              return pmm_reserve + pmm_reserve / 2;   /* background, or unknown */
    }
}

int pmm_user_alloc_allowed(uint64_t pages, uint32_t user_class) {
    uint64_t floor = pmm_user_floor_pages(user_class);
    uint64_t flags = pmm_spin_lock();
    uint64_t free_pages = pmm_stats.free_pages;
    pmm_spin_unlock(flags);
    return free_pages >= pages && free_pages - pages >= floor;
}

int pmm_is_valid_address(uint64_t addr) {
    if (addr >= pmm_max_address) return 0;
    uint64_t page = addr_to_page(addr);
    if (page >= MAX_PAGES) return 0;
    return 1;
}

int pmm_is_initialized(void) {
    return pmm_initialized;
}

void pmm_debug_print(void) {
    serial_puts("\n=== PMM Status ===\n");
    serial_puts("Total Memory:    ");
    serial_dec(pmm_stats.total_memory / 1024 / 1024);
    serial_puts(" MB\n");
    serial_puts("Free Memory:     ");
    serial_dec(pmm_stats.free_pages * PAGE_SIZE / 1024 / 1024);
    serial_puts(" MB (");
    serial_dec(pmm_stats.free_pages);
    serial_puts(" pages)\n");
    serial_puts("Used Memory:     ");
    serial_dec(pmm_stats.used_pages * PAGE_SIZE / 1024 / 1024);
    serial_puts(" MB (");
    serial_dec(pmm_stats.used_pages);
    serial_puts(" pages)\n");
    serial_puts("Reserved:        ");
    serial_dec(pmm_stats.reserved_pages * PAGE_SIZE / 1024 / 1024);
    serial_puts(" MB (");
    serial_dec(pmm_stats.reserved_pages);
    serial_puts(" pages)\n");
    serial_puts("==================\n\n");
}

/* Convenience getters for system info */
uint64_t pmm_get_total_memory(void) {
    return pmm_stats.total_memory;
}

uint64_t pmm_get_free_memory(void) {
    return pmm_stats.free_pages * PAGE_SIZE;
}

