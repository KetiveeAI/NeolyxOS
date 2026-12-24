/*
 * NeolyxOS - How often a stopped system process may be started again
 *
 * The rule of docs/kernel/proposals/desktop-crash-recovery.md: 3 restarts in
 * 5 minutes, then no more until a person decides. Only counting: no clock,
 * no hardware, no logging, so the rule is tested on the build machine
 * (tests/host/desktop_restart_test.c).
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NEOLYX_RESTART_LIMIT_H
#define NEOLYX_RESTART_LIMIT_H

#include <stdint.h>

#define RESTART_LIMIT_MAX        3u
#define RESTART_LIMIT_WINDOW_MS  (5ULL * 60 * 1000)

/* Zeroed memory is a valid, empty state. One user: not safe for two threads. */
typedef struct {
    uint64_t at_ms[RESTART_LIMIT_MAX];  /* restarts that still count, oldest first */
    uint32_t count;
} restart_limit_t;

/* Forget all restarts, for example when Rescue is started instead. */
void restart_limit_reset(restart_limit_t *rl);

/*
 * Ask for one restart at now_ms (time since start-up).
 * Returns 1 to RESTART_LIMIT_MAX, the number of this restart in the window,
 * and counts it; or 0 when the limit is reached (nothing is counted) or rl
 * is NULL. A restart counts until RESTART_LIMIT_WINDOW_MS have passed. One
 * that lies in the future, because the clock went back, still counts: when
 * in doubt the answer is to stop, not to go on restarting.
 */
uint32_t restart_limit_allow(restart_limit_t *rl, uint64_t now_ms);

#endif /* NEOLYX_RESTART_LIMIT_H */
