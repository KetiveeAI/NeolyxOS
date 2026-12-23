/*
 * NeolyxOS Physical Memory Manager
 * 
 * Manages physical page frames using a bitmap allocator.
 * This is the foundation - everything else depends on this.
 * 
 * Design:
 *   - 4KB page granularity
 *   - Bitmap tracks free/used pages
 *   - UEFI memory map parsing
 *   - Thread-safe (when we add SMP)
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_PMM_H
#define NEOLYX_PMM_H

#include <stdint.h>
#include <stddef.h>

/* ============ Constants ============ */

#define PAGE_SIZE           4096
#define PAGE_SHIFT          12
#define PAGES_PER_BYTE      8

/* Page alignment helpers - use these everywhere */
#define ALIGN_DOWN(addr)    ((addr) & ~(PAGE_SIZE - 1))
#define ALIGN_UP(addr)      (((addr) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define IS_PAGE_ALIGNED(addr) (((addr) & (PAGE_SIZE - 1)) == 0)

/* Maximum supported physical memory (64 GB; D7, docs/kernel/proposals/
 * beta-memory-layout.md). RAM above it is ignored and logged once. The kernel
 * identity map (paging_init) uses the ranges recorded by pmm_init, which stop
 * at the same limit, so the PMM never hands out a page the kernel cannot
 * touch. The limit must stay below AS_SHARED_BASE (mm/addrspace.h). */
#define MAX_PHYSICAL_MEMORY (64ULL * 1024 * 1024 * 1024)
#define MAX_PAGES           (MAX_PHYSICAL_MEMORY / PAGE_SIZE)
#define BITMAP_SIZE         (MAX_PAGES / 8)

/* Always identity-mapped, and the reach of a device with 32-bit DMA */
#define PMM_4GB             (4ULL * 1024 * 1024 * 1024)

/* Separate RAM ranges above 4 GB that are tracked. Adjacent descriptors are
 * merged first; firmware normally reports one to three. A range that does not
 * fit is neither mapped nor handed out (logged). */
#define PMM_HIGH_RANGES_MAX 64

/* ============ Page Index Conversion ============ */

/* Convert physical address to page index */
static inline uint64_t pmm_addr_to_page(uint64_t addr) {
    return addr >> PAGE_SHIFT;
}

/* Convert page index to physical address */
static inline uint64_t pmm_page_to_addr(uint64_t page) {
    return page << PAGE_SHIFT;
}

/*
 * ============ UEFI Memory Reclaim Rules ============
 * 
 * Reclaimable after ExitBootServices:
 *   - UEFI_LOADER_CODE
 *   - UEFI_LOADER_DATA
 *   - UEFI_BOOT_SERVICES_CODE
 *   - UEFI_BOOT_SERVICES_DATA
 *   - UEFI_CONVENTIONAL
 *   - UEFI_ACPI_RECLAIM (after ACPI tables are copied)
 *
 * NEVER reclaim (firmware needs forever):
 *   - UEFI_RUNTIME_SERVICES_CODE
 *   - UEFI_RUNTIME_SERVICES_DATA
 *   - UEFI_ACPI_NVS
 *   - UEFI_MMIO
 *   - UEFI_MMIO_PORT
 */

/* ============ UEFI Memory Types ============ */

typedef enum {
    UEFI_RESERVED = 0,
    UEFI_LOADER_CODE = 1,
    UEFI_LOADER_DATA = 2,
    UEFI_BOOT_SERVICES_CODE = 3,
    UEFI_BOOT_SERVICES_DATA = 4,
    UEFI_RUNTIME_SERVICES_CODE = 5,
    UEFI_RUNTIME_SERVICES_DATA = 6,
    UEFI_CONVENTIONAL = 7,
    UEFI_UNUSABLE = 8,
    UEFI_ACPI_RECLAIM = 9,
    UEFI_ACPI_NVS = 10,
    UEFI_MMIO = 11,
    UEFI_MMIO_PORT = 12,
    UEFI_PAL_CODE = 13,
    UEFI_PERSISTENT = 14,
} uefi_memory_type_t;

/* UEFI Memory Descriptor 
 * Note: UEFI uses EFI_MEMORY_DESCRIPTOR which has padding.
 * The Type is UINT32 but is padded to 8-byte alignment.
 * Total size is typically 48 bytes but the exact size is passed
 * in memory_map_desc_size from the bootloader.
 * 
 * We iterate using desc_size from bootloader, not sizeof(this struct).
 */
typedef struct {
    uint32_t type;
    uint32_t padding;           /* UEFI pads Type to 8 bytes */
    uint64_t physical_start;
    uint64_t virtual_start;
    uint64_t num_pages;
    uint64_t attribute;
} __attribute__((packed)) uefi_memory_descriptor_t;

/* UEFI descriptor attribute: the range may be mapped write-back */
#define UEFI_MEMORY_WB      0x8ULL

/* A physical address range [base, end), both page aligned */
typedef struct {
    uint64_t base;
    uint64_t end;
} pmm_range_t;

/* ============ PMM Statistics ============ */

typedef struct {
    uint64_t total_pages;       /* Total pages in system */
    uint64_t used_pages;        /* Currently allocated */
    uint64_t free_pages;        /* Available for allocation */
    uint64_t reserved_pages;    /* Reserved (MMIO, runtime services) */
    uint64_t total_memory;      /* Total RAM in bytes */
    uint64_t free_memory;       /* Free RAM in bytes */
} pmm_stats_t;

/* ============ PMM API ============ */

/**
 * Initialize the physical memory manager.
 * 
 * @param memory_map      Pointer to UEFI memory map
 * @param map_size        Size of memory map in bytes
 * @param descriptor_size Size of each descriptor
 * 
 * Call this once during kernel initialization.
 * After calling, UEFI boot services memory is reclaimable.
 */
void pmm_init(void *memory_map, uint64_t map_size, uint64_t descriptor_size);

/**
 * Allocate a single physical page.
 * 
 * @return Physical address of allocated page, or 0 on failure.
 * 
 * The page is NOT zeroed: it may hold a previous owner's data. Callers that
 * hand memory to userspace must clear it first (addrspace and shm do).
 */
uint64_t pmm_alloc_page(void);

/**
 * Allocate contiguous physical pages.
 * 
 * @param count Number of pages to allocate.
 * @return Physical address of first page, or 0 on failure.
 * 
 * The pages are NOT zeroed (see pmm_alloc_page).
 */
uint64_t pmm_alloc_pages(size_t count);

/**
 * Allocate contiguous physical pages that lie entirely below an address.
 *
 * For DMA buffers of devices that cannot reach every address, such as an
 * AHCI controller without 64-bit support (limit PMM_4GB).
 *
 * @param count Number of pages to allocate.
 * @param limit Physical address the last byte must stay below. It is rounded
 *              down to a page and capped at MAX_PHYSICAL_MEMORY.
 * @return Physical address of first page, or 0 on failure (logged). It never
 *         falls back to memory at or above the limit.
 *
 * Ordinary allocations take the lowest pages first, so low memory can run
 * out while high memory is free: allocate at driver start, not per transfer.
 * Free with pmm_free_pages(). The pages are NOT zeroed (see pmm_alloc_page).
 */
uint64_t pmm_alloc_pages_below(size_t count, uint64_t limit);

/**
 * Free a previously allocated page.
 * 
 * @param page Physical address of page to free.
 * 
 * Double-free is detected and logged (security).
 */
void pmm_free_page(uint64_t page);

/**
 * Free contiguous pages.
 * 
 * @param page  Physical address of first page.
 * @param count Number of pages to free.
 */
void pmm_free_pages(uint64_t page, size_t count);

/**
 * Get PMM statistics.
 * 
 * @param stats Pointer to stats structure to fill.
 */
void pmm_get_stats(pmm_stats_t *stats);

/**
 * Size of the memory reserve in pages (set by pmm_init).
 *
 * Ordinary user allocations may not take the last pmm_reserve_pages()
 * free pages; system-class processes may use the upper half of them; the
 * lower half is for the kernel.
 */
uint64_t pmm_reserve_pages(void);

/* User allocation classes for pmm_user_alloc_allowed() (K0b, K2 part 2).
 * Free memory may not fall below this floor (R = the reserve): */
#define PMM_USER_NORMAL         0   /* foreground apps: R */
#define PMM_USER_SYSTEM         1   /* PROC_FLAG_SYSTEM (the desktop): R/2 */
#define PMM_USER_BACKGROUND     2   /* background apps: 1.5R (the CRITICAL line) */

/**
 * Whether a user allocation of `pages` may proceed without taking free
 * memory below the floor of `user_class` (PMM_USER_*; unknown values get
 * the strictest, background, floor).
 * Returns 1 if allowed, 0 if it must be refused (-ENOMEM to the caller).
 * Advisory: it does not hold the pages; the caller allocates afterwards.
 */
int pmm_user_alloc_allowed(uint64_t pages, uint32_t user_class);

/** Floor in pages for a PMM_USER_* class (see pmm_user_alloc_allowed). */
uint64_t pmm_user_floor_pages(uint32_t user_class);

/* ============ Memory pressure (K1) ============ */
/* Values match NX_MEM_* in core/nx_mem.h (the user ABI). */
#define PMM_PRESSURE_NORMAL     0
#define PMM_PRESSURE_WARN       1   /* free <= 3 x reserve; leaves above 4 x */
#define PMM_PRESSURE_CRITICAL   2   /* free <= 1.5 x reserve; leaves above 2 x */

/**
 * Next pressure level for `free_pages` given the current level and the
 * reserve (pure; host-tested). Hysteresis keeps the level from flapping
 * when free memory hovers at a threshold. reserve 0 means NORMAL.
 */
uint32_t pmm_pressure_next(uint32_t cur, uint64_t free_pages, uint64_t reserve);

/** Current pressure level (PMM_PRESSURE_*). */
uint32_t pmm_pressure_level(void);

/** Number of level changes since boot (handles compare against it). */
uint64_t pmm_pressure_seq(void);

/**
 * 1 once after each level change, then 0: the timer tick uses it to log
 * and wake obj.wait waiters outside the PMM lock.
 */
int pmm_pressure_take_change(void);

/**
 * Mark a region as reserved (cannot be allocated).
 * 
 * @param start Physical address (page-aligned).
 * @param size  Size in bytes (rounded up to pages).
 * 
 * Used for MMIO regions, kernel, framebuffer, etc.
 */
void pmm_reserve_region(uint64_t start, uint64_t size);

/**
 * Whether the kernel can use [addr, addr + size) through the identity map:
 * below 4 GB, or inside one RAM range above 4 GB that paging_init() maps.
 * Every page the PMM hands out qualifies. Device memory above 4 GB does not
 * (see paging_mmio_is_mapped).
 * @return 1 if reachable, 0 otherwise (also for size 0 or a wrapping range).
 */
int pmm_kernel_reachable(uint64_t addr, uint64_t size);

/**
 * RAM ranges above 4 GB from the UEFI memory map, sorted and disjoint, for
 * paging_init(). They include RAM that is never handed out (ACPI NVS,
 * runtime services) but no holes and no device memory.
 * @return 1 and the range in *out, or 0 when index is past the last one.
 */
int pmm_high_ram_range(int index, pmm_range_t *out);

/**
 * Give up [from, end of its range): paging_init() calls this when it cannot
 * map RAM above 4 GB, so that those pages are never handed out.
 */
void pmm_drop_high_ram(uint64_t from);

/**
 * Check if a physical address is within allocatable memory.
 * 
 * @param addr Physical address to check.
 * @return 1 if valid, 0 otherwise.
 */
int pmm_is_valid_address(uint64_t addr);

/**
 * Check if PMM is initialized.
 * 
 * @return 1 if initialized, 0 otherwise.
 * 
 * Use this to catch bugs early - avoid allocs before pmm_init().
 */
int pmm_is_initialized(void);

/* ============ Debug ============ */

/**
 * Print PMM status to serial console.
 */
void pmm_debug_print(void);

/*
 * TODO: SMP Support
 * When SMP is enabled, protect bitmap with spinlock:
 *   void pmm_lock(void);
 *   void pmm_unlock(void);
 */

#endif /* NEOLYX_PMM_H */
