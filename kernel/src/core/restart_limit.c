/*
 * NeolyxOS - How often a stopped system process may be started again
 *
 * See include/core/restart_limit.h.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "core/restart_limit.h"

void restart_limit_reset(restart_limit_t *rl) {
    if (!rl) return;
    for (uint32_t i = 0; i < RESTART_LIMIT_MAX; i++) rl->at_ms[i] = 0;
    rl->count = 0;
}

uint32_t restart_limit_allow(restart_limit_t *rl, uint64_t now_ms) {
    if (!rl) return 0;
    if (rl->count > RESTART_LIMIT_MAX) return 0;    /* damaged: do not restart */

    uint32_t kept = 0;
    for (uint32_t i = 0; i < rl->count; i++) {
        uint64_t at = rl->at_ms[i];
        if (now_ms < at || now_ms - at < RESTART_LIMIT_WINDOW_MS) rl->at_ms[kept++] = at;
    }
    rl->count = kept;
    if (kept >= RESTART_LIMIT_MAX) return 0;

    rl->at_ms[kept] = now_ms;
    rl->count = kept + 1;
    return rl->count;
}
