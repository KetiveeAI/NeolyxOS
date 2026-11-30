/*
 * NeolyxOS kernel CSPRNG (kernel-internal API, not ABI)
 *
 * See kernel/src/security/random.c and docs/kernel/proposals/random.md.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_SECURITY_RANDOM_H
#define NEOLYX_SECURITY_RANDOM_H

#include <stddef.h>
#include <stdint.h>

/* Event sources for random_add_event (mixed, never credited) */
#define RANDOM_SRC_NET_RX     1u
#define RANDOM_SRC_KEYBOARD   2u
#define RANDOM_SRC_MOUSE      3u
#define RANDOM_SRC_DISK       4u

/* Seed the generator. Called once during boot, before the first user
 * process. Returns 0 when seeded, -EAGAIN when it ran out of its boot
 * budget first (seeding then continues on demand). */
int random_init(void);

/* Fill buf with len bytes. 0 on success, -EAGAIN before seeding,
 * -EINVAL for a NULL buffer. Never returns partial output. */
int random_get_bytes(void *buf, size_t len);

/* Like random_get_bytes, but collects entropy until seeded first
 * (bounded; returns -EAGAIN if the sources produce nothing usable). */
int random_get_bytes_wait(void *buf, size_t len);

/* Cheap and interrupt-safe: queue a value to be mixed at the next request */
void random_add_event(uint32_t source, uint64_t value);

int random_is_seeded(void);

#endif /* NEOLYX_SECURITY_RANDOM_H */
