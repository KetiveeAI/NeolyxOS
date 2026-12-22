/*
 * nxhttp - NeolyxOS platform on nxlibc (see nxhttp/neolyx.h).
 *
 * Built with the nxlibc headers; links against libnxc.a (only the
 * nxsys_* wrappers in syscall.o are used).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <nx/sys.h>

#include "nxhttp/neolyx.h"

static long fail(void *ctx, long sys_rc, int err) {
    ((nxh_neolyx *)ctx)->last_errno = sys_rc < 0 ? -sys_rc : 0;
    return err;
}

/* Errno of a socket call to the closest nxh code. */
static int map_sock(long rc) {
    switch (-rc) {
    case ENOSYS:       return NXH_ERR_UNAVAILABLE;
    case ETIMEDOUT:    return NXH_ERR_TIMEOUT;
    case ECONNREFUSED:
    case ENETUNREACH:
    case EHOSTUNREACH: return NXH_ERR_CONNECT;
    default:           return NXH_ERR_IO;
    }
}

static uint32_t clamp_poll(uint32_t ms) {
    if (ms == 0) return 1;
    return ms > NXSYS_POLL_TIMEOUT_MAX_MS ? NXSYS_POLL_TIMEOUT_MAX_MS : ms;
}

static uint64_t nx_clock(void *ctx) { (void)ctx; return nxsys_time(); }

static int64_t nx_unix(void *ctx) { (void)ctx; return (int64_t)nxsys_rtc_unix(); }

static int nx_random(void *ctx, uint8_t *out, size_t len) {
    while (len > 0) {
        size_t n = len > NXSYS_RANDOM_MAX ? NXSYS_RANDOM_MAX : len;
        long r = nxsys_random_get(out, n, 0);
        if (r != (long)n) { fail(ctx, r, NXH_ERR_RANDOM); return -1; }
        out += n;
        len -= n;
    }
    return 0;
}

static long nx_resolve(void *ctx, const char *host, uint8_t (*out)[4], uint32_t cap,
                       uint32_t timeout_ms) {
    size_t len = 0;
    while (host[len] && len <= NXSYS_RESOLVE_MAX_NAME) len++;
    if (len == 0 || len > NXSYS_RESOLVE_MAX_NAME) return NXH_ERR_RESOLVE;
    if (cap > NXSYS_RESOLVE_MAX_ADDRS) cap = NXSYS_RESOLVE_MAX_ADDRS;
    if (cap == 0) return NXH_ERR_ARG;
    if (timeout_ms == 0) timeout_ms = 1;
    if (timeout_ms > NXSYS_RESOLVE_TIMEOUT_MAX) timeout_ms = NXSYS_RESOLVE_TIMEOUT_MAX;
    long r = nxsys_net_resolve(host, (uint32_t)len, out, cap, timeout_ms);
    if (r > 0 && (uint32_t)r <= cap) return r;
    if (r >= 0) return fail(ctx, 0, NXH_ERR_RESOLVE);
    switch (-r) {
    case ENOSYS:    return fail(ctx, r, NXH_ERR_UNAVAILABLE);
    case ETIMEDOUT: return fail(ctx, r, NXH_ERR_TIMEOUT);
    default:        return fail(ctx, r, NXH_ERR_RESOLVE);   /* ENOENT, EIO, ENETUNREACH, EINVAL */
    }
}

/* Wait up to timeout_ms for events on fd. 1 ready, 0 timed out, < 0 nxh error. */
static long wait_fd(void *ctx, long fd, uint16_t events, uint32_t timeout_ms, uint16_t *revents) {
    nxsys_sock_pollfd_t p;
    p.fd = (int32_t)fd;
    p.events = events;
    p.revents = 0;
    long r = nxsys_sock_poll(&p, 1, clamp_poll(timeout_ms));
    if (r < 0) return fail(ctx, r, map_sock(r));
    *revents = p.revents;
    return r > 0 ? 1 : 0;
}

static long nx_connect(void *ctx, const uint8_t addr[4], uint16_t port, uint32_t timeout_ms) {
    uint64_t deadline = nxsys_time() + timeout_ms;
    long fd = nxsys_socket(NXSYS_SOCK_STREAM, 0);
    if (fd < 0) return fail(ctx, fd, map_sock(fd));

    long r = nxsys_sock_setopt((int)fd, NXSYS_SO_NONBLOCK_CONNECT, 1);
    if (r >= 0) r = nxsys_sock_setopt((int)fd, NXSYS_SO_SEND_TIMEOUT_MS, 0);
    if (r >= 0) r = nxsys_sock_setopt((int)fd, NXSYS_SO_RECV_TIMEOUT_MS, 0);
    if (r >= 0) r = nxsys_sock_setopt((int)fd, NXSYS_SO_CONNECT_TIMEOUT_MS,
                                      timeout_ms == 0 ? 1 :
                                      timeout_ms > NXSYS_SO_TIMEOUT_MAX_MS ? NXSYS_SO_TIMEOUT_MAX_MS : timeout_ms);
    if (r < 0) { nxsys_closesock((int)fd); return fail(ctx, r, map_sock(r)); }

    nxsys_sockaddr_in_t a;
    uint8_t *z = (uint8_t *)&a;
    for (size_t i = 0; i < sizeof(a); i++) z[i] = 0;
    a.family = NXSYS_AF_INET;
    a.port = (uint16_t)((port >> 8) | (port << 8));
    for (int i = 0; i < 4; i++) a.addr[i] = addr[i];

    r = nxsys_connect((int)fd, &a);
    while (r == -EINPROGRESS || r == -EALREADY) {
        uint64_t now = nxsys_time();
        if (now >= deadline) { nxsys_closesock((int)fd); return fail(ctx, -ETIMEDOUT, NXH_ERR_TIMEOUT); }
        uint16_t rev = 0;
        long w = wait_fd(ctx, fd, NXSYS_POLL_OUT, (uint32_t)(deadline - now), &rev);
        if (w < 0) { nxsys_closesock((int)fd); return w; }
        if (w == 0) continue;               /* loop re-checks the deadline */
        r = nxsys_connect((int)fd, &a);      /* 0, -EALREADY or the failure */
    }
    if (r == -EISCONN) r = 0;
    if (r < 0) { nxsys_closesock((int)fd); return fail(ctx, r, map_sock(r)); }
    return fd;
}

static long nx_send(void *ctx, long sock, const uint8_t *data, size_t len, uint32_t timeout_ms) {
    uint64_t deadline = nxsys_time() + timeout_ms;
    for (;;) {
        uint64_t now = nxsys_time();
        if (now >= deadline) return fail(ctx, -ETIMEDOUT, NXH_ERR_TIMEOUT);
        uint16_t rev = 0;
        long w = wait_fd(ctx, sock, NXSYS_POLL_OUT, (uint32_t)(deadline - now), &rev);
        if (w < 0) return w;
        if (w == 0) continue;
        long r = nxsys_send((int)sock, data, len);
        if (r > 0) return r;
        if (r == -EAGAIN) continue;
        if (r == 0) return fail(ctx, 0, NXH_ERR_IO);
        return fail(ctx, r, map_sock(r));
    }
}

static long nx_recv(void *ctx, long sock, uint8_t *buf, size_t cap, uint32_t timeout_ms) {
    uint64_t deadline = nxsys_time() + timeout_ms;
    for (;;) {
        uint64_t now = nxsys_time();
        if (now >= deadline) return fail(ctx, -ETIMEDOUT, NXH_ERR_TIMEOUT);
        uint16_t rev = 0;
        long w = wait_fd(ctx, sock, NXSYS_POLL_IN, (uint32_t)(deadline - now), &rev);
        if (w < 0) return w;
        if (w == 0) continue;
        long r = nxsys_recv((int)sock, buf, cap);
        if (r >= 0) return r;                /* bytes, or 0 at the end of the stream */
        if (r == -EAGAIN) continue;
        return fail(ctx, r, map_sock(r));
    }
}

static void nx_close(void *ctx, long sock) {
    (void)ctx;
    (void)nxsys_closesock((int)sock);
}

void nxh_platform_neolyx(nxh_platform *plat, nxh_neolyx *ctx) {
    if (!plat || !ctx) return;
    ctx->last_errno = 0;
    plat->ctx = ctx;
    plat->resolve = nx_resolve;
    plat->connect = nx_connect;
    plat->send = nx_send;
    plat->recv = nx_recv;
    plat->close = nx_close;
    plat->clock_ms = nx_clock;
    plat->unix_time = nx_unix;
    plat->random = nx_random;
}

/* ============ Root certificates ============ */

int nxh_neolyx_load_roots(nxh_neolyx *ctx, uint8_t *buf, size_t buf_cap,
                          nxt_x509_cert *certs, size_t max_certs,
                          nxt_trust_store *store, nxt_roots_report *report) {
    if (report) report->loaded = report->skipped = report->dropped = 0;
    if (report) report->first_error = 0;
    if (!store) return NXH_ERR_ARG;
    store->anchors = 0;
    store->count = 0;
    if (!ctx || !buf || !certs || buf_cap == 0 || max_certs == 0) return NXH_ERR_ARG;
    ctx->last_errno = 0;

    long fd = nxsys_open(NXH_ROOTS_PATH, NXSYS_O_RDONLY, 0);
    if (fd < 0) {
        ctx->last_errno = nxsys_file_errno(fd, NXSYS_OPEN);
        return NXH_ERR_NO_ROOTS;
    }
    size_t len = 0;
    int rc = NXH_OK;
    for (;;) {
        /* A full buffer means the file may go on: never use part of it */
        if (len == buf_cap) { rc = NXH_ERR_ARG; break; }
        long r = nxsys_read((int)fd, buf + len, buf_cap - len);
        if (r == 0) break;
        if (r < 0 || (size_t)r > buf_cap - len) {
            ctx->last_errno = r < 0 ? nxsys_file_errno(r, NXSYS_READ) : 0;
            rc = NXH_ERR_IO;
            break;
        }
        len += (size_t)r;
    }
    (void)nxsys_close((int)fd);
    if (rc != NXH_OK) return rc;

    int n = nxt_roots_load(buf, len, certs, max_certs, report);
    if (n <= 0) return NXH_ERR_NO_ROOTS;
    store->anchors = certs;
    store->count = (size_t)n;
    return NXH_OK;
}
