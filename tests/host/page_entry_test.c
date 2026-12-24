/*
 * Host unit test for page table entries (arch/x86_64/page_entry.h) and CPU
 * protection features (arch/x86_64/cpu_protect.h), step 1 of
 * docs/kernel/proposals/memory-protection.md.
 *
 * Checks:
 *   - splitting a 2 MB entry keeps the address and every right, NX included,
 *     and never adds the write right;
 *   - the lookup finds 4 KB, 2 MB and 1 GB pages, also when entries carry NX,
 *     and refuses missing entries at every level and non-canonical addresses;
 *   - CPUID leaves above the CPU's maximum are ignored.
 *
 * Build and run from the repository root:
 *   gcc -std=c11 -Wall -Wextra -Ikernel/include -o /tmp/page_entry_test \
 *       tests/host/page_entry_test.c && /tmp/page_entry_test
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <stdint.h>
#include "arch/x86_64/page_entry.h"
#include "arch/x86_64/cpu_protect.h"

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

/* The "physical" address of a table is its host address here */
static _Alignas(4096) uint64_t pml4[512], pdpt[512], pd[512], pt[512];
#define P(t) ((uint64_t)(uintptr_t)(t))

static void test_split(void) {
    const uint64_t base = 0x12345600000ULL & NX_PTE_ADDR_2M;
    const uint64_t rights[] = { 0, NX_PTE_WRITE, NX_PTE_USER, NX_PTE_NOEXEC,
                                NX_PTE_WRITE | NX_PTE_NOEXEC, 0x18 /* PWT, PCD */ };
    for (unsigned r = 0; r < sizeof(rights) / sizeof(rights[0]); r++) {
        uint64_t large = base | NX_PTE_PRESENT | NX_PTE_LARGE | rights[r];
        for (unsigned i = 0; i < 512; i++) {
            uint64_t e = nx_pte_split(large, i);
            CHECK((e & NX_PTE_ADDR_MASK) == base + i * 4096ULL);
            CHECK((e & ~NX_PTE_ADDR_MASK) == (NX_PTE_PRESENT | rights[r]));
        }
    }
}

static void test_lookup(void) {
    const uint64_t f = NX_PTE_PRESENT | NX_PTE_WRITE;
    const uint64_t va = (3ULL << 39) | (5ULL << 30) | (7ULL << 21) | (9ULL << 12) | 0x123;
    CHECK(!nx_pte_is_mapped(P(pml4), va));
    pml4[3] = P(pdpt) | f;
    CHECK(!nx_pte_is_mapped(P(pml4), va));
    pdpt[5] = P(pd) | f;
    CHECK(!nx_pte_is_mapped(P(pml4), va));
    pd[7] = P(pt) | f;
    CHECK(!nx_pte_is_mapped(P(pml4), va));
    pt[9] = 0x5000 | f | NX_PTE_NOEXEC;
    CHECK(nx_pte_is_mapped(P(pml4), va));
    CHECK(!nx_pte_is_mapped(P(pml4), va + 4096));    /* the page after it */
    CHECK(!nx_pte_is_mapped(P(pml4), va - 4096));

    /* NX on the way down must not reach the address */
    pml4[3] |= NX_PTE_NOEXEC; pdpt[5] |= NX_PTE_NOEXEC; pd[7] |= NX_PTE_NOEXEC;
    CHECK(nx_pte_is_mapped(P(pml4), va));

    /* Bit 7 in a 4 KB entry is PAT, not a large page */
    pt[9] = NX_PTE_LARGE;
    CHECK(!nx_pte_is_mapped(P(pml4), va));

    pd[8] = 0x40000000ULL | f | NX_PTE_LARGE;
    CHECK(nx_pte_is_mapped(P(pml4), va + (1ULL << 21)));
    pdpt[6] = 0x40000000ULL | f | NX_PTE_LARGE;
    CHECK(nx_pte_is_mapped(P(pml4), va + (1ULL << 30)));

    CHECK(!nx_pte_is_mapped(0, va));
    CHECK(!nx_pte_is_mapped(P(pml4), va | (1ULL << 47)));    /* not canonical */
    CHECK(!nx_pte_is_mapped(P(pml4), va | (1ULL << 63)));
    pml4[511] = P(pdpt) | f; /* canonical upper half */
    CHECK(nx_pte_is_mapped(P(pml4), 0xFFFFFF8000000000ULL + (va & ((1ULL << 39) - 1)) + (1ULL << 30)));
}

static void test_cpu(void) {
    const uint32_t nx = 1u << 20, smep = 1u << 7, smap = 1u << 20;
    CHECK(nx_cpu_protect_decode(0x20, smep | smap, 0x80000008u, nx) ==
          (NX_CPU_HAS_NX | NX_CPU_HAS_SMEP | NX_CPU_HAS_SMAP));
    CHECK(nx_cpu_protect_decode(0x20, 0, 0x80000008u, 0) == 0);
    CHECK(nx_cpu_protect_decode(7, smep, 0x80000001u, nx) == (NX_CPU_HAS_NX | NX_CPU_HAS_SMEP));
    CHECK(nx_cpu_protect_decode(6, ~0u, 0x80000000u, ~0u) == 0);   /* leaves missing */
    CHECK(nx_cpu_protect_decode(7, 0, 0x20u, ~0u) == 0);           /* no extended leaves */
    CHECK(nx_cpu_protect_decode(7, 0, 0xFFFFFFFFu, ~0u) == 0);
}

int main(void) {
    test_split();
    test_lookup();
    test_cpu();
    printf("page_entry_test: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
