/*
 * NeolyxOS Socket ABI (public)
 *
 * Shared by the kernel and userspace for the socket syscalls:
 *
 *   40 socket      int socket(int type, int protocol)
 *   41 bind        int bind(int fd, const nx_sockaddr_in_t *addr)
 *   44 connect     int connect(int fd, const nx_sockaddr_in_t *addr)
 *   45 send        long send(int fd, const void *buf, size_t len)
 *   46 recv        long recv(int fd, void *buf, size_t len)
 *   47 closesock   int closesock(int fd)
 *   48 sock.setopt int sock_setopt(int fd, uint32_t name, uint32_t value)
 *   49 sock.poll   int sock_poll(nx_sock_pollfd_t *fds, uint32_t count,
 *                                uint32_t timeout_ms)
 *  134 net.resolve int net_resolve(const char *name, uint32_t name_len,
 *                                  uint8_t (*out)[4], uint32_t cap,
 *                                  uint32_t timeout_ms)
 *
 * 48, 49 and 134 are the networking part of the Beta ABI batch
 * (docs/desktop/proposals/net.md, "Beta ABI batch: socket semantics and
 * DNS resolve"). They need the owner's sign-off before code that uses
 * them merges (docs/kernel/syscall-registry.md, rule 8). Programs check
 * NX_ABI_FLAG_NET (core/nx_net.h) in abi.query and treat -ENOSYS from
 * 48, 49 and 134 as "not available".
 *
 * Errors are negative errno values from core/syscall.h; the socket ones
 * are -ECONNREFUSED, -ECONNRESET, -ETIMEDOUT, -ENETUNREACH,
 * -EHOSTUNREACH, -EISCONN, -ENOTCONN, -EADDRINUSE, -EINPROGRESS and
 * -EALREADY.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NX_SOCK_H
#define NEOLYX_NX_SOCK_H

#include <stdint.h>

#ifdef __cplusplus
#define NX_SOCK_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define NX_SOCK_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

#define NX_AF_INET        2
#define NX_SOCK_STREAM    1      /* TCP */
#define NX_SOCK_DGRAM     2      /* UDP */

/* IPv4 socket address, 16 bytes. Port and address in network byte order. */
typedef struct {
    uint16_t family;             /* NX_AF_INET */
    uint16_t port;               /* network byte order */
    uint8_t  addr[4];            /* network byte order */
    uint8_t  zero[8];            /* must be zero */
} nx_sockaddr_in_t;

NX_SOCK_STATIC_ASSERT(sizeof(nx_sockaddr_in_t) == 16, "nx_sockaddr_in_t is 16 bytes");

/* ---- sock.setopt (48) names. Values are uint32_t, passed by value. ---- */

#define NX_SO_CONNECT_TIMEOUT_MS  1   /* default 16000, range 1..120000 */
#define NX_SO_SEND_TIMEOUT_MS     2   /* default 5000,  range 0..120000 */
#define NX_SO_RECV_TIMEOUT_MS     3   /* default 0 (never block), range 0..120000 */
/*
 * Addition to the batch proposal (needs the same sign-off):
 * NX_SO_NONBLOCK_CONNECT, value 0 or 1, default 0. With 1, a TCP connect
 * sends the SYN and returns -EINPROGRESS at once. sock.poll then reports
 * NX_POLL_OUT when the handshake finished or NX_POLL_ERR when it failed,
 * and calling connect again with the same address returns the outcome:
 * 0 (connected; later calls give -EISCONN), -EALREADY (still in
 * progress), or the failure (-ECONNREFUSED, -ETIMEDOUT, ...). The connect
 * timeout still applies.
 */
#define NX_SO_NONBLOCK_CONNECT    4

#define NX_SO_TIMEOUT_MAX_MS      120000u
#define NX_SO_CONNECT_TIMEOUT_DEFAULT_MS 16000u
#define NX_SO_SEND_TIMEOUT_DEFAULT_MS    5000u

/* ---- sock.poll (49) ---- */

#define NX_POLL_IN    0x0001     /* data, end of stream, or an error to read */
#define NX_POLL_OUT   0x0002     /* connected and the send buffer has room */
#define NX_POLL_ERR   0x0004     /* reset, refused, timed out or bad fd (revents only) */
#define NX_POLL_HUP   0x0008     /* peer closed its side (revents only) */
#define NX_POLL_MAX   16         /* entries per call */
#define NX_POLL_TIMEOUT_MAX_MS 120000u

typedef struct {
    int32_t  fd;
    uint16_t events;             /* NX_POLL_IN | NX_POLL_OUT */
    uint16_t revents;            /* written by the kernel */
} nx_sock_pollfd_t;

NX_SOCK_STATIC_ASSERT(sizeof(nx_sock_pollfd_t) == 8, "nx_sock_pollfd_t is 8 bytes");

/* ---- net.resolve (134) ---- */

#define NX_RESOLVE_MAX_NAME     253
#define NX_RESOLVE_MAX_ADDRS    8
#define NX_RESOLVE_TIMEOUT_MAX  30000u

/* ---- Limits (not ABI; may grow) ---- */

#define NX_SOCK_TCP_RX_BUFFER   32768u   /* receive buffer and largest window */
#define NX_SOCK_TCP_TX_BUFFER   16384u

#endif /* NEOLYX_NX_SOCK_H */
