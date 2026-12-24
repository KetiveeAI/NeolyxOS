/*
 * NeolyxOS x86_64 Paging Implementation
 * 
 * Implements 4-level paging with PAGE_USER support for userspace programs.
 * Creates fresh page tables using PMM, independent of UEFI's tables.
 * 
 * Memory Layout:
 *   0x000000 - 0x100000 : Identity mapped, kernel only (1MB)
 *   0x100000 - 0x200000 : Reserved, kernel only
 *   0x200000 - 0x400000 : Kernel heap/data, kernel only
 *   0x400000 - 0x500000 : User code (ELF at 0x400000), PAGE_USER
 *   0x500000 - 0x580000 : User stack, PAGE_USER
 *   0x580000 - 0x800000 : Extended kernel space
 *   Framebuffer         : Identity mapped, kernel only (fb.flip, fb.flip_rects)
 *   4 GB - 64 GB        : RAM from the UEFI memory map identity mapped, kernel
 *                         only; holes and device memory are not mapped (D7,
 *                         docs/kernel/proposals/beta-memory-layout.md)
 * 
 * Copyright (c) 2025 KetiveeAI.
 */

#include <stdint.h>
#include <stddef.h>
#include "mm/pmm.h"
#include "arch/x86_64/page_entry.h"

/* ============ Page Table Entry Flags ============ */

#define PAGE_PRESENT     (1ULL << 0)   /* Page is present in memory */
#define PAGE_WRITE       (1ULL << 1)   /* Page is writable */
#define PAGE_USER        (1ULL << 2)   /* User-mode access allowed */
#define PAGE_WRITETHROUGH (1ULL << 3)  /* Write-through caching */
#define PAGE_NOCACHE     (1ULL << 4)   /* Disable caching */
#define PAGE_ACCESSED    (1ULL << 5)   /* Page was accessed */
#define PAGE_DIRTY       (1ULL << 6)   /* Page was written to */
#define PAGE_LARGE       (1ULL << 7)   /* 2MB/1GB page (PS bit) */
#define PAGE_GLOBAL      (1ULL << 8)   /* Global page (not flushed on CR3 change) */
#define PAGE_NX          (1ULL << 63)  /* No execute (if EFER.NXE) */

#define PAGE_SIZE_4K     0x1000
#define PAGE_MASK        NX_PTE_ADDR_MASK        /* Physical address in an entry: not bit 63 (NX) */
#define INDEX_MASK       0x1FF                   /* 9-bit index */

/* ============ Page Table Types ============ */

typedef uint64_t pml4e_t;  /* PML4 Entry */
typedef uint64_t pdpte_t;  /* PDPT Entry */
typedef uint64_t pde_t;    /* PD Entry */
typedef uint64_t pte_t;    /* PT Entry */

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);
extern void serial_putc(char c);

/* ============ Global State ============ */

static uint64_t g_pml4_phys = 0;   /* Physical address of our PML4 */
static uint64_t g_old_cr3 = 0;     /* Saved UEFI CR3 for fallback */
static int g_paging_active = 0;    /* Flag: are our page tables active? */
static uint64_t g_table_pages = 0; /* Page tables allocated so far (for the boot log) */

/* ============ Helper Functions ============ */

/* Zero a page (4KB) */
static void zero_page(uint64_t phys_addr) {
    uint64_t *ptr = (uint64_t *)phys_addr;
    for (int i = 0; i < 512; i++) {
        ptr[i] = 0;
    }
}

/* Print hex (for debugging) */
static void serial_hex64(uint64_t val) {
    char hex[17];
    for (int i = 15; i >= 0; i--) {
        int d = (val >> (i * 4)) & 0xF;
        hex[15 - i] = d < 10 ? '0' + d : 'A' + d - 10;
    }
    hex[16] = '\0';
    serial_puts(hex);
}

/* Extract indices from virtual address */
static inline uint64_t pml4_index(uint64_t virt) { return (virt >> 39) & INDEX_MASK; }
static inline uint64_t pdpt_index(uint64_t virt) { return (virt >> 30) & INDEX_MASK; }
static inline uint64_t pd_index(uint64_t virt)   { return (virt >> 21) & INDEX_MASK; }
static inline uint64_t pt_index(uint64_t virt)   { return (virt >> 12) & INDEX_MASK; }

/* ============ Page Table Management ============ */

/*
 * Allocate and zero a page for use as a page table.
 * Returns physical address.
 */
static uint64_t alloc_page_table(void) {
    uint64_t phys = pmm_alloc_page();
    if (phys == 0) {
        serial_puts("[PAGING] ERROR: Out of memory for page table!\n");
        return 0;
    }
    zero_page(phys);
    g_table_pages++;
    return phys;
}

/*
 * Get or create PDPT entry from PML4.
 * Returns physical address of PDPT.
 */
static uint64_t get_or_create_pdpt(uint64_t pml4_phys, uint64_t idx, uint64_t flags) {
    pml4e_t *pml4 = (pml4e_t *)pml4_phys;
    
    if (!(pml4[idx] & PAGE_PRESENT)) {
        uint64_t pdpt_phys = alloc_page_table();
        if (pdpt_phys == 0) return 0;
        pml4[idx] = pdpt_phys | PAGE_PRESENT | PAGE_WRITE | flags;
    }
    
    /* Add flags if not present (like PAGE_USER) */
    if (flags & PAGE_USER) {
        pml4[idx] |= PAGE_USER;
    }
    
    return pml4[idx] & PAGE_MASK;
}

/*
 * Get or create PD entry from PDPT.
 * Returns physical address of PD.
 * 
 * IMPORTANT: If PDPT entry is a 1GB huge page (PAGE_LARGE), we cannot
 * walk further and need to return an error.
 */
static uint64_t get_or_create_pd(uint64_t pdpt_phys, uint64_t idx, uint64_t flags) {
    pdpte_t *pdpt = (pdpte_t *)pdpt_phys;
    
    /* Check if this is a 1GB huge page */
    if ((pdpt[idx] & PAGE_PRESENT) && (pdpt[idx] & PAGE_LARGE)) {
        serial_puts("[PAGING] WARNING: Cannot split 1GB page at 0x");
        serial_hex64(pdpt[idx] & PAGE_MASK);
        serial_puts("\n");
        return 0;
    }
    
    if (!(pdpt[idx] & PAGE_PRESENT)) {
        uint64_t pd_phys = alloc_page_table();
        if (pd_phys == 0) return 0;
        pdpt[idx] = pd_phys | PAGE_PRESENT | PAGE_WRITE | flags;
    }
    
    if (flags & PAGE_USER) {
        pdpt[idx] |= PAGE_USER;
    }
    
    return pdpt[idx] & PAGE_MASK;
}

/*
 * Split a 2MB huge page into 512x 4KB pages.
 * This allows adding PAGE_USER to specific 4KB regions.
 * 
 * @param pd_entry Pointer to the PD entry containing the 2MB page
 * @return 0 on success, -1 on failure
 */
static int split_2mb_page(pde_t *pd_entry) {
    uint64_t large = *pd_entry;
    uint64_t huge_phys = large & NX_PTE_ADDR_2M;  /* 2MB aligned base */
    
    serial_puts("[PAGING] Splitting 2MB page at 0x");
    serial_hex64(huge_phys);
    serial_puts(" into 512x 4KB pages\n");
    
    /* Allocate new Page Table */
    uint64_t pt_phys = alloc_page_table();
    if (pt_phys == 0) {
        serial_puts("[PAGING] ERROR: Cannot allocate PT for splitting!\n");
        return -1;
    }
    
    /* DEBUG: Check if PT allocation is in user region */
    if (pt_phys >= 0x1000000 && pt_phys < 0x1200000) {
        serial_puts("[PAGING] WARNING: PT allocated at 0x");
        serial_hex64(pt_phys);
        serial_puts(" - INSIDE ELF REGION!\n");
    }
    
    /* Fill PT with 512x 4KB mappings covering the original 2MB region */
    pte_t *pt = (pte_t *)pt_phys;
    for (int i = 0; i < 512; i++) {
        /* Same address and same rights as the 2MB page, NX included */
        pt[i] = nx_pte_split(large, (unsigned)i);
    }
    
    /* Replace PD entry with pointer to new PT. It allows writing and running;
     * the 4KB entries decide. */
    *pd_entry = pt_phys | PAGE_PRESENT | PAGE_WRITE | (large & PAGE_USER);
    
    /* The CPU may still hold the 2MB translation: drop it, so that no later
     * change of a 4KB entry meets it */
    if (g_paging_active) {
        uint64_t cr3;
        __asm__ volatile("mov %%cr3, %0; mov %0, %%cr3" : "=r"(cr3) : : "memory");
    }
    
    return 0;
}

/*
 * Get or create PT entry from PD.
 * Returns physical address of PT.
 * 
 * IMPORTANT: If PD entry is a 2MB huge page (PAGE_LARGE), we split it
 * into 4KB pages first to enable fine-grained PAGE_USER control.
 */
static uint64_t get_or_create_pt(uint64_t pd_phys, uint64_t idx, uint64_t flags) {
    pde_t *pd = (pde_t *)pd_phys;
    
    /* Check if this is a 2MB huge page */
    if ((pd[idx] & PAGE_PRESENT) && (pd[idx] & PAGE_LARGE)) {
        /* Split the 2MB page into 512x 4KB pages */
        if (split_2mb_page(&pd[idx]) != 0) {
            serial_puts("[PAGING] ERROR: Failed to split 2MB page!\n");
            return 0;
        }
        /* Now pd[idx] points to a PT, fall through to normal handling */
    }
    
    if (!(pd[idx] & PAGE_PRESENT)) {
        uint64_t pt_phys = alloc_page_table();
        if (pt_phys == 0) return 0;
        pd[idx] = pt_phys | PAGE_PRESENT | PAGE_WRITE | flags;
    }
    
    if (flags & PAGE_USER) {
        pd[idx] |= PAGE_USER;
    }
    
    return pd[idx] & PAGE_MASK;
}

/* ============ Public API ============ */

/*
 * Map a single 4KB page.
 * 
 * @param virt   Virtual address (will be page-aligned)
 * @param phys   Physical address (will be page-aligned)
 * @param flags  Page flags (PAGE_PRESENT, PAGE_WRITE, PAGE_USER, etc.)
 * @return 0 on success, -1 on failure
 */
int paging_map_page(uint64_t virt, uint64_t phys, uint64_t flags) {
    if (g_pml4_phys == 0) {
        serial_puts("[PAGING] ERROR: Page tables not initialized!\n");
        return -1;
    }
    
    /* Get indices */
    uint64_t i4 = pml4_index(virt);
    uint64_t i3 = pdpt_index(virt);
    uint64_t i2 = pd_index(virt);
    uint64_t i1 = pt_index(virt);
    
    /* Walk/create page table hierarchy */
    uint64_t user_flag = (flags & PAGE_USER) ? PAGE_USER : 0;
    
    uint64_t pdpt_phys = get_or_create_pdpt(g_pml4_phys, i4, user_flag);
    if (pdpt_phys == 0) return -1;
    
    uint64_t pd_phys = get_or_create_pd(pdpt_phys, i3, user_flag);
    if (pd_phys == 0) return -1;
    
    uint64_t pt_phys = get_or_create_pt(pd_phys, i2, user_flag);
    if (pt_phys == 0) return -1;
    
    /* Set the final page table entry */
    pte_t *pt = (pte_t *)pt_phys;
    pt[i1] = (phys & PAGE_MASK) | flags | PAGE_PRESENT;
    
    /* DEBUG: Log first heap page mapping */
    if (virt == 0x114E000) {
        serial_puts("[DEBUG] Heap first page: PTE=0x");
        serial_hex64(pt[i1]);
        serial_puts(" flags=0x");
        serial_hex64(flags);
        serial_puts("\n");
        serial_puts("\n");
    }
    
    /* Invalidate TLB for this page if paging is active */
    if (g_paging_active) {
        __asm__ volatile("invlpg (%0)" : : "r"(virt) : "memory");
    }
    
    return 0;
}

/*
 * Map a contiguous range of physical memory.
 * 
 * @param virt_start  Starting virtual address
 * @param phys_start  Starting physical address
 * @param size        Size in bytes (will be page-aligned up)
 * @param flags       Page flags
 * @return 0 on success, -1 on failure
 */
int paging_map_range(uint64_t virt_start, uint64_t phys_start, uint64_t size, uint64_t flags) {
    uint64_t pages = (size + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K;
    
    for (uint64_t i = 0; i < pages; i++) {
        uint64_t virt = virt_start + i * PAGE_SIZE_4K;
        uint64_t phys = phys_start + i * PAGE_SIZE_4K;
        
        if (paging_map_page(virt, phys, flags) != 0) {
            serial_puts("[PAGING] ERROR: Failed to map page at 0x");
            serial_hex64(virt);
            serial_puts("\n");
            return -1;
        }
    }
    
    return 0;
}

/*
 * Map a range with user access (convenience function).
 */
int paging_map_user_range(uint64_t virt_start, uint64_t phys_start, uint64_t size) {
    return paging_map_range(virt_start, phys_start, size, 
                            PAGE_PRESENT | PAGE_WRITE | PAGE_USER);
}

/*
 * Map a range for kernel only (convenience function).
 */
int paging_map_kernel_range(uint64_t virt_start, uint64_t phys_start, uint64_t size) {
    return paging_map_range(virt_start, phys_start, size,
                            PAGE_PRESENT | PAGE_WRITE);
}

/*
 * Load our page tables into CR3.
 */
void paging_activate(void) {
    if (g_pml4_phys == 0) {
        serial_puts("[PAGING] ERROR: Cannot activate - no page tables!\n");
        return;
    }
    
    /* Save current CR3 for fallback */
    __asm__ volatile("mov %%cr3, %0" : "=r"(g_old_cr3));
    
    serial_puts("[PAGING] Switching CR3: 0x");
    serial_hex64(g_old_cr3);
    serial_puts(" -> 0x");
    serial_hex64(g_pml4_phys);
    serial_puts("\n");
    
    /* Load new CR3 */
    __asm__ volatile("mov %0, %%cr3" : : "r"(g_pml4_phys) : "memory");
    
    g_paging_active = 1;
    serial_puts("[PAGING] New page tables active!\n");
}

/*
 * Restore UEFI page tables (fallback/recovery).
 */
void paging_restore_uefi(void) {
    if (g_old_cr3 != 0) {
        serial_puts("[PAGING] Restoring UEFI CR3: 0x");
        serial_hex64(g_old_cr3);
        serial_puts("\n");
        
        __asm__ volatile("mov %0, %%cr3" : : "r"(g_old_cr3) : "memory");
        g_paging_active = 0;
    }
}

/*
 * Add PAGE_USER flag to an existing page table entry.
 * Walks the cloned page table hierarchy and adds PAGE_USER at each level.
 * If a 2MB huge page is encountered, it is split into 4KB pages first.
 */
static int paging_add_user_flag_page(uint64_t virt) {
    uint64_t i4 = pml4_index(virt);
    uint64_t i3 = pdpt_index(virt);
    uint64_t i2 = pd_index(virt);
    uint64_t i1 = pt_index(virt);
    
    pml4e_t *pml4 = (pml4e_t *)g_pml4_phys;
    if (!(pml4[i4] & PAGE_PRESENT)) return -1;
    pml4[i4] |= PAGE_USER;
    
    pdpte_t *pdpt = (pdpte_t *)(pml4[i4] & PAGE_MASK);
    if (!(pdpt[i3] & PAGE_PRESENT)) return -1;
    pdpt[i3] |= PAGE_USER;
    
    /* Check for 1GB huge page - not supported yet */
    if (pdpt[i3] & PAGE_LARGE) {
        serial_puts("[PAGING] WARNING: 1GB page at ");
        serial_hex64(virt);
        serial_puts(" - cannot add PAGE_USER\n");
        return -1;
    }
    
    pde_t *pd = (pde_t *)(pdpt[i3] & PAGE_MASK);
    if (!(pd[i2] & PAGE_PRESENT)) return -1;
    
    /* Check for 2MB huge page - must split first! */
    if (pd[i2] & PAGE_LARGE) {
        if (split_2mb_page(&pd[i2]) != 0) {
            serial_puts("[PAGING] ERROR: Cannot split 2MB page at ");
            serial_hex64(virt);
            serial_puts("\n");
            return -1;
        }
    }
    
    /* Add PAGE_USER to PD entry */
    pd[i2] |= PAGE_USER;
    
    /* Now walk to PT and add PAGE_USER to the specific 4KB entry */
    pte_t *pt = (pte_t *)(pd[i2] & PAGE_MASK);
    if (pt[i1] & PAGE_PRESENT) {
        pt[i1] |= PAGE_USER;
    }
    
    return 0;
}

/*
 * Add PAGE_USER flag to a range of addresses.
 * 
 * Instead of trying to modify UEFI's 2MB page tables (which are read-only
 * or in protected memory), we create completely fresh 4KB mappings with
 * PAGE_USER flag for the specified region.
 * 
 * This replaces any existing mapping (including UEFI 2MB pages) with our
 * own 4KB pages that have proper permissions.
 */
int paging_add_user_flag(uint64_t virt_start, uint64_t size) {
    serial_puts("[PAGING] Creating fresh 4KB USER mappings for 0x");
    serial_hex64(virt_start);
    serial_puts(" - 0x");
    serial_hex64(virt_start + size);
    serial_puts("\n");
    
    /* Create fresh 4KB mappings (identity mapped) with PAGE_USER */
    for (uint64_t va = virt_start; va < virt_start + size; va += PAGE_SIZE_4K) {
        /* Identity map: virtual = physical (for ELF loaded at 0x400000) */
        if (paging_map_page(va, va, PAGE_PRESENT | PAGE_WRITE | PAGE_USER) != 0) {
            serial_puts("[PAGING] ERROR: Failed to map user page at 0x");
            serial_hex64(va);
            serial_puts("\n");
            return -1;
        }
    }
    
    /* DEBUG: Dump page table hierarchy for heap first address */
    {
        uint64_t va = virt_start;
        uint64_t i4 = pml4_index(va);
        uint64_t i3 = pdpt_index(va);
        uint64_t i2 = pd_index(va);
        uint64_t i1 = pt_index(va);
        
        pml4e_t *pml4 = (pml4e_t*)g_pml4_phys;
        serial_puts("[PT_DUMP] 0x");
        serial_hex64(va);
        serial_puts(" PML4=0x");
        serial_hex64(pml4[i4]);
        
        if (pml4[i4] & PAGE_PRESENT) {
            pdpte_t *pdpt = (pdpte_t*)(pml4[i4] & PAGE_MASK);
            serial_puts(" PDPT=0x");
            serial_hex64(pdpt[i3]);
            
            if ((pdpt[i3] & PAGE_PRESENT) && !(pdpt[i3] & PAGE_LARGE)) {
                pde_t *pd = (pde_t*)(pdpt[i3] & PAGE_MASK);
                serial_puts(" PD=0x");
                serial_hex64(pd[i2]);
                
                if ((pd[i2] & PAGE_PRESENT) && !(pd[i2] & PAGE_LARGE)) {
                    pte_t *pt = (pte_t*)(pd[i2] & PAGE_MASK);
                    serial_puts(" PT=0x");
                    serial_hex64(pt[i1]);
                }
            }
        }
        serial_puts("\n");
    }
    
    serial_puts("[PAGING] User mappings created successfully\n");
    return 0;
}

/*
 * Map a single 2MB huge page (for kernel identity mapping).
 * 
 * Creates PML4 → PDPT → PD hierarchy if needed.
 * Sets PAGE_LARGE bit in PD entry (no PT level for 2MB pages).
 * 
 * @param virt  Virtual address (must be 2MB aligned)
 * @param phys  Physical address (must be 2MB aligned)
 * @param flags Page flags (PAGE_PRESENT, PAGE_WRITE, etc.)
 * @return 0 on success, -1 on failure
 */
int paging_map_2mb_page(uint64_t virt, uint64_t phys, uint64_t flags) {
    if (g_pml4_phys == 0) return -1;
    
    uint64_t i4 = pml4_index(virt);
    uint64_t i3 = pdpt_index(virt);
    uint64_t i2 = pd_index(virt);
    
    /* Get or create PDPT */
    uint64_t pdpt_phys = get_or_create_pdpt(g_pml4_phys, i4, 0);
    if (pdpt_phys == 0) return -1;
    
    /* Get or create PD */
    uint64_t pd_phys = get_or_create_pd(pdpt_phys, i3, 0);
    if (pd_phys == 0) return -1;
    
    /* Set PD entry as 2MB huge page (PAGE_LARGE). Never replace a page
     * table: its 4 KB mappings (and the table itself) would be lost. */
    pde_t *pd = (pde_t *)pd_phys;
    if ((pd[i2] & PAGE_PRESENT) && !(pd[i2] & PAGE_LARGE)) {
        serial_puts("[PAGING] ERROR: 2MB mapping at 0x");
        serial_hex64(virt);
        serial_puts(" would replace a page table\n");
        return -1;
    }
    pd[i2] = (phys & 0xFFFFFFFFFFE00000ULL) | flags | PAGE_PRESENT | PAGE_LARGE;
    
    return 0;
}

/* ============ Device MMIO above 4 GB ============ */

/*
 * The kernel identity map covers 0-4 GB and, above that, RAM only (see
 * ram_map_above_4gb). Device registers that firmware
 * placed above 4 GB (64-bit PCI BARs, e.g. xHCI on q35) are added to the
 * same identity map, kernel-only and uncached, when paging_init() builds
 * the kernel tables. Process address spaces copy the kernel's top-level
 * entries when they are created (addrspace_create), all of them after
 * paging_init(), so every process sees these mappings for its syscalls and
 * interrupts. A range registered after the tables are built is refused,
 * because existing processes would not see it.
 *
 * Ranges must stay in the lower canonical half and out of the per-process
 * shared region (PML4 slot 128), which addrspace.c reserves for shm.
 */

#define MMIO_MAX_RANGES        32
#define MMIO_LOW_LIMIT         0x0000000100000000ULL   /* 4 GB: already mapped */
#define MMIO_IDENTITY_LIMIT    0x0000800000000000ULL   /* end of lower canonical half */
#define MMIO_SHARED_BASE       0x0000400000000000ULL   /* AS_SHARED_BASE */
#define MMIO_SHARED_END        0x0000408000000000ULL   /* AS_SHARED_END */
#define MMIO_MAX_RANGE         (1ULL << 30)            /* larger BARs are not mapped */
#define MMIO_PAGE_FLAGS        (PAGE_PRESENT | PAGE_WRITE | PAGE_NOCACHE | PAGE_WRITETHROUGH)
#define SIZE_2MB               0x200000ULL
#define PHYS_ADDR_MASK         0x000FFFFFFFFFF000ULL   /* bits 51:12 of an entry */

typedef struct {
    uint64_t base;      /* page aligned */
    uint64_t size;      /* page aligned */
    int      mapped;
} mmio_range_t;

static mmio_range_t g_mmio[MMIO_MAX_RANGES];
static int g_mmio_count = 0;
static int g_kernel_tables_built = 0;

static void paging_put_range(uint64_t base, uint64_t size) {
    serial_hex64(base);
    serial_puts(" size ");
    serial_hex64(size);
}

/*
 * paging_mmio_register - Ask for a device range above 4 GB to be mapped.
 * @phys: physical (bus) address
 * @size: bytes
 *
 * Ranges entirely below 4 GB need nothing and return 0. Returns 0 when the
 * range is (or will be) identity-mapped, -1 on invalid arguments, -2 if the
 * range cannot be mapped (too large, outside the identity-mappable half,
 * overlapping the shared region, or the table is full), -3 if the kernel
 * tables are already built and the range is not covered.
 */
int paging_mmio_register(uint64_t phys, uint64_t size) {
    if (size == 0 || phys + size < phys) return -1;
    uint64_t end = phys + size;
    if (end <= MMIO_LOW_LIMIT) return 0;
    if (phys < MMIO_LOW_LIMIT) phys = MMIO_LOW_LIMIT;  /* low part already mapped */

    uint64_t base = phys & ~(PAGE_SIZE_4K - 1);
    end = (end + PAGE_SIZE_4K - 1) & ~(PAGE_SIZE_4K - 1);
    size = end - base;

    for (int i = 0; i < g_mmio_count; i++) {
        if (base >= g_mmio[i].base && end <= g_mmio[i].base + g_mmio[i].size) return 0;
    }

    serial_puts("[PAGING] MMIO ");
    paging_put_range(base, size);
    if (end > MMIO_IDENTITY_LIMIT) {
        serial_puts(": ERROR above the identity-mappable range, not mapped\n");
        return -2;
    }
    if (base < MMIO_SHARED_END && end > MMIO_SHARED_BASE) {
        serial_puts(": ERROR overlaps the shared-memory region, not mapped\n");
        return -2;
    }
    if (size > MMIO_MAX_RANGE) {
        serial_puts(": ERROR larger than 1 GB, not mapped\n");
        return -2;
    }
    if (g_kernel_tables_built) {
        serial_puts(": ERROR registered after the kernel page tables were built, not mapped\n");
        return -3;
    }
    if (g_mmio_count >= MMIO_MAX_RANGES) {
        serial_puts(": ERROR too many MMIO ranges, not mapped\n");
        return -2;
    }
    g_mmio[g_mmio_count].base = base;
    g_mmio[g_mmio_count].size = size;
    g_mmio[g_mmio_count].mapped = 0;
    g_mmio_count++;
    serial_puts(": registered\n");
    return 0;
}

/* Map one range: 2 MB pages when the range is 2 MB aligned and sized
 * (BARs are naturally aligned, so large BARs are), else 4 KB pages, so a
 * small BAR never maps its neighbours. */
static int mmio_map_one(uint64_t base, uint64_t size) {
    if ((base & (SIZE_2MB - 1)) == 0 && (size & (SIZE_2MB - 1)) == 0) {
        for (uint64_t off = 0; off < size; off += SIZE_2MB) {
            if (paging_map_2mb_page(base + off, base + off, MMIO_PAGE_FLAGS) != 0) return -1;
        }
        return 0;
    }
    return paging_map_range(base, base, size, MMIO_PAGE_FLAGS);
}

/* Whether a device range overlaps RAM that is mapped write-back */
static int mmio_overlaps_ram(uint64_t base, uint64_t size) {
    pmm_range_t ram;
    for (int i = 0; pmm_high_ram_range(i, &ram); i++) {
        if (ram.base < ram.end && base < ram.end && base + size > ram.base) return 1;
    }
    return 0;
}

static void mmio_map_registered(void) {
    for (int i = 0; i < g_mmio_count; i++) {
        mmio_range_t *r = &g_mmio[i];
        serial_puts("[PAGING] Mapping MMIO above 4 GB ");
        paging_put_range(r->base, r->size);
        if (mmio_overlaps_ram(r->base, r->size)) {
            /* Firmware error: device and RAM at the same address */
            serial_puts(" FAILED: overlaps RAM\n");
            continue;
        }
        if (mmio_map_one(r->base, r->size) == 0) {
            r->mapped = 1;
            serial_puts(" (uncached, kernel only)\n");
        } else {
            serial_puts(" FAILED\n");
        }
    }
}

/* ============ RAM above 4 GB ============ */

static void paging_put_dec(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    do { buf[--i] = (char)('0' + v % 10); v /= 10; } while (v > 0 && i > 0);
    serial_puts(&buf[i]);
}

/*
 * Identity-map RAM [base, end), kernel only and write-back: 2 MB pages where
 * a whole aligned 2 MB is RAM, 4 KB pages at the edges, so that nothing next
 * to the range is mapped. Returns the address up to which it is mapped (end
 * on success).
 */
static uint64_t ram_map_range(uint64_t base, uint64_t end, uint64_t *large, uint64_t *small) {
    uint64_t addr = base;
    while (addr < end) {
        if ((addr & (SIZE_2MB - 1)) == 0 && end - addr >= SIZE_2MB) {
            if (paging_map_2mb_page(addr, addr, PAGE_PRESENT | PAGE_WRITE) != 0) break;
            addr += SIZE_2MB;
            (*large)++;
        } else {
            if (paging_map_page(addr, addr, PAGE_PRESENT | PAGE_WRITE) != 0) break;
            addr += PAGE_SIZE_4K;
            (*small)++;
        }
    }
    return addr;
}

/*
 * Map every RAM range above 4 GB that the PMM recorded from the UEFI memory
 * map. The PMM hands out pages above 4 GB only from these ranges; what
 * cannot be mapped is taken away from it, so the two never disagree.
 */
static void ram_map_above_4gb(void) {
    uint64_t tables_before = g_table_pages;
    pmm_range_t r;
    int mapped = 0;

    for (int i = 0; pmm_high_ram_range(i, &r); i++) {
        if (r.base >= r.end) continue;
        uint64_t large = 0, small = 0;
        uint64_t done = ram_map_range(r.base, r.end, &large, &small);
        serial_puts("[PAGING] RAM above 4 GB 0x");
        serial_hex64(r.base);
        serial_puts(" - 0x");
        serial_hex64(done);
        serial_puts(": ");
        paging_put_dec(large);
        serial_puts(" x 2 MB, ");
        paging_put_dec(small);
        serial_puts(" x 4 KB pages\n");
        if (done != r.end) {
            serial_puts("[PAGING] ERROR: could not map all of that range\n");
            pmm_drop_high_ram(done);
        }
        mapped++;
    }

    if (mapped == 0) {
        serial_puts("[PAGING] No RAM above 4 GB\n");
        return;
    }
    serial_puts("[PAGING] Page tables for RAM above 4 GB: ");
    paging_put_dec((g_table_pages - tables_before) * PAGE_SIZE_4K / 1024);
    serial_puts(" KB\n");
}

/*
 * Return the size of the page that maps @virt in the tables at @pml4_phys
 * (4 KB, 2 MB or 1 GB), or 0 if it is not mapped. Tables are read through
 * the identity map, which covers every table the kernel or firmware built.
 */
static uint64_t mapped_page_size(uint64_t pml4_phys, uint64_t virt) {
    const pml4e_t *pml4 = (const pml4e_t *)pml4_phys;
    uint64_t e = pml4[pml4_index(virt)];
    if (!(e & PAGE_PRESENT)) return 0;
    const pdpte_t *pdpt = (const pdpte_t *)(e & PHYS_ADDR_MASK);
    e = pdpt[pdpt_index(virt)];
    if (!(e & PAGE_PRESENT)) return 0;
    if (e & PAGE_LARGE) return 1ULL << 30;
    const pde_t *pd = (const pde_t *)(e & PHYS_ADDR_MASK);
    e = pd[pd_index(virt)];
    if (!(e & PAGE_PRESENT)) return 0;
    if (e & PAGE_LARGE) return SIZE_2MB;
    const pte_t *pt = (const pte_t *)(e & PHYS_ADDR_MASK);
    e = pt[pt_index(virt)];
    return (e & PAGE_PRESENT) ? PAGE_SIZE_4K : 0;
}

/*
 * paging_mmio_is_mapped - Check that a physical range is reachable at its
 * identity address in the page tables active now (firmware's before the
 * kernel switches CR3, the kernel's after).
 *
 * Returns 1 if every page of the range is mapped, 0 otherwise.
 */
int paging_mmio_is_mapped(uint64_t phys, uint64_t size) {
    if (size == 0 || phys + size < phys || phys + size > MMIO_IDENTITY_LIMIT) return 0;
    /* The walk below is for 4-level tables; with 5-level paging (CR4.LA57)
     * the answer would be wrong, so report "not mapped". */
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    if (cr4 & (1ULL << 12)) return 0;
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    uint64_t pml4_phys = cr3 & PHYS_ADDR_MASK;
    uint64_t addr = phys & ~(PAGE_SIZE_4K - 1);
    uint64_t end = phys + size;
    while (addr < end) {
        uint64_t step = mapped_page_size(pml4_phys, addr);
        if (step == 0) return 0;
        uint64_t next = (addr & ~(step - 1)) + step;
        if (next <= addr) return 0;     /* wrapped */
        addr = next;
    }
    return 1;
}

/*
 * Initialize paging subsystem by creating FRESH kernel-owned page tables.
 * 
 * This is the correct approach used by FreeBSD, Linux, and production kernels:
 * 1. Allocate fresh PML4/PDPT/PD/PT from PMM (our memory, fully writable)
 * 2. Identity map 0-4GB with 2MB huge pages (kernel-only), then the RAM
 *    above 4 GB that the UEFI memory map lists
 * 3. Map userspace regions with 4KB pages (PAGE_USER)
 * 4. Switch CR3 to fresh tables
 * 
 * This avoids the fatal flaw of trying to modify UEFI's protected page tables.
 */
void paging_init(void) {
    serial_puts("[PAGING] Creating fresh page tables (kernel-owned)...\n");
    
    /* Step 1: Save UEFI CR3 for emergency fallback */
    __asm__ volatile("mov %%cr3, %0" : "=r"(g_old_cr3));
    serial_puts("[PAGING] UEFI CR3 saved: 0x");
    serial_hex64(g_old_cr3);
    serial_puts("\n");
    
    /* Step 2: Allocate fresh PML4 from PMM */
    g_pml4_phys = alloc_page_table();
    if (g_pml4_phys == 0) {
        serial_puts("[PAGING] FATAL: Cannot allocate PML4!\n");
        return;
    }
    serial_puts("[PAGING] Fresh PML4 at 0x");
    serial_hex64(g_pml4_phys);
    serial_puts("\n");
    
    /* Step 3: Identity map 0-4GB with 2MB huge pages (kernel-only) */
    serial_puts("[PAGING] Identity mapping 0-4GB with 2MB pages...\n");
    for (uint64_t addr = 0; addr < 4ULL * 1024 * 1024 * 1024; addr += 2 * 1024 * 1024) {
        if (paging_map_2mb_page(addr, addr, PAGE_PRESENT | PAGE_WRITE) != 0) {
            serial_puts("[PAGING] ERROR: Failed to map 2MB page at 0x");
            serial_hex64(addr);
            serial_puts("\n");
            return;
        }
    }
    serial_puts("[PAGING] Identity mapped 0-4GB with 2MB pages\n");

    /* RAM above 4 GB, before any process copies the top-level entries */
    ram_map_above_4gb();

    /* Device registers above 4 GB (PCI BARs registered by pci_init) */
    mmio_map_registered();
    g_kernel_tables_built = 1;
    
    /* Note: User regions (code, stack) are mapped dynamically in main.c
     * based on actual ELF size. This prevents hardcoded value mismatches.
     * paging_add_user_flag() will be called by main.c after ELF loading. */
    serial_puts("[PAGING] Fresh page tables ready (user regions mapped later)!\n");
}

/*
 * Map the framebuffer at its identity address, for the kernel only: every
 * process shares these tables, so PAGE_USER here would let any app draw on
 * the whole screen. User mode presents through fb.flip and fb.flip_rects.
 * Call this after paging_init() but before paging_activate().
 */
int paging_map_framebuffer(uint64_t fb_addr, uint64_t fb_size) {
    serial_puts("[PAGING] Mapping framebuffer at 0x");
    serial_hex64(fb_addr);
    serial_puts(" (");
    
    /* Print size in KB */
    uint64_t kb = fb_size / 1024;
    char buf[16];
    int i = 0;
    do {
        buf[i++] = '0' + (kb % 10);
        kb /= 10;
    } while (kb > 0);
    while (i > 0) serial_putc(buf[--i]);
    
    serial_puts(" KB), supervisor only...\n");

    /* No special caching */
    return paging_map_range(fb_addr, fb_addr, fb_size, PAGE_PRESENT | PAGE_WRITE);
}

/*
 * paging_user_accessible - Can user mode reach any page of a range?
 * @virt: start address
 * @size: bytes
 *
 * Walks the kernel tables, which every address space copies. A page is
 * reachable from ring 3 only when PAGE_USER is set at every level.
 *
 * Returns 1 if at least one page is, or if the question cannot be answered
 * (no tables, empty or wrapping range), so a caller that checks for safety
 * fails closed; 0 if none is.
 */
int paging_user_accessible(uint64_t virt, uint64_t size) {
    static const unsigned shifts[4] = { 39, 30, 21, 12 };
    if (g_pml4_phys == 0 || size == 0 || virt + size < virt) return 1;

    uint64_t addr = virt & ~((uint64_t)PAGE_SIZE_4K - 1);
    const uint64_t end = virt + size;
    while (addr < end) {
        uint64_t table = g_pml4_phys;
        uint64_t step = PAGE_SIZE_4K;
        int user = 1;
        for (int level = 0; level < 4; level++) {
            uint64_t e = ((const uint64_t *)table)[(addr >> shifts[level]) & INDEX_MASK];
            step = 1ULL << shifts[level];
            if (!(e & PAGE_PRESENT) || !(e & PAGE_USER)) { user = 0; break; }
            if ((level == 1 || level == 2) && (e & PAGE_LARGE)) break;
            table = e & PHYS_ADDR_MASK;
        }
        if (user) return 1;
        uint64_t next = (addr & ~(step - 1)) + step;
        if (next <= addr) break;        /* end of the address space */
        addr = next;
    }
    return 0;
}


/*
 * Legacy API compatibility.
 * Maps a single user page (old interface).
 */
void paging_map_user(uint64_t virtual_addr, uint64_t physical_addr) {
    paging_map_page(virtual_addr, physical_addr, PAGE_PRESENT | PAGE_WRITE | PAGE_USER);
}

/*
 * Get the physical address of our PML4.
 */
uint64_t paging_get_pml4(void) {
    return g_pml4_phys;
}

/*
 * Use the current page tables (from boot manager).
 * 
 * This reads CR3 and sets g_pml4_phys so that paging_map_page() works
 * without calling paging_init() (which would recreate tables from scratch).
 * 
 * Use this when boot manager has already set up page tables and we just
 * need to extend them (e.g., map the framebuffer).
 */
void paging_use_current_tables(void) {
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    
    g_pml4_phys = cr3 & PAGE_MASK;
    g_old_cr3 = cr3;
    g_paging_active = 1;
    
    serial_puts("[PAGING] Using boot manager page tables, PML4 at 0x");
    serial_hex64(g_pml4_phys);
    serial_puts("\n");
}