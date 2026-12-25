/*
 * NeolyxOS PIT Timer Implementation
 * 
 * 8253/8254 programmable interval timer driver.
 * Provides the kernel's millisecond clock and sleep functionality.
 * 
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "drivers/pit.h"
#include "drivers/pit_clock.h"

/* ============ External Dependencies ============ */

extern void serial_puts(const char *s);

/* I/O port access */
static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port) {
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/* ============ PIT State ============ */

static pit_clock_t pit_clock;           /* starts at 0, counting interrupts */

/* ============ PIT Implementation ============ */

#define PIT_GATE_PORT       0x61        /* bit 0 gate 2, bit 1 speaker, bit 5 output 2 */
#define PIT_CAL_MS          5
#define PIT_CAL_TRIES       3
#define PIT_CAL_POLL_MAX    1000000u    /* a port read takes ~1 us: about a second */

static inline uint64_t pit_rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

/* The clock is also moved by a timer interrupt */
static inline uint64_t pit_irq_save(void) {
    uint64_t flags;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    return flags;
}

static inline void pit_irq_restore(uint64_t flags) {
    if (flags & 0x200) __asm__ volatile("sti" ::: "memory");
}

/*
 * Cycles while channel 2 counts down PIT_CAL_MS once, 0 when it never ends.
 * Polled, so it needs no interrupts and does not disturb the tick (channel 0).
 */
static uint64_t pit_time_countdown(void) {
    const uint16_t count = (uint16_t)(PIT_FREQUENCY * PIT_CAL_MS / 1000);
    uint8_t gate = inb(PIT_GATE_PORT);
    outb(PIT_GATE_PORT, (uint8_t)((gate & 0x0C) | 0x01));   /* gate on, speaker off */
    outb(PIT_COMMAND, 0xB0);                    /* channel 2, lo/hi, mode 0 */
    outb(PIT_CHANNEL2, count & 0xFF);
    outb(PIT_CHANNEL2, (count >> 8) & 0xFF);    /* counting starts here */
    uint64_t start = pit_rdtsc(), cycles = 0;
    for (uint32_t i = 0; i < PIT_CAL_POLL_MAX; i++) {
        if (inb(PIT_GATE_PORT) & 0x20) { cycles = pit_rdtsc() - start; break; }
    }
    outb(PIT_GATE_PORT, gate & 0x0F);
    return cycles;
}

/* The shortest of a few runs: anything that interrupts one only makes it longer */
static void pit_calibrate_tsc(void) {
    uint64_t best = 0;
    for (int i = 0; i < PIT_CAL_TRIES; i++) {
        uint64_t c = pit_time_countdown();
        if (c == 0) break;                      /* no working channel 2 */
        if (best == 0 || c < best) best = c;
    }
    best /= PIT_CAL_MS;
#ifdef PIT_TEST_NO_COUNTER      /* test builds only: make KCFLAGS=-DPIT_TEST_NO_COUNTER */
    best = 0;
#endif
    if (best < 100000ull || best > 10000000ull) {   /* outside 100 MHz..10 GHz */
        serial_puts("[PIT] WARNING: cycle counter not calibrated, the clock counts timer interrupts\n");
        return;
    }
    uint64_t flags = pit_irq_save();
    pit_clock_calibrated(&pit_clock, best, pit_rdtsc());
    pit_irq_restore(flags);
    serial_puts("[PIT] Cycle counter calibrated\n");
}

uint64_t pit_tsc_per_ms(void) {
    return pit_clock.per_ms;
}

void pit_init(void) {
    serial_puts("[PIT] Initializing timer...\n");
    
    /* Calculate divisor for ~1000 Hz */
    uint16_t divisor = PIT_FREQUENCY / PIT_TICK_RATE;
    
    /* Channel 0, Access mode: lobyte/hibyte, Mode 3: square wave */
    outb(PIT_COMMAND, 0x36);
    
    /* Send divisor */
    outb(PIT_CHANNEL0, divisor & 0xFF);         /* Low byte */
    outb(PIT_CHANNEL0, (divisor >> 8) & 0xFF);  /* High byte */
    
    serial_puts("[PIT] Timer running at ~1000 Hz\n");
    pit_calibrate_tsc();
}

void pit_tick(void) {
    uint64_t flags = pit_irq_save();
    pit_clock_tick(&pit_clock, pit_rdtsc());
    pit_irq_restore(flags);
}

uint64_t pit_get_ticks(void) {
    uint64_t flags = pit_irq_save();
    uint64_t ms = pit_clock_now(&pit_clock, pit_rdtsc());
    pit_irq_restore(flags);
    return ms;
}

uint64_t pit_get_uptime_ms(void) {
    return pit_get_ticks();
}

uint64_t pit_get_uptime_sec(void) {
    return pit_get_ticks() / 1000;
}

void pit_sleep_ms(uint32_t ms) {
    uint64_t end = pit_get_ticks() + ms;
    while (pit_get_ticks() < end) {
        __asm__ volatile("hlt");  /* Wait for interrupt */
    }
}
