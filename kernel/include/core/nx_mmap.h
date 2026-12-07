/*
 * NeolyxOS anonymous memory: mmap (11) / munmap (12), kernel side
 *
 * Spec: docs/kernel/proposals/beta-process-abi.md, section 5 (approved,
 * Beta ABI batch D2). The public constants (NX_PROT_*, NX_MAP_ANON) are in
 * core/nx_file.h. Handlers in core/nx_mmap.c; page bookkeeping in
 * mm/mmap_area.c.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NX_MMAP_H
#define NEOLYX_NX_MMAP_H

#include <stdint.h>

struct process;

/* Syscall handlers (core/syscall_table.def) */
int64_t sys_mmap_impl(uint64_t hint, uint64_t len, uint64_t prot, uint64_t flags, uint64_t a5);
int64_t sys_munmap_impl(uint64_t addr, uint64_t len, uint64_t a3, uint64_t a4, uint64_t a5);

/**
 * Drop a process's mmap bookkeeping and take its pages off the system-wide
 * count. The frames themselves are freed with the address space
 * (addrspace_destroy), so call this wherever the address space goes away:
 * exit, kill, exec, and failed creation. Safe to call twice or on a
 * process that never mapped anything.
 */
void nx_mmap_release(struct process *proc);

/** Bytes currently mapped with mmap by all processes (sys.stats mmap_bytes). */
uint64_t nx_mmap_total_bytes(void);

#endif /* NEOLYX_NX_MMAP_H */
