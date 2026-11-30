/*
 * NeolyxOS socket options, socket poll and DNS resolve syscalls
 *
 *   48  sock.setopt(fd, name, value)
 *   49  sock.poll(fds, count, timeout_ms)
 *  134  net.resolve(name, name_len, out, cap, timeout_ms)
 *
 * The networking part of the Beta ABI batch: docs/desktop/proposals/net.md,
 * "Beta ABI batch: socket semantics and DNS resolve". Types and limits
 * are in core/nx_sock.h. These handlers check and copy user memory; the
 * work is done by the TCP/IP stack (tcpip.c) and the resolver
 * (netinfra.c), which only ever see kernel copies.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>

#include "net/tcpip.h"
#include "net/netinfra.h"
#include "core/nx_sock.h"
#include "core/syscall.h"

extern void serial_puts(const char *s);

/* ============ sock.setopt (48) ============ */

int64_t sys_sock_setopt_impl(uint64_t fd, uint64_t name, uint64_t value,
                             uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (fd > 0x7FFFFFFFu || name > 0xFFFFFFFFu || value > 0xFFFFFFFFu) return -EINVAL;
    return socket_setopt((int)fd, (uint32_t)name, (uint32_t)value);
}

/* ============ sock.poll (49) ============ */

int64_t sys_sock_poll_impl(uint64_t ufds, uint64_t count, uint64_t timeout_ms,
                           uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    nx_sock_pollfd_t kfds[NX_POLL_MAX];

    if (count == 0 || count > NX_POLL_MAX) return -EINVAL;
    if (timeout_ms > NX_POLL_TIMEOUT_MAX_MS) return -EINVAL;

    size_t bytes = (size_t)count * sizeof(nx_sock_pollfd_t);
    if (syscall_validate_ptr((void *)ufds, bytes, 1) != 0) return -EFAULT;

    const nx_sock_pollfd_t *src = (const nx_sock_pollfd_t *)ufds;
    for (uint32_t i = 0; i < (uint32_t)count; i++) {
        kfds[i].fd = src[i].fd;
        kfds[i].events = src[i].events;
        kfds[i].revents = 0;
    }

    int r = socket_poll(kfds, (uint32_t)count, (uint32_t)timeout_ms);
    if (r < 0) return r;

    if (syscall_copy_to_user((void *)ufds, kfds, bytes) != 0) return -EFAULT;
    return r;
}

/* ============ net.resolve (134) ============ */

int64_t sys_net_resolve_impl(uint64_t uname, uint64_t name_len, uint64_t uout,
                             uint64_t cap, uint64_t timeout_ms) {
    char name[NX_RESOLVE_MAX_NAME + 2];
    ipv4_addr_t addrs[NX_RESOLVE_MAX_ADDRS];

    /* Argument checks first, then pointers, as the spec orders them */
    if (name_len < 1 || name_len > NX_RESOLVE_MAX_NAME + 1) return -EINVAL;
    if (cap < 1 || cap > NX_RESOLVE_MAX_ADDRS) return -EINVAL;
    if (timeout_ms < 1 || timeout_ms > NX_RESOLVE_TIMEOUT_MAX) return -EINVAL;
    if (syscall_validate_ptr((void *)uname, (size_t)name_len, 0) != 0) return -EFAULT;
    if (syscall_validate_ptr((void *)uout, (size_t)cap * 4u, 1) != 0) return -EFAULT;

    /* Copy the name before looking at it */
    const char *src = (const char *)uname;
    for (uint64_t i = 0; i < name_len; i++) name[i] = src[i];
    name[name_len] = '\0';
    if (name_len == NX_RESOLVE_MAX_NAME + 1 && name[name_len - 1] != '.') return -EINVAL;

    int r = dns_resolve_all(name, (uint32_t)name_len, addrs, (int)cap, (uint32_t)timeout_ms);
    if (r <= 0) return r == 0 ? -ENOENT : r;

    if (syscall_copy_to_user((void *)uout, addrs, (size_t)r * 4u) != 0) return -EFAULT;
    return r;
}
