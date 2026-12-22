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
#include "nxtls/roots.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    long last_errno;    /* errno (> 0) of the last failed system call, or 0 */
} nxh_neolyx;

/* Fill plat with the NeolyxOS functions; ctx stays owned by the caller
 * and must outlive every request that uses plat. */
void nxh_platform_neolyx(nxh_platform *plat, nxh_neolyx *ctx);

/* The root certificates on the image: the Mozilla list (owner decision
 * D5, config/root-store/README.md). Read-only for ordinary processes. */
#define NXH_ROOTS_PATH      "/System/Library/Keys/roots/mozilla-roots.pem"
#define NXH_ROOTS_FILE_MAX  (512u * 1024u)   /* a buffer that fits the file */
#define NXH_ROOTS_MAX       256u             /* an array that fits the roots */

/*
 * Read NXH_ROOTS_PATH into buf and parse it into certs. On success store
 * points at certs and NXH_OK is returned; buf and certs must stay alive
 * and unchanged as long as store is used. Fails closed: on any error
 * store is empty, which trusts no server.
 *   NXH_ERR_ARG       NULL pointer or no room in buf or certs
 *   NXH_ERR_NO_ROOTS  the file is missing, damaged or has no usable root
 *   NXH_ERR_IO        reading failed (ctx->last_errno)
 * report (may be NULL) counts loaded, skipped and dropped roots.
 */
int nxh_neolyx_load_roots(nxh_neolyx *ctx, uint8_t *buf, size_t buf_cap,
                          nxt_x509_cert *certs, size_t max_certs,
                          nxt_trust_store *store, nxt_roots_report *report);

#ifdef __cplusplus
}
#endif

#endif /* NXHTTP_NEOLYX_H */
