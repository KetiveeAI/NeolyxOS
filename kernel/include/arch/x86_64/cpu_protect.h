/*
 * NeolyxOS - CPU memory protection features: NX, SMEP, SMAP
 *
 * docs/kernel/proposals/memory-protection.md, step 1: find out what the CPU
 * has and log it. Nothing is turned on here.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef NEOLYX_ARCH_CPU_PROTECT_H
#define NEOLYX_ARCH_CPU_PROTECT_H

#include <stdint.h>

#define NX_CPU_HAS_NX    (1u << 0)   /* pages that cannot run code */
#define NX_CPU_HAS_SMEP  (1u << 1)   /* the kernel cannot run program pages */
#define NX_CPU_HAS_SMAP  (1u << 2)   /* the kernel cannot touch program pages */

/*
 * nx_cpu_protect_decode - Features from CPUID values.
 * @max_basic: leaf 0, EAX       @leaf7_ebx: leaf 7, subleaf 0, EBX
 * @max_ext:   leaf 0x80000000, EAX   @ext1_edx: leaf 0x80000001, EDX
 *
 * A leaf above the maximum returns the data of another leaf on some CPUs,
 * so its value is ignored.
 */
static inline uint32_t nx_cpu_protect_decode(uint32_t max_basic, uint32_t leaf7_ebx,
                                             uint32_t max_ext, uint32_t ext1_edx) {
    uint32_t f = 0;
    if (max_ext >= 0x80000001u && (max_ext >> 16) == 0x8000u &&
        (ext1_edx & (1u << 20))) f |= NX_CPU_HAS_NX;
    if (max_basic >= 7u) {
        if (leaf7_ebx & (1u << 7))  f |= NX_CPU_HAS_SMEP;
        if (leaf7_ebx & (1u << 20)) f |= NX_CPU_HAS_SMAP;
    }
    return f;
}

/* NX_CPU_HAS_* of the CPU the kernel runs on (reads CPUID) */
uint32_t nx_cpu_protect_features(void);

/* One "[SEC]" line: what the CPU has, and what is on right now */
void nx_cpu_protect_log(void);

#endif /* NEOLYX_ARCH_CPU_PROTECT_H */
