/*
 * NeolyxOS - x86_64 page table entries: address, flags, splitting, lookup
 *
 * Pure functions, shared by the kernel (paging.c, the crash report) and the
 * host test tests/host/page_entry_test.c. Nothing here changes a CPU
 * register or allocates memory.
 *
 * An entry holds flags in bits 0-11 and, since NX exists, also in bit 63.
 * The address must therefore be taken with NX_PTE_ADDR_MASK, never with
 * "everything above bit 11".
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef NEOLYX_ARCH_PAGE_ENTRY_H
#define NEOLYX_ARCH_PAGE_ENTRY_H

#include <stdint.h>

#define NX_PTE_PRESENT     (1ULL << 0)
#define NX_PTE_WRITE       (1ULL << 1)
#define NX_PTE_USER        (1ULL << 2)
#define NX_PTE_LARGE       (1ULL << 7)            /* 2 MB or 1 GB page */
#define NX_PTE_NOEXEC      (1ULL << 63)           /* valid only with EFER.NXE */
#define NX_PTE_ADDR_MASK   0x000FFFFFFFFFF000ULL  /* bits 12-51 */
#define NX_PTE_ADDR_2M     0x000FFFFFFFE00000ULL  /* bits 21-51 */
/* Flags that mean the same in a 2 MB and in a 4 KB entry: bits 0-8 without
 * bit 7 (large page; PAT in a 4 KB entry), and no-execute */
#define NX_PTE_LEAF_FLAGS  (0x1FFULL | NX_PTE_NOEXEC)

/*
 * nx_pte_split - The 4 KB entry that replaces part of a 2 MB page.
 * @large: the 2 MB entry
 * @index: 0-511, which 4 KB part
 *
 * Same address and same rights as before: splitting never adds or removes
 * the write, user or execute right.
 */
static inline uint64_t nx_pte_split(uint64_t large, unsigned index) {
    return ((large & NX_PTE_ADDR_2M) + (uint64_t)(index & 511u) * 4096u) |
           (large & NX_PTE_LEAF_FLAGS & ~NX_PTE_LARGE);
}

/*
 * nx_pte_is_mapped - Can the kernel read the byte at @virt?
 * @root: address of the top page table (CR3 & NX_PTE_ADDR_MASK), reachable
 *        as a pointer (the kernel maps page tables at their own address)
 *
 * Only looks; returns 1 or 0. Used before reading an address that may be
 * wrong, such as a stack pointer in a crash report.
 */
static inline int nx_pte_is_mapped(uint64_t root, uint64_t virt) {
    uint64_t table = root;
    uint64_t top = virt >> 47;
    if (root == 0 || (top != 0 && top != 0x1FFFFu)) return 0;  /* not canonical */
    for (int shift = 39; ; shift -= 9) {
        uint64_t e = ((const uint64_t *)(uintptr_t)table)[(virt >> shift) & 511u];
        if (!(e & NX_PTE_PRESENT)) return 0;
        if (shift == 12) return 1;
        if (shift < 39 && (e & NX_PTE_LARGE)) return 1;
        table = e & NX_PTE_ADDR_MASK;
    }
}

#endif /* NEOLYX_ARCH_PAGE_ENTRY_H */
