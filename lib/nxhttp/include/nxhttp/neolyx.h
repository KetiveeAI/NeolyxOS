/*
 * nxhttp - the NeolyxOS platform: sockets, DNS, clock and randomness
 * through nxlibc's nxsys_* calls (docs/network/sockets-and-tls.md).
 *
 *   resolve   net.resolve (134), up to 8 IPv4 addresses
 *   connect   socket (40), sock.setopt (48) NONBLOCK_CONNECT, connect
 *             (44) -> -EINPROGRESS, sock.poll (49) for POLL_OUT/ERR,
 *             then connect again for the result
 *   send      sock.poll for POLL_OUT, then send (45); the socket's send
 *             timeout is 0, so send itself never waits
 *   recv      sock.poll for POLL_IN, then recv (46); the receive timeout
 *             is 0 (the default), so recv itself never waits
 *   clock_ms  time (3), milliseconds since boot
 *   unix_time rtc.unix (132)
 *   random    random.get (57) in pieces of at most 4096 bytes
 *
 * Calls 48, 49, 57 and 134 belong to the Beta ABI batch that waits for
 * the owner's sign-off; -ENOSYS from any of them is NXH_ERR_UNAVAILABLE.
 * The errno of the last failed call is kept in nxh_neolyx.last_errno for
 * the caller's log line.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXHTTP_NEOLYX_H
#define NXHTTP_NEOLYX_H

#include "nxhttp/http.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    long last_errno;    /* errno (> 0) of the last failed system call, or 0 */
} nxh_neolyx;

/* Fill plat with the NeolyxOS functions; ctx stays owned by the caller
 * and must outlive every request that uses plat. */
void nxh_platform_neolyx(nxh_platform *plat, nxh_neolyx *ctx);

#ifdef __cplusplus
}
#endif

#endif /* NXHTTP_NEOLYX_H */
