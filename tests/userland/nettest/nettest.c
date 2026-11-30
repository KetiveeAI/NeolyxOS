/*
 * NeolyxOS nettest - end-to-end network test over the socket syscalls
 *
 * Runs in the QEMU setup of boot_test.sh / scripts/qemu_run.sh (e1000 on
 * "-netdev user"): QEMU's NAT puts the DNS proxy at 10.0.2.3 and the host
 * at 10.0.2.2. It covers the socket calls (40-47), the Beta ABI batch
 * calls sock.setopt (48), sock.poll (49) and net.resolve (134), see
 * kernel/include/core/nx_sock.h, and the checks listed in
 * docs/desktop/proposals/net.md ("Tests (QEMU)").
 *
 *   0. Status: abi.query reports ABI 1.4 with NX_ABI_FLAG_NET, and
 *      net.if_list (133) shows eth0 connected (waits up to 20 s for DHCP).
 *   1. net.resolve input checks: empty, too long, bad labels, cap and
 *      timeout out of range, unmapped pointers.
 *   2. net.resolve answers: a literal and localhost without a query,
 *      example.com through 10.0.2.3, the second lookup from the cache,
 *      and a name that does not exist (INFO only: some networks rewrite
 *      NXDOMAIN).
 *   3. sock.setopt checks and socket errors: refused (10.0.2.2:1 ->
 *      -ECONNREFUSED), an unused address on the subnet (-EHOSTUNREACH),
 *      send/recv before connect (-ENOTCONN), close twice (-EBADF).
 *   4. With a web server on the host at 10.0.2.2:8080 (SKIP otherwise):
 *      GET /; recv with a 500 ms timeout on an idle connection returns
 *      -EAGAIN after 450-700 ms; sock.poll reports NX_POLL_IN when the
 *      reply arrives and NX_POLL_ERR for a bad fd in the same set;
 *      12 concurrent non-blocking connects and GETs, multiplexed with
 *      sock.poll.
 *   5. Internet: GET http://example.com/ (address from net.resolve), then
 *      6 concurrent GETs to it.
 *
 * Results go to the serial log as "[NETTEST] PASS/FAIL/SKIP/INFO ...",
 * ending with "[NETTEST] RESULT: PASS" when every required check passed.
 * "nettest A.B.C.D" uses that address for the internet checks when DNS
 * is filtered. Exit code 0 on PASS, 1 on FAIL.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include "nx_abi.h"     /* kernel/include/core: abi.query result */
#include "nx_net.h"     /* kernel/include/core: net.if_list (ABI 1.4) */
#include "nx_sock.h"    /* kernel/include/core: socket ABI, setopt, poll, resolve */

/* ============ Syscalls (numbers from kernel/include/core/syscall.h) ============ */

#define SYS_ABI_QUERY   0
#define SYS_EXIT        1
#define SYS_SLEEP       2
#define SYS_TIME        3
#define SYS_SOCKET      40
#define SYS_CONNECT     44
#define SYS_SEND        45
#define SYS_RECV        46
#define SYS_CLOSESOCK   47
#define SYS_SOCK_SETOPT 48
#define SYS_SOCK_POLL   49
#define SYS_DEBUG_PRINT 127
#define SYS_NET_IF_LIST 133
#define SYS_NET_RESOLVE 134

#define EBADF           9
#define EAGAIN          11
#define EFAULT          14
#define EINVAL          22
#define ENOSYS          38
#define ENETUNREACH     101
#define ENOTCONN        107
#define ETIMEDOUT       110
#define ECONNREFUSED    111
#define EHOSTUNREACH    113
#define EALREADY        114
#define EINPROGRESS     115
#define ENOENT          2
#define EISCONN         106

static inline int64_t sc1(int64_t num, int64_t a1) {
    int64_t ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(num), "D"(a1) : "rcx", "r11", "memory");
    return ret;
}

static inline int64_t sc2(int64_t num, int64_t a1, int64_t a2) {
    int64_t ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(num), "D"(a1), "S"(a2)
                     : "rcx", "r11", "memory");
    return ret;
}

static inline int64_t sc3(int64_t num, int64_t a1, int64_t a2, int64_t a3) {
    int64_t ret;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(num), "D"(a1), "S"(a2), "d"(a3)
                     : "rcx", "r11", "memory");
    return ret;
}

static inline int64_t sc5(int64_t num, int64_t a1, int64_t a2, int64_t a3, int64_t a4,
                          int64_t a5) {
    int64_t ret;
    register int64_t r10 __asm__("r10") = a4;
    register int64_t r8 __asm__("r8") = a5;
    __asm__ volatile("syscall" : "=a"(ret) : "a"(num), "D"(a1), "S"(a2), "d"(a3),
                     "r"(r10), "r"(r8) : "rcx", "r11", "memory");
    return ret;
}

/* ============ Output ============ */

static char g_line[240];
static int g_len;

static void out_str(const char *s) {
    while (*s && g_len < (int)sizeof(g_line) - 1) g_line[g_len++] = *s++;
}

static void out_sdec(int64_t v) {
    char buf[22];
    int i = 21;
    int neg = v < 0;
    uint64_t u = neg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
    buf[i] = '\0';
    if (u == 0) buf[--i] = '0';
    while (u > 0 && i > 1) { buf[--i] = (char)('0' + u % 10); u /= 10; }
    if (neg) buf[--i] = '-';
    out_str(&buf[i]);
}

static void out_ip(const uint8_t ip[4]) {
    for (int i = 0; i < 4; i++) {
        if (i) out_str(".");
        out_sdec(ip[i]);
    }
}

static void flush(void) {
    if (g_len == 0 || g_line[g_len - 1] != '\n') {
        if (g_len < (int)sizeof(g_line) - 1) g_line[g_len++] = '\n';
    }
    g_line[g_len] = '\0';
    sc1(SYS_DEBUG_PRINT, (int64_t)g_line);
    g_len = 0;
}

static int g_required_fail;

/* One result line. required: a FAIL here fails the whole run. */
static void result(int ok, int required, const char *what) {
    out_str(ok ? "[NETTEST] PASS " : "[NETTEST] FAIL ");
    out_str(what);
    flush();
    if (!ok && required) g_required_fail = 1;
}

static void finish(int code) {
    sc1(SYS_EXIT, code);
    for (;;) { __asm__ volatile("pause"); }
}

static uint64_t now_ms(void) {
    return (uint64_t)sc1(SYS_TIME, 0);
}

static void sleep_ms(uint32_t ms) {
    sc1(SYS_SLEEP, ms);
}

static int str_len(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}

static int starts_with(const char *s, const char *p) {
    while (*p) { if (*s++ != *p++) return 0; }
    return 1;
}

static void make_addr(nx_sockaddr_in_t *a, const uint8_t ip[4], uint16_t port) {
    uint8_t *p = (uint8_t *)a;
    for (uint32_t i = 0; i < sizeof(*a); i++) p[i] = 0;
    a->family = NX_AF_INET;
    a->port = (uint16_t)((port >> 8) | (port << 8));
    for (int i = 0; i < 4; i++) a->addr[i] = ip[i];
}

static int64_t resolve(const char *name, uint8_t (*out)[4], uint32_t cap, uint32_t timeout) {
    return sc5(SYS_NET_RESOLVE, (int64_t)name, str_len(name), (int64_t)out, cap, timeout);
}

static const uint8_t QEMU_HOST[4] = { 10, 0, 2, 2 };

/* ============ Interface status (net.if_list) ============ */

static const char *state_name(uint8_t st) {
    switch (st) {
        case NX_NET_STATE_DISABLED:    return "disabled";
        case NX_NET_STATE_NO_LINK:     return "no link";
        case NX_NET_STATE_CONFIGURING: return "configuring";
        case NX_NET_STATE_CONNECTED:   return "connected";
        default:                       return "error";
    }
}

/* Lists interfaces; returns 1 when an Ethernet interface is connected
 * with an address, a gateway and at least one DNS server. */
static int check_if_list(void) {
    nx_abi_info_t abi;
    uint8_t *z = (uint8_t *)&abi;
    for (uint32_t i = 0; i < sizeof(abi); i++) z[i] = 0;
    int64_t r = sc1(SYS_ABI_QUERY, (int64_t)&abi);
    if (r != 0 || abi.major != 1 || abi.minor < 4 || !(abi.flags & NX_ABI_FLAG_NET)) {
        out_str("[NETTEST] FAIL abi: need 1.4 with NX_ABI_FLAG_NET (got ");
        out_sdec(abi.major); out_str("."); out_sdec(abi.minor);
        out_str(" flags "); out_sdec(abi.flags); out_str(")");
        flush();
        return 0;
    }

    static nx_net_if_info_t info[NX_NET_IF_MAX];
    int64_t bad = sc3(SYS_NET_IF_LIST, (int64_t)info, NX_NET_IF_MAX, 8);
    int64_t total = sc3(SYS_NET_IF_LIST, 0, 0, sizeof(nx_net_if_info_t));
    r = sc3(SYS_NET_IF_LIST, (int64_t)info, NX_NET_IF_MAX, sizeof(nx_net_if_info_t));
    if (bad != -EINVAL || r < 0 || total != r) {
        out_str("[NETTEST] FAIL if_list (bad size -> "); out_sdec(bad);
        out_str(", count -> "); out_sdec(total); out_str(", list -> "); out_sdec(r); out_str(")");
        flush();
        return 0;
    }

    int ok = 0;
    for (int64_t i = 0; i < r && i < (int64_t)NX_NET_IF_MAX; i++) {
        const nx_net_if_info_t *f = &info[i];
        char name[17];
        for (int k = 0; k < 16; k++) name[k] = f->name[k];
        name[16] = '\0';
        out_str("[NETTEST] if "); out_str(name); out_str(": ");
        out_str(state_name(f->state));
        out_str(f->primary ? ", primary" : "");
        out_str(", "); out_ip(f->addr); out_str(" gw "); out_ip(f->gateway);
        out_str(" dns "); out_sdec(f->dns_count);
        out_str(", "); out_sdec(f->speed_mbps); out_str(" Mb/s");
        flush();
        if (f->kind == NX_NET_IF_ETHERNET && f->state == NX_NET_STATE_CONNECTED && f->primary &&
            f->addr[0] != 0 && f->gateway[0] != 0 && f->dns_count > 0) ok = 1;
    }
    result(ok, 1, ok ? "if_list: Ethernet connected and primary"
                     : "if_list: no connected primary Ethernet interface");
    return ok;
}

/* ============ 1-2. net.resolve ============ */

static void expect_code(int64_t got, int64_t want, const char *what) {
    out_str(got == want ? "[NETTEST] PASS " : "[NETTEST] FAIL ");
    out_str(what); out_str(" -> "); out_sdec(got);
    if (got != want) { out_str(" (want "); out_sdec(want); out_str(")"); }
    flush();
    if (got != want) g_required_fail = 1;
}

static void check_resolve_inputs(void) {
    static uint8_t out[NX_RESOLVE_MAX_ADDRS][4];
    static char longname[300];
    /* 254 bytes without a trailing dot: too long */
    for (int i = 0; i < 254; i++) longname[i] = (i % 10 == 9) ? '.' : 'a';
    longname[254] = '\0';

    expect_code(sc5(SYS_NET_RESOLVE, (int64_t)"x.com", 0, (int64_t)out, 1, 1000), -EINVAL,
                "resolve: empty name");
    expect_code(sc5(SYS_NET_RESOLVE, (int64_t)longname, 254, (int64_t)out, 1, 1000), -EINVAL,
                "resolve: 254-byte name");
    expect_code(resolve("bad_label.com", out, 1, 1000), -EINVAL, "resolve: '_' in a label");
    expect_code(resolve("-lead.com", out, 1, 1000), -EINVAL, "resolve: label starts with '-'");
    expect_code(resolve("a..b", out, 1, 1000), -EINVAL, "resolve: empty label");
    expect_code(resolve("example.com", out, 0, 1000), -EINVAL, "resolve: cap 0");
    expect_code(resolve("example.com", out, 9, 1000), -EINVAL, "resolve: cap 9");
    expect_code(resolve("example.com", out, 1, 0), -EINVAL, "resolve: timeout 0");
    expect_code(resolve("example.com", out, 1, 30001), -EINVAL, "resolve: timeout 30001");
    expect_code(sc5(SYS_NET_RESOLVE, 0x10, 11, (int64_t)out, 1, 1000), -EFAULT,
                "resolve: unmapped name");
    expect_code(resolve("example.com", (uint8_t (*)[4])0x10, 1, 1000), -EFAULT,
                "resolve: unmapped output");
}

/* Returns 1 and the first address when example.com resolved */
static int check_resolve_answers(const char *name, uint8_t first[4]) {
    static uint8_t out[NX_RESOLVE_MAX_ADDRS][4];

    int64_t r = resolve("10.0.2.2", out, 1, 1000);
    result(r == 1 && out[0][0] == 10 && out[0][3] == 2, 1, "resolve: literal 10.0.2.2");
    r = resolve("LocalHost.", out, 2, 1000);
    result(r == 1 && out[0][0] == 127 && out[0][3] == 1, 1, "resolve: localhost");

    uint64_t t0 = now_ms();
    r = resolve(name, out, NX_RESOLVE_MAX_ADDRS, 5000);
    uint64_t t1 = now_ms();
    int ok = r >= 1;
    out_str(ok ? "[NETTEST] PASS resolve " : "[NETTEST] FAIL resolve ");
    out_str(name);
    if (ok) {
        out_str(" -> "); out_sdec(r); out_str(" address(es), first "); out_ip(out[0]);
        for (int i = 0; i < 4; i++) first[i] = out[0][i];
    } else {
        out_str(" (error "); out_sdec(r); out_str(")");
    }
    out_str(", "); out_sdec((int64_t)(t1 - t0)); out_str(" ms");
    flush();
    if (!ok) { g_required_fail = 1; return 0; }

    t0 = now_ms();
    int64_t r2 = resolve(name, out, 1, 5000);
    t1 = now_ms();
    out_str((r2 == 1 && t1 - t0 < 50) ? "[NETTEST] PASS " : "[NETTEST] FAIL ");
    out_str("resolve: second lookup from the cache in "); out_sdec((int64_t)(t1 - t0));
    out_str(" ms");
    flush();
    if (!(r2 == 1 && t1 - t0 < 50)) g_required_fail = 1;

    r = resolve("nxtest-no-such-name.invalid", out, 1, 5000);
    out_str("[NETTEST] INFO resolve: nonexistent name -> "); out_sdec(r);
    out_str(r == -ENOENT ? " (ENOENT as expected)" : " (network rewrites NXDOMAIN?)");
    flush();
    return 1;
}

/* ============ 3. setopt and socket errors ============ */

static void check_socket_errors(void) {
    nx_sockaddr_in_t a;
    int64_t fd = sc2(SYS_SOCKET, NX_SOCK_STREAM, 0);
    if (fd < 0) { result(0, 1, "socket()"); return; }

    expect_code(sc3(SYS_SOCK_SETOPT, fd, 99, 1), -EINVAL, "setopt: unknown name");
    expect_code(sc3(SYS_SOCK_SETOPT, fd, NX_SO_CONNECT_TIMEOUT_MS, 0), -EINVAL,
                "setopt: connect timeout 0");
    expect_code(sc3(SYS_SOCK_SETOPT, fd, NX_SO_RECV_TIMEOUT_MS, 120001), -EINVAL,
                "setopt: recv timeout 120001");
    expect_code(sc3(SYS_SOCK_SETOPT, fd, NX_SO_NONBLOCK_CONNECT, 2), -EINVAL,
                "setopt: nonblock 2");
    expect_code(sc3(SYS_SOCK_SETOPT, 7777777, NX_SO_RECV_TIMEOUT_MS, 1), -EBADF,
                "setopt: bad fd");
    expect_code(sc3(SYS_SOCK_SETOPT, fd, NX_SO_SEND_TIMEOUT_MS, 0), 0, "setopt: send timeout 0");

    static char buf[16];
    expect_code(sc3(SYS_SEND, fd, (int64_t)"x", 1), -ENOTCONN, "send before connect");
    expect_code(sc3(SYS_RECV, fd, (int64_t)buf, sizeof(buf)), -ENOTCONN, "recv before connect");

    make_addr(&a, QEMU_HOST, 1);
    expect_code(sc2(SYS_CONNECT, fd, (int64_t)&a), -ECONNREFUSED, "connect 10.0.2.2:1 (closed port)");
    expect_code(sc3(SYS_RECV, fd, (int64_t)buf, sizeof(buf)), -ECONNREFUSED,
                "recv after refused connect");
    expect_code(sc1(SYS_CLOSESOCK, fd), 0, "closesock");
    expect_code(sc1(SYS_CLOSESOCK, fd), -EBADF, "closesock twice");

    /* Nothing answers ARP for 10.0.2.77 on QEMU's network */
    static const uint8_t unused[4] = { 10, 0, 2, 77 };
    fd = sc2(SYS_SOCKET, NX_SOCK_STREAM, 0);
    make_addr(&a, unused, 80);
    uint64_t t0 = now_ms();
    int64_t r = sc2(SYS_CONNECT, fd, (int64_t)&a);
    uint64_t t1 = now_ms();
    out_str(r == -EHOSTUNREACH ? "[NETTEST] PASS " : "[NETTEST] FAIL ");
    out_str("connect 10.0.2.77:80 (no such host) -> "); out_sdec(r);
    out_str(" in "); out_sdec((int64_t)(t1 - t0)); out_str(" ms");
    flush();
    if (r != -EHOSTUNREACH) g_required_fail = 1;
    sc1(SYS_CLOSESOCK, fd);
}

/* ============ HTTP over many sockets with sock.poll ============ */

#define MAX_CONNS 16

typedef struct {
    int64_t fd;
    int state;          /* 0 connecting, 1 reading, 2 done, -1 failed */
    int64_t bytes;
    int64_t err;
    char status[48];
    int slen;           /* >= 0 while reading the status line, < 0 when done */
} conn_t;

static int build_request(char *req, int cap, const char *host, const char *path) {
    int n = 0;
    const char *parts[] = { "GET ", path, " HTTP/1.1\r\nHost: ", host,
                            "\r\nUser-Agent: NeolyxOS-nettest\r\nConnection: close\r\n\r\n", 0 };
    for (int i = 0; parts[i]; i++) {
        for (const char *p = parts[i]; *p && n < cap - 1; p++) req[n++] = *p;
    }
    req[n] = '\0';
    return n;
}

static void conn_take(conn_t *c, const char *buf, int64_t got) {
    for (int64_t i = 0; i < got && c->slen >= 0; i++) {
        if (buf[i] == '\r' || buf[i] == '\n') { c->status[c->slen] = '\0'; c->slen = -1; break; }
        if (c->slen < (int)sizeof(c->status) - 1) c->status[c->slen++] = buf[i];
    }
    c->bytes += got;
}

/* Send the whole request (small: always fits the 16 KB send buffer) */
static int64_t conn_send(conn_t *c, const char *req, int n) {
    int64_t sent = 0;
    while (sent < n) {
        int64_t r = sc3(SYS_SEND, c->fd, (int64_t)(req + sent), n - sent);
        if (r < 0) return r;
        sent += r;
    }
    return 0;
}

/*
 * n concurrent GET / requests to ip:port, all started with non-blocking
 * connects and driven by sock.poll. Returns how many got a "200" status
 * and ended cleanly (recv 0); *ms gets the wall time.
 */
static int http_many(const uint8_t ip[4], uint16_t port, const char *host, int n,
                     uint64_t *ms, int64_t *bytes_total) {
    static conn_t c[MAX_CONNS];
    static char req[256];
    static char buf[4096];
    int rlen = build_request(req, sizeof(req), host, "/");
    nx_sockaddr_in_t a;
    make_addr(&a, ip, port);
    if (n > MAX_CONNS) n = MAX_CONNS;
    uint64_t t0 = now_ms();

    for (int i = 0; i < n; i++) {
        c[i].fd = sc2(SYS_SOCKET, NX_SOCK_STREAM, 0);
        c[i].state = -1; c[i].bytes = 0; c[i].slen = 0; c[i].status[0] = '\0';
        c[i].err = c[i].fd;
        if (c[i].fd < 0) continue;
        sc3(SYS_SOCK_SETOPT, c[i].fd, NX_SO_NONBLOCK_CONNECT, 1);
        sc3(SYS_SOCK_SETOPT, c[i].fd, NX_SO_CONNECT_TIMEOUT_MS, 10000);
        int64_t r = sc2(SYS_CONNECT, c[i].fd, (int64_t)&a);
        c[i].err = r;
        if (r == -EINPROGRESS) c[i].state = 0;
        else if (r == 0) {
            c[i].state = conn_send(&c[i], req, rlen) == 0 ? 1 : -1;
        }
    }

    uint64_t deadline = now_ms() + 30000;
    for (;;) {
        nx_sock_pollfd_t pf[MAX_CONNS];
        int map[MAX_CONNS], np = 0;
        for (int i = 0; i < n; i++) {
            if (c[i].state != 0 && c[i].state != 1) continue;
            pf[np].fd = (int32_t)c[i].fd;
            pf[np].events = c[i].state == 0 ? NX_POLL_OUT : NX_POLL_IN;
            pf[np].revents = 0;
            map[np++] = i;
        }
        if (np == 0 || now_ms() >= deadline) break;

        int64_t ready = sc3(SYS_SOCK_POLL, (int64_t)pf, np, 1000);
        if (ready < 0) { out_str("[NETTEST] poll error "); out_sdec(ready); flush(); break; }

        for (int k = 0; k < np; k++) {
            conn_t *cc = &c[map[k]];
            if (!pf[k].revents) continue;
            if (cc->state == 0) {
                int64_t r = sc2(SYS_CONNECT, cc->fd, (int64_t)&a);  /* the outcome */
                if (r == -EALREADY) continue;
                cc->err = r;
                if (r != 0) { cc->state = -1; continue; }
                cc->state = conn_send(cc, req, rlen) == 0 ? 1 : -1;
                continue;
            }
            for (;;) {      /* drain what is buffered */
                int64_t got = sc3(SYS_RECV, cc->fd, (int64_t)buf, sizeof(buf));
                if (got > 0) { conn_take(cc, buf, got); continue; }
                if (got == 0) { cc->state = 2; break; }
                if (got != -EAGAIN) { cc->err = got; cc->state = -1; }
                break;
            }
        }
    }

    int good = 0;
    int64_t total = 0;
    for (int i = 0; i < n; i++) {
        if (c[i].slen > 0) c[i].status[c[i].slen] = '\0';
        int ok = c[i].state == 2 && starts_with(c[i].status, "HTTP/1.") &&
                 str_len(c[i].status) >= 12 && starts_with(c[i].status + 9, "200");
        if (ok) good++;
        else {
            out_str("[NETTEST]   connection "); out_sdec(i); out_str(": state ");
            out_sdec(c[i].state); out_str(", error "); out_sdec(c[i].err);
            out_str(", status \""); out_str(c[i].status); out_str("\"");
            flush();
        }
        total += c[i].bytes;
        if (c[i].fd >= 0) sc1(SYS_CLOSESOCK, c[i].fd);
    }
    *ms = now_ms() - t0;
    *bytes_total = total;
    return good;
}

/* One blocking GET (connect blocks, recv waits up to 15 s per read) */
static int64_t http_get(const uint8_t ip[4], uint16_t port, const char *host, char *status,
                        int status_cap) {
    int64_t fd = sc2(SYS_SOCKET, NX_SOCK_STREAM, 0);
    if (fd < 0) return fd;
    nx_sockaddr_in_t a;
    make_addr(&a, ip, port);
    int64_t r = sc2(SYS_CONNECT, fd, (int64_t)&a);
    if (r < 0) { sc1(SYS_CLOSESOCK, fd); return r; }
    sc3(SYS_SOCK_SETOPT, fd, NX_SO_RECV_TIMEOUT_MS, 15000);

    static char req[256], buf[4096];
    int n = build_request(req, sizeof(req), host, "/");
    conn_t c = { fd, 1, 0, 0, {0}, 0 };
    if ((r = conn_send(&c, req, n)) < 0) { sc1(SYS_CLOSESOCK, fd); return r; }

    for (;;) {
        int64_t got = sc3(SYS_RECV, fd, (int64_t)buf, sizeof(buf));
        if (got > 0) { conn_take(&c, buf, got); continue; }
        if (got < 0 && c.bytes == 0) c.bytes = got;
        break;          /* 0: clean end; error after data: keep the count */
    }
    /* After the end of stream, recv keeps returning 0 */
    int64_t again = sc3(SYS_RECV, fd, (int64_t)buf, sizeof(buf));
    if (c.bytes > 0 && again != 0) c.bytes = -1000 + again;
    if (c.slen > 0) c.status[c.slen] = '\0';
    int i = 0;
    for (; c.status[i] && i < status_cap - 1; i++) status[i] = c.status[i];
    status[i] = '\0';
    sc1(SYS_CLOSESOCK, fd);
    return c.bytes;
}

/* ============ 4. Host web server checks ============ */

static void check_host_server(void) {
    static char status[64];
    int64_t r = http_get(QEMU_HOST, 8080, "10.0.2.2", status, sizeof(status));
    if (r == -ECONNREFUSED) {
        out_str("[NETTEST] SKIP host checks: nothing listens on 10.0.2.2:8080 "
                "(python3 -m http.server 8080 --bind 127.0.0.1)");
        flush();
        return;
    }
    int ok = r > 0 && starts_with(status, "HTTP/1.");
    out_str(ok ? "[NETTEST] PASS host http 10.0.2.2:8080: \"" : "[NETTEST] FAIL host http 10.0.2.2:8080: \"");
    out_str(status); out_str("\", "); out_sdec(r); out_str(" bytes, clean end of stream");
    flush();
    if (!ok) g_required_fail = 1;

    /* recv timeout on an idle connection (the server waits for a request) */
    nx_sockaddr_in_t a;
    make_addr(&a, QEMU_HOST, 8080);
    int64_t fd = sc2(SYS_SOCKET, NX_SOCK_STREAM, 0);
    r = sc2(SYS_CONNECT, fd, (int64_t)&a);
    if (r != 0) { expect_code(r, 0, "connect for recv timeout"); sc1(SYS_CLOSESOCK, fd); return; }
    sc3(SYS_SOCK_SETOPT, fd, NX_SO_RECV_TIMEOUT_MS, 500);
    static char buf[2048];
    uint64_t t0 = now_ms();
    r = sc3(SYS_RECV, fd, (int64_t)buf, sizeof(buf));
    uint64_t dt = now_ms() - t0;
    ok = r == -EAGAIN && dt >= 450 && dt <= 700;
    out_str(ok ? "[NETTEST] PASS " : "[NETTEST] FAIL ");
    out_str("recv timeout 500 ms -> "); out_sdec(r); out_str(" after "); out_sdec((int64_t)dt);
    out_str(" ms");
    flush();
    if (!ok) g_required_fail = 1;

    /* poll: IN when the reply arrives; a bad fd in the set gets ERR alone */
    static char req[256];
    int n = build_request(req, sizeof(req), "10.0.2.2", "/");
    conn_t c = { fd, 1, 0, 0, {0}, 0 };
    conn_send(&c, req, n);
    nx_sock_pollfd_t one[1] = { { (int32_t)fd, NX_POLL_IN, 0 } };
    t0 = now_ms();
    r = sc3(SYS_SOCK_POLL, (int64_t)one, 1, 5000);
    dt = now_ms() - t0;
    ok = r == 1 && (one[0].revents & NX_POLL_IN) && !(one[0].revents & NX_POLL_ERR);
    out_str(ok ? "[NETTEST] PASS " : "[NETTEST] FAIL ");
    out_str("poll: waited "); out_sdec((int64_t)dt); out_str(" ms for the reply (revents ");
    out_sdec(one[0].revents); out_str(", returned "); out_sdec(r); out_str(")");
    flush();
    if (!ok) g_required_fail = 1;

    /* A bad fd gets NX_POLL_ERR in its own entry; the call still succeeds
     * and reports the good socket too */
    nx_sock_pollfd_t pf[2] = { { (int32_t)fd, NX_POLL_IN, 0 }, { 7777777, NX_POLL_IN, 0 } };
    r = sc3(SYS_SOCK_POLL, (int64_t)pf, 2, 0);
    ok = r == 2 && (pf[0].revents & NX_POLL_IN) && pf[1].revents == NX_POLL_ERR;
    out_str(ok ? "[NETTEST] PASS " : "[NETTEST] FAIL ");
    out_str("poll: bad fd in a set of two -> revents "); out_sdec(pf[0].revents); out_str(" / ");
    out_sdec(pf[1].revents); out_str(", returned "); out_sdec(r);
    flush();
    if (!ok) g_required_fail = 1;

    nx_sock_pollfd_t bad[1] = { { (int32_t)fd, NX_POLL_IN, 0 } };
    expect_code(sc3(SYS_SOCK_POLL, (int64_t)bad, 17, 0), -EINVAL, "poll: 17 entries");
    expect_code(sc3(SYS_SOCK_POLL, 0x10, 1, 0), -EFAULT, "poll: unmapped array");
    sc1(SYS_CLOSESOCK, fd);

    /* Concurrency: 12 non-blocking connects multiplexed with poll */
    uint64_t ms;
    int64_t bytes;
    int good = http_many(QEMU_HOST, 8080, "10.0.2.2", 12, &ms, &bytes);
    out_str(good == 12 ? "[NETTEST] PASS " : "[NETTEST] FAIL ");
    out_str("host concurrent: "); out_sdec(good); out_str("/12 GETs with status 200, ");
    out_sdec(bytes); out_str(" bytes in "); out_sdec((int64_t)ms); out_str(" ms");
    flush();
    if (good != 12) g_required_fail = 1;
}

/* ============ Main ============ */

/* Parse a dotted-quad IPv4 address. Returns 0 on success. */
static int parse_ip(const char *s, uint8_t out[4]) {
    for (int i = 0; i < 4; i++) {
        int v = 0, digits = 0;
        while (*s >= '0' && *s <= '9' && digits < 4) { v = v * 10 + (*s++ - '0'); digits++; }
        if (digits == 0 || v > 255) return -1;
        out[i] = (uint8_t)v;
        if (i < 3) { if (*s != '.') return -1; s++; }
    }
    return *s == '\0' ? 0 : -1;
}

void _start(long argc, char **argv) {
    const char *name = "example.com";
    uint8_t fallback_ip[4];
    int have_fallback = (argc >= 2 && argv && argv[1] && parse_ip(argv[1], fallback_ip) == 0);

    out_str("[NETTEST] start (QEMU user networking: DNS 10.0.2.3, host 10.0.2.2)");
    flush();

    /* Wait for DHCP: before an address, resolve gives -ENETUNREACH. A
     * different name than the one under test, so its first lookup is a
     * real query and not a cache hit. */
    static uint8_t tmp[1][4];
    int64_t r;
    uint64_t dhcp_deadline = now_ms() + 20000;
    while ((r = resolve("example.org", tmp, 1, 3000)) == -ENETUNREACH &&
           now_ms() < dhcp_deadline) {
        sleep_ms(500);
    }
    if (r == -ENOSYS) {
        result(0, 1, "net.resolve not available (-ENOSYS): kernel without the Beta ABI batch");
        finish(1);
    }

    /* 0 */
    check_if_list();
    /* 1-2 */
    check_resolve_inputs();
    uint8_t ip[4] = { 0, 0, 0, 0 };
    int dns_ok = check_resolve_answers(name, ip);
    /* 3 */
    check_socket_errors();
    /* 4 */
    check_host_server();

    /* 5. Internet */
    if (!dns_ok && have_fallback) {
        for (int i = 0; i < 4; i++) ip[i] = fallback_ip[i];
        out_str("[NETTEST] using address from the command line: "); out_ip(ip);
        flush();
    }
    if (dns_ok || have_fallback) {
        static char status[64];
        r = http_get(ip, 80, name, status, sizeof(status));
        int web_ok = r > 0 && starts_with(status, "HTTP/1.");
        out_str(web_ok ? "[NETTEST] PASS internet http " : "[NETTEST] FAIL internet http ");
        out_str(name); out_str(": \""); out_str(status); out_str("\", ");
        out_sdec(r); out_str(" bytes");
        flush();
        if (!web_ok) g_required_fail = 1;

        uint64_t ms;
        int64_t bytes;
        int good = http_many(ip, 80, name, 6, &ms, &bytes);
        out_str(good == 6 ? "[NETTEST] PASS " : "[NETTEST] FAIL ");
        out_str("internet concurrent: "); out_sdec(good); out_str("/6 GETs to ");
        out_str(name); out_str(" with status 200, "); out_sdec(bytes); out_str(" bytes in ");
        out_sdec((int64_t)ms); out_str(" ms");
        flush();
        if (good != 6) g_required_fail = 1;
    } else {
        result(0, 1, "internet http: no address from DNS");
    }

    out_str(g_required_fail ? "[NETTEST] RESULT: FAIL" : "[NETTEST] RESULT: PASS");
    flush();
    finish(g_required_fail ? 1 : 0);
}
