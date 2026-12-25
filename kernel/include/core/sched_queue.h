/*
 * NeolyxOS - scheduler run queues (K0b)
 *
 * Three FIFO run queues:
 *   SYSTEM      PROC_FLAG_SYSTEM user processes (the desktop) and kernel
 *               threads (K0b);
 *   FOREGROUND  apps in NX_CLASS_FOREGROUND, the default (K1);
 *   BACKGROUND  apps nxserver (or the app itself) moved to
 *               NX_CLASS_BACKGROUND (K1).
 * When SYSTEM and app work are both waiting, SYSTEM gets up to
 * SQ_SYSTEM_TURNS turns in a row, then one app turn. App turns go to
 * FOREGROUND up to SQ_FOREGROUND_TURNS in a row while BACKGROUND waits,
 * then one BACKGROUND turn. Under full load that is 9:2:1, and no class
 * can starve. Within a class it is round robin.
 *
 * The shares hold only when turns are equally long. An app whose turn a
 * SYSTEM wake-up cuts short (every desktop frame does) therefore goes back
 * to the front with sq_add_cut() and gets the rest of that turn, which is
 * not counted as another one.
 *
 * The queues link processes through process_t.next/prev. Callers hold
 * interrupts off (irq_save) around every call; nothing here allocates.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef NEOLYX_SCHED_QUEUE_H
#define NEOLYX_SCHED_QUEUE_H

#include "core/process.h"

/* Lower value = more urgent (used for wake-up preemption) */
typedef enum {
    SQ_CLASS_SYSTEM = 0,
    SQ_CLASS_FOREGROUND = 1,
    SQ_CLASS_BACKGROUND = 2,
    SQ_CLASS_COUNT
} sq_class_t;

/* SYSTEM turns in a row while app work waits (3 of every 4 turns) */
#define SQ_SYSTEM_TURNS      3
/* FOREGROUND turns in a row while BACKGROUND waits (2 of every 3 app turns) */
#define SQ_FOREGROUND_TURNS  2

/* process_t.priority per class (0 = highest); informational */
#define SQ_PRIORITY_SYSTEM      64
#define SQ_PRIORITY_FOREGROUND  112
#define SQ_PRIORITY_BACKGROUND  144

typedef struct {
    process_t *head[SQ_CLASS_COUNT];
    process_t *tail[SQ_CLASS_COUNT];
    uint32_t   system_streak;   /* SYSTEM picks in a row while app work waited */
    uint32_t   fg_streak;       /* FOREGROUND picks in a row while BACKGROUND waited */
    process_t *cut;             /* queued app that is owed the rest of its turn, or NULL */
} sched_queues_t;

/*
 * Class of a process: SYSTEM from its flags, otherwise from
 * process_t.sched_class (BACKGROUND when NX_CLASS_BACKGROUND, else
 * FOREGROUND). It must not change while the process is queued: remove it,
 * change sched_class, add it again (process_set_class does this).
 */
sq_class_t sq_class_of(const process_t *p);

/* process_t.priority value for a class */
uint32_t sq_priority_of(sq_class_t c);

/* Append p to its class queue. Returns 1 if added, 0 if already queued
 * or p is NULL. Does not change p->state. A FOREGROUND app that becomes
 * ready does not wait for a cut BACKGROUND turn: that app loses the rest
 * and goes to the end of its queue. */
int sq_add(sched_queues_t *q, process_t *p);

/* Put the running app p back after a SYSTEM wake-up cut its turn short: it
 * is the next app to run. For a SYSTEM process the same as sq_add. */
int sq_add_cut(sched_queues_t *q, process_t *p);

/* 1 if p, just returned by sq_pick and still queued, is to run only for the
 * rest of its cut turn; 0 if a full turn begins. */
int sq_is_cut(const sched_queues_t *q, const process_t *p);

/* Unlink p from its queue if queued (no-op otherwise). It is owed nothing
 * afterwards. */
void sq_remove(sched_queues_t *q, process_t *p);

/* 1 if p is in a queue. */
int sq_contains(const sched_queues_t *q, const process_t *p);

/* 1 if any process is queued. */
int sq_any(const sched_queues_t *q);

/* The process that should run next (still queued; the caller removes
 * it), or NULL when every queue is empty. Updates the turn counters. */
process_t *sq_pick(sched_queues_t *q);

/*
 * Charge a turn at a timer tick. Returns 1 when the turn is over; *left is
 * what remains, in ms.
 *
 * @ran is the CPU cycles since the turn began and @per_ms the cycles in one
 * ms. Ticks must not be counted when the cycles are known: a long syscall
 * runs with interrupts off, so a program making them sees few ticks, and the
 * ones it held back can all arrive at once in the next program's turn.
 * With @per_ms 0 (no usable counter) each call takes one ms off *left.
 */
static inline int sq_slice_charge(uint64_t *left, uint64_t slice_ms, uint64_t ran, uint64_t per_ms) {
    if (per_ms) {
        uint64_t used = ran / per_ms;
        *left = used >= slice_ms ? 0 : slice_ms - used;
    } else if (*left > 0) {
        (*left)--;
    }
    return *left == 0;
}

#endif /* NEOLYX_SCHED_QUEUE_H */
