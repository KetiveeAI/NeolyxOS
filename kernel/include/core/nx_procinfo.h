/*
 * NeolyxOS process table queries and control (kernel-internal)
 *
 * The syscalls are uname, sys.stats and proc.* (51-56); their public ABI is
 * core/nx_proc.h. This header is only what other kernel files need.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NX_PROCINFO_H
#define NEOLYX_NX_PROCINFO_H

#include <stdint.h>

struct process;

/** Processes in the table that are not DEAD (idle and zombies included). */
uint32_t nx_proc_count(void);

/**
 * Rate limit for refusal log lines: one line per process per second.
 * When it returns 1 the caller logs its line; lines dropped since the last
 * one have then already been reported as a count.
 */
int nx_proc_refusal_log(struct process *proc);

#endif /* NEOLYX_NX_PROCINFO_H */
