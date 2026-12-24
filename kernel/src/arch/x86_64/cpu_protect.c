/*
 * NeolyxOS - CPU memory protection features: NX, SMEP, SMAP
 *
 * See arch/x86_64/cpu_protect.h. Reads CPUID, EFER, CR0 and CR4; changes
 * none of them.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "arch/x86_64/cpu_protect.h"

extern void serial_puts(const char *s);

#define MSR_EFER   0xC0000080u
#define EFER_NXE   (1ULL << 11)
#define CR0_WP     (1ULL << 16)
#define CR4_SMEP   (1ULL << 20)
#define CR4_SMAP   (1ULL << 21)

static void cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *d) {
    uint32_t c = 0;
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "+c"(c), "=d"(*d) : "a"(leaf));
}

uint32_t nx_cpu_protect_features(void) {
    uint32_t max_basic, max_ext, a, b, d, leaf7_ebx = 0, ext1_edx = 0;
    cpuid(0, &max_basic, &b, &d);
    if (max_basic >= 7u) cpuid(7, &a, &leaf7_ebx, &d);
    cpuid(0x80000000u, &max_ext, &b, &d);
    if (max_ext >= 0x80000001u) cpuid(0x80000001u, &a, &b, &ext1_edx);
    return nx_cpu_protect_decode(max_basic, leaf7_ebx, max_ext, ext1_edx);
}

static void log_flag(const char *name, int on, const char *yes, const char *no) {
    serial_puts(name);
    serial_puts(on ? yes : no);
}

void nx_cpu_protect_log(void) {
    uint32_t f = nx_cpu_protect_features();
    uint32_t lo, hi;
    uint64_t cr0, cr4;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(MSR_EFER));
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    (void)hi;

    log_flag("[SEC] CPU has: NX ", (f & NX_CPU_HAS_NX) != 0, "yes", "no");
    log_flag(", SMEP ", (f & NX_CPU_HAS_SMEP) != 0, "yes", "no");
    log_flag(", SMAP ", (f & NX_CPU_HAS_SMAP) != 0, "yes", "no");
    log_flag(". Now: NXE ", (lo & EFER_NXE) != 0, "on", "off");
    log_flag(", WP ", (cr0 & CR0_WP) != 0, "on", "off");
    log_flag(", SMEP ", (cr4 & CR4_SMEP) != 0, "on", "off");
    log_flag(", SMAP ", (cr4 & CR4_SMAP) != 0, "on", "off");
    serial_puts("\n");
    if (!(f & NX_CPU_HAS_NX)) {
        serial_puts("[SEC] WARNING: this CPU has no NX: data can always run as code\n");
    }
}
