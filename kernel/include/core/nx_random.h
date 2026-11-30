/*
 * NeolyxOS kernel randomness ABI (public)
 *
 *   57 random.get   int64_t random_get(void *buf, uint64_t len, uint32_t flags)
 *
 * Fills buf[0..len) with bytes from the kernel CSPRNG and returns len.
 * There are no short reads. Errors: -EINVAL (len 0 or above
 * NX_RANDOM_MAX, unknown flag), -EFAULT (buf not writable), -EAGAIN (not
 * seeded yet and NX_RANDOM_NONBLOCK set).
 *
 * Spec: docs/kernel/proposals/random.md (Beta ABI batch, needs the
 * owner's sign-off before code that uses it merges). Check
 * NX_ABI_FLAG_RANDOM in abi.query before calling.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NX_RANDOM_H
#define NEOLYX_NX_RANDOM_H

#define NX_ABI_FLAG_RANDOM   0x0200u   /* random.get (57) is available */
#define NX_RANDOM_MAX        4096u     /* largest len per call */
#define NX_RANDOM_NONBLOCK   0x1u      /* -EAGAIN instead of waiting for the seed */

#endif /* NEOLYX_NX_RANDOM_H */
