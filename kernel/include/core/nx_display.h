/*
 * NeolyxOS display and input security (kernel internal)
 *
 * Only system processes (PROC_FLAG_SYSTEM: the desktop) may touch the
 * screen, the cursor or the global input queue. Every handler of those
 * syscalls calls nx_display_require_system() before it reads an argument.
 *
 * Spec: docs/desktop/proposals/display-security-and-protocol-1.1.md, Part A
 * (approved by the owner 2026-12-22). Handlers: core/nx_fb.c,
 * core/nx_cursor.c (cursor.image makes the same check itself),
 * core/nx_input.c, and nxgame.* in core/syscall.c.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NX_DISPLAY_H
#define NEOLYX_NX_DISPLAY_H

#include <stdint.h>

/**
 * nx_display_require_system - May the calling process make this call?
 * @num: the syscall number, for the log
 *
 * Returns 0 for a system process, -EPERM for any other caller. A refusal is
 * logged at a capped rate, and the first one for each syscall also goes to
 * the audit log.
 */
int nx_display_require_system(uint32_t num);

/**
 * nx_display_check_mapping - Check at boot that user mode cannot reach the
 * framebuffer, and log the answer. Call once, when the kernel page tables
 * are final and before the first user process starts.
 */
void nx_display_check_mapping(void);

/** 1 when that check passed: abi.query reports NX_ABI_FLAG_DISPLAY_SECURE. */
int nx_display_secure(void);

/* ============ Log rate limit ============ */

#define NX_DENY_LOG_FULL        16u     /* refusals logged one by one after boot */
#define NX_DENY_LOG_PERIOD_MS   5000u   /* after those, one line per period at most */

typedef struct {
    uint32_t logged;        /* lines written so far, counted up to NX_DENY_LOG_FULL */
    uint64_t last_ms;       /* time of the last line */
    uint64_t skipped;       /* refusals not logged since the last line */
} nx_deny_log_t;

/*
 * Count one refusal at time @now_ms and decide whether it gets a log line.
 * Returns 1 when it does, with *skipped = refusals left out since the line
 * before; 0 when it does not. Pure, shared with tests/host/nx_display_test.c.
 */
static inline int nx_deny_log_step(nx_deny_log_t *l, uint64_t now_ms, uint64_t *skipped) {
    *skipped = 0;
    if (l->logged < NX_DENY_LOG_FULL) {
        l->logged++;
    } else if (now_ms - l->last_ms < NX_DENY_LOG_PERIOD_MS) {
        l->skipped++;
        return 0;
    }
    *skipped = l->skipped;
    l->skipped = 0;
    l->last_ms = now_ms;
    return 1;
}

#endif /* NEOLYX_NX_DISPLAY_H */
