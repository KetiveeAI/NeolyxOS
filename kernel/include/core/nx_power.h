/*
 * NeolyxOS power ABI (public)
 *
 * Spec: docs/kernel/proposals/shutdown-flush.md, section 3
 * (approved by the owner 2026-12-07). Fixed-width types and no kernel
 * includes, so nxlibc and the desktop can use this header as is.
 *
 * Syscalls:
 *   100 reboot    int64_t reboot(uint32_t flags)
 *   101 shutdown  int64_t shutdown(uint32_t flags)
 *
 * Only a system process (started by the kernel with the system flag; today
 * the desktop) may call them; others get -EPERM. Both first put every
 * mounted volume on its disk (filesystem sync and drive cache flush). If
 * that fails and NX_POWER_FORCE is not set they return -EIO and nothing is
 * turned off. Unknown flag bits: -EINVAL. On success they do not return.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NX_POWER_H
#define NEOLYX_NX_POWER_H

#include <stdint.h>

#define NX_POWER_FORCE   0x1u   /* turn off / restart even if the flush failed */
#define NX_POWER_VALID   0x1u   /* every flag bit the calls accept */

#endif /* NEOLYX_NX_POWER_H */
