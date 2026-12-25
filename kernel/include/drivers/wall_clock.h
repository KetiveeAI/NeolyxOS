/*
 * NeolyxOS - Unix time between two readings of the CMOS clock, as pure rules
 *
 * The CMOS clock keeps the time of day; reading it is slow, so the kernel's
 * millisecond clock is used in between and compared with it every minute.
 * Used by src/drivers/rtc.c and tests/host/kernel_clock_test.c.
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_WALL_CLOCK_H
#define NEOLYX_WALL_CLOCK_H

#include <stdint.h>

#define WALL_CHECK_MS   60000u  /* compare with the CMOS clock this often */
#define WALL_ROUNDING_S 1u      /* both clocks round to seconds */
#define WALL_HOLD_S     120u    /* a larger step back means that somebody set the clock */

typedef struct {
    uint64_t base_s;        /* Unix time at base_ms */
    uint64_t base_ms;
    uint64_t checked_ms;    /* last comparison */
    uint64_t given_s;       /* last time given out */
} wall_clock_t;

static inline void wall_clock_start(wall_clock_t *w, uint64_t cmos_s, uint64_t now_ms) {
    w->base_s = w->given_s = cmos_s;
    w->base_ms = w->checked_ms = now_ms;
}

static inline int wall_clock_check_due(const wall_clock_t *w, uint64_t now_ms) {
    return now_ms - w->checked_ms >= WALL_CHECK_MS;
}

/* The CMOS clock says @cmos_s; @valid is 0 when it could not be read */
static inline void wall_clock_check(wall_clock_t *w, int valid, uint64_t cmos_s, uint64_t now_ms) {
    w->checked_ms = now_ms;
    if (!valid) return;
    uint64_t have = w->base_s + (now_ms - w->base_ms) / 1000u;
    uint64_t off = have > cmos_s ? have - cmos_s : cmos_s - have;
    if (off <= WALL_ROUNDING_S) return;
    w->base_s = cmos_s;
    w->base_ms = now_ms;
}

/* Unix time. After a small correction backwards it stands still until the
 * time is reached again. */
static inline uint64_t wall_clock_now(wall_clock_t *w, uint64_t now_ms) {
    uint64_t s = w->base_s + (now_ms - w->base_ms) / 1000u;
    if (s < w->given_s && w->given_s - s <= WALL_HOLD_S) return w->given_s;
    w->given_s = s;
    return s;
}

#endif /* NEOLYX_WALL_CLOCK_H */
