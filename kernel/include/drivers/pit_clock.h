/*
 * NeolyxOS - the kernel's millisecond clock, as pure rules
 *
 * Time is calculated from the CPU's cycle counter. Counting timer interrupts
 * is not enough: system calls run with interrupts off, so during a long disk
 * wait the interrupts are missed (docs/kernel/proposals/clock-during-long-calls.md).
 * Without a calibrated counter (per_ms = 0) it counts interrupts.
 *
 * The clock never goes backwards: ms is always the last time given out, and
 * nothing here lowers it. Not reentrant: the caller keeps interrupts off.
 * Used by src/drivers/pit.c and tests/host/kernel_clock_test.c.
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_PIT_CLOCK_H
#define NEOLYX_PIT_CLOCK_H

#include <stdint.h>

typedef struct {
    uint64_t ms;        /* the time */
    uint64_t at;        /* counter value that belongs to ms */
    uint64_t last;      /* counter value read last, at or after at */
    uint64_t per_ms;    /* cycles per millisecond, 0 = no usable counter */
} pit_clock_t;

/* From now on @c runs by the counter, which reads @cycles now */
static inline void pit_clock_calibrated(pit_clock_t *c, uint64_t per_ms, uint64_t cycles) {
    c->per_ms = per_ms;
    c->at = c->last = cycles;
}

/* The time when the counter reads @cycles. A counter that went back (a VM
 * that was restored) makes the time stand still here, and go on from there. */
static inline uint64_t pit_clock_now(pit_clock_t *c, uint64_t cycles) {
    if (c->per_ms == 0) return c->ms;
    if (cycles < c->last) {
        c->at = cycles;
    } else {
        uint64_t passed = (cycles - c->at) / c->per_ms;
        c->ms += passed;
        c->at += passed * c->per_ms;    /* keeps the part of a millisecond */
    }
    c->last = cycles;
    return c->ms;
}

/* A timer interrupt. It adds nothing by itself, so interrupts that a VM
 * repeats after a long wait do not count twice. Only when there is no counter,
 * or it did not move since the last reading, does it count one millisecond:
 * a counter that stops must not stop the clock. */
static inline void pit_clock_tick(pit_clock_t *c, uint64_t cycles) {
    if (c->per_ms == 0) {
        c->ms++;
    } else if (cycles <= c->last) {
        c->ms++;
        c->at = c->last = cycles;
    } else {
        (void)pit_clock_now(c, cycles);
    }
}

#endif /* NEOLYX_PIT_CLOCK_H */
