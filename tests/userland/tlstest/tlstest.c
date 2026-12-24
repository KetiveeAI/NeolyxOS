/*
 * NeolyxOS tlstest - HTTPS from inside NeolyxOS with lib/nxtls
 *
 * Everything a browser needs for one HTTPS request, end to end:
 * net.resolve (134), a TCP socket with timeouts (sock.setopt, 48),
 * random.get (57) for the handshake secrets, the root store loader
 * (nxt_roots_load) and the TLS 1.3 client (nxt_tls_connect with SNI and
 * ALPN "http/1.1", certificate chain and host name checks).
 *
 *   1. abi.query reports NX_ABI_FLAG_RANDOM and NX_ABI_FLAG_NET;
 *      random.get rejects bad arguments and two reads differ.
 *   2. The embedded test root (gen_pki.sh) loads with nxt_roots_load, and
 *      the roots shipped on the image (NXH_ROOTS_PATH) load with
 *      nxh_neolyx_load_roots; a buffer too small for the file fails with
 *      an empty store. Local checks use the test root, real sites only
 *      the shipped roots.
 *   3. Local server (tls_server.py on the host, 10.0.2.2:8443; SKIP when
 *      nothing listens): a good handshake and GET; the same server
 *      refused for the wrong host name and with an empty trust store.
 *   4. Real sites over the internet: example.com, www.google.com,
 *      www.cloudflare.com, letsencrypt.org - handshake, GET /, status
 *      line, close_notify.
 *   5. lib/nxhttp on the NeolyxOS platform (nxhttp/neolyx.h: non-blocking
 *      connect, sock.poll, net.resolve, random.get): against the local
 *      server a GET, a chunked body, a redirect, a refused https -> http
 *      redirect, a body cut without close_notify (truncated), and an empty
 *      trust store; then https://example.com/, http://example.com/ and
 *      https://google.com/ (a redirect to www.google.com).
 *
 * Results go to the serial log as "[TLSTEST] PASS/FAIL/SKIP ...", ending
 * with "[TLSTEST] RESULT: PASS" when every required check passed.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>
#include <stdint.h>

#include "nx_abi.h"
#include "nx_net.h"
#include "nx_random.h"
#include "nx_sock.h"

#include "nxtls/roots.h"
#include "nxtls/tls.h"
#include "nxtls/x509.h"

#include "nxhttp/http.h"
#include "nxhttp/neolyx.h"

#include "roots_blob.h"     /* generated: ROOTS_BLOB, ROOTS_SOURCES */

/* ============ Syscalls ============ */

#define SYS_ABI_QUERY   0
#define SYS_EXIT        1
#define SYS_TIME        3
#define SYS_SOCKET      40
#define SYS_CONNECT     44
#define SYS_SEND        45
#define SYS_RECV        46
#define SYS_CLOSESOCK   47
#define SYS_SOCK_SETOPT 48
#define SYS_RANDOM_GET  57
#define SYS_DEBUG_PRINT 127
#define SYS_RTC_UNIX    132
#define SYS_NET_RESOLVE 134

#define EAGAIN          11
#define EFAULT          14
#define EINVAL          22
#define ECONNREFUSED    111

static inline int64_t sc1(int64_t n, int64_t a) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a) : "rcx", "r11", "memory");
    return r;
}
static inline int64_t sc2(int64_t n, int64_t a, int64_t b) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b) : "rcx", "r11", "memory");
    return r;
}
static inline int64_t sc3(int64_t n, int64_t a, int64_t b, int64_t c) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
}
static inline int64_t sc5(int64_t n, int64_t a, int64_t b, int64_t c, int64_t d, int64_t e) {
    int64_t r;
    register int64_t r10 __asm__("r10") = d;
    register int64_t r8 __asm__("r8") = e;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return r;
}

/* ============ Output ============ */

static char g_line[256];
static int g_len;
static int g_fail;

static void out_str(const char *s) {
    while (s && *s && g_len < (int)sizeof(g_line) - 2) g_line[g_len++] = *s++;
}

static void out_dec(int64_t v) {
    char b[22];
    int i = 21, neg = v < 0;
    uint64_t u = neg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
    b[i] = 0;
    if (!u) b[--i] = '0';
    while (u && i > 1) { b[--i] = (char)('0' + u % 10); u /= 10; }
    if (neg) b[--i] = '-';
    out_str(&b[i]);
}

static void out_hex16(uint32_t v) {
    static const char d[] = "0123456789abcdef";
    char b[7] = { '0', 'x', d[(v >> 12) & 15], d[(v >> 8) & 15], d[(v >> 4) & 15], d[v & 15], 0 };
    out_str(b);
}

static void flush(void) {
    g_line[g_len++] = '\n';
    g_line[g_len] = 0;
    sc1(SYS_DEBUG_PRINT, (int64_t)g_line);
    g_len = 0;
}

static void verdict(int ok, int required) {
    out_str(ok ? "[TLSTEST] PASS " : "[TLSTEST] FAIL ");
    if (!ok && required) g_fail = 1;
}

static uint64_t now_ms(void) { return (uint64_t)sc1(SYS_TIME, 0); }

static int str_len(const char *s) { int n = 0; while (s[n]) n++; return n; }

static int starts_with(const char *s, const char *p) {
    while (*p) if (*s++ != *p++) return 0;
    return 1;
}

/* ============ Transport and randomness for nxtls ============ */

typedef struct { int64_t fd; } tcp_ctx;

static long tcp_send_cb(void *ctx, const uint8_t *data, size_t len) {
    int64_t r = sc3(SYS_SEND, ((tcp_ctx *)ctx)->fd, (int64_t)data, (int64_t)len);
    return r > 0 ? (long)r : (r == 0 ? -1 : (long)r);
}

/* recv with the socket's receive timeout (set to 10 s): a timeout is an
 * error for nxtls, which then fails with NXT_TLS_ERR_IO */
static long tcp_recv_cb(void *ctx, uint8_t *buf, size_t cap) {
    int64_t r = sc3(SYS_RECV, ((tcp_ctx *)ctx)->fd, (int64_t)buf, (int64_t)cap);
    return (long)r;
}

static int random_cb(void *ctx, uint8_t *out, size_t len) {
    (void)ctx;
    while (len > 0) {
        size_t n = len > NX_RANDOM_MAX ? NX_RANDOM_MAX : len;
        if (sc3(SYS_RANDOM_GET, (int64_t)out, (int64_t)n, 0) != (int64_t)n) return -1;
        out += n;
        len -= n;
    }
    return 0;
}

/* ============ One HTTPS request ============ */

static nxt_tls_conn g_conn;     /* 96 KiB: static, never on the stack */
#define MAX_ROOTS 256
static nxt_x509_cert g_roots[MAX_ROOTS];
static nxt_trust_store g_store;

typedef struct {
    int tls_rc;                 /* nxt_tls_connect result */
    int64_t sock_rc;            /* resolve / connect result when < 0 */
    int64_t bytes;              /* response bytes; < 0 = nxt_tls_read error */
    char status[64];
    uint64_t handshake_ms;
} fetch_result;

static void fetch(const char *host, const uint8_t ip[4], uint16_t port,
                  const nxt_trust_store *roots, fetch_result *res) {
    res->tls_rc = 1;
    res->sock_rc = 0;
    res->bytes = 0;
    res->status[0] = 0;
    res->handshake_ms = 0;

    int64_t fd = sc2(SYS_SOCKET, NX_SOCK_STREAM, 0);
    if (fd < 0) { res->sock_rc = fd; return; }
    sc3(SYS_SOCK_SETOPT, fd, NX_SO_CONNECT_TIMEOUT_MS, 10000);
    sc3(SYS_SOCK_SETOPT, fd, NX_SO_RECV_TIMEOUT_MS, 10000);

    nx_sockaddr_in_t a;
    uint8_t *z = (uint8_t *)&a;
    for (uint32_t i = 0; i < sizeof(a); i++) z[i] = 0;
    a.family = NX_AF_INET;
    a.port = (uint16_t)((port >> 8) | (port << 8));
    for (int i = 0; i < 4; i++) a.addr[i] = ip[i];
    int64_t r = sc2(SYS_CONNECT, fd, (int64_t)&a);
    if (r < 0) { res->sock_rc = r; sc1(SYS_CLOSESOCK, fd); return; }

    tcp_ctx tc = { fd };
    nxt_tls_config cfg;
    cfg.host = host;
    cfg.roots = roots;
    cfg.now = (int64_t)sc1(SYS_RTC_UNIX, 0);
    cfg.io.ctx = &tc;
    cfg.io.send = tcp_send_cb;
    cfg.io.recv = tcp_recv_cb;
    cfg.random = random_cb;
    cfg.random_ctx = 0;
    cfg.alpn = "http/1.1";

    uint64_t t0 = now_ms();
    res->tls_rc = nxt_tls_connect(&g_conn, &cfg);
    res->handshake_ms = now_ms() - t0;
    if (res->tls_rc != NXT_TLS_OK) { sc1(SYS_CLOSESOCK, fd); return; }

    static char req[320];
    int n = 0;
    const char *parts[] = { "GET / HTTP/1.1\r\nHost: ", host,
                            "\r\nUser-Agent: NeolyxOS-tlstest\r\nAccept: */*\r\n"
                            "Connection: close\r\n\r\n", 0 };
    for (int i = 0; parts[i]; i++)
        for (const char *p = parts[i]; *p && n < (int)sizeof(req) - 1; p++) req[n++] = *p;

    long w = nxt_tls_write(&g_conn, (const uint8_t *)req, (size_t)n);
    if (w != n) { res->bytes = w; goto out; }

    static uint8_t buf[8192];
    int slen = 0;
    uint64_t deadline = now_ms() + 20000;
    for (;;) {
        long got = nxt_tls_read(&g_conn, buf, sizeof(buf));
        if (got > 0) {
            for (long i = 0; i < got && slen >= 0; i++) {
                if (buf[i] == '\r' || buf[i] == '\n') { res->status[slen] = 0; slen = -1; break; }
                if (slen < (int)sizeof(res->status) - 1) res->status[slen++] = (char)buf[i];
            }
            res->bytes += got;
            /* Enough to judge the request; some servers keep the session
             * open for a while after "Connection: close" */
            if (res->bytes > 262144 || now_ms() > deadline) break;
            continue;
        }
        if (got < 0 && res->bytes == 0) res->bytes = got;
        /* got == 0: close_notify. NXT_TLS_ERR_CLOSED after data: the
         * server closed TCP without close_notify (common); keep the data. */
        break;
    }
    if (slen > 0) res->status[slen] = 0;
out:
    nxt_tls_close(&g_conn);
    sc1(SYS_CLOSESOCK, fd);
}

static void report_fetch(const char *label, const char *host, const fetch_result *res, int required) {
    const nxt_tls_info *in = nxt_tls_get_info(&g_conn);
    int ok = res->tls_rc == NXT_TLS_OK && res->bytes > 0 && starts_with(res->status, "HTTP/1.");
    verdict(ok, required);
    out_str(label); out_str(" "); out_str(host);
    if (res->sock_rc < 0) {
        out_str(": socket error "); out_dec(res->sock_rc);
    } else if (res->tls_rc != NXT_TLS_OK) {
        out_str(": handshake failed: "); out_str(nxt_tls_err_str(res->tls_rc));
        if (res->tls_rc == NXT_TLS_ERR_CERTIFICATE) {
            out_str(" (certificate: "); out_str(nxt_x509_err_str(in->cert_error)); out_str(")");
        }
        if (in->alert_received >= 0) { out_str(", alert received: "); out_str(nxt_tls_alert_str(in->alert_received)); }
        if (in->alert_sent >= 0) { out_str(", alert sent: "); out_str(nxt_tls_alert_str(in->alert_sent)); }
    } else {
        out_str(": \""); out_str(res->status); out_str("\", "); out_dec(res->bytes);
        out_str(" bytes, suite "); out_hex16(in->suite);
        out_str(", ALPN "); out_str(in->alpn[0] ? in->alpn : "(none)");
        out_str(", chain "); out_dec(in->chain_len); out_str(" path "); out_dec(in->path_len);
        out_str(", handshake "); out_dec((int64_t)res->handshake_ms); out_str(" ms");
    }
    flush();
}

/* ============ Checks ============ */

static void check_abi_and_random(void) {
    nx_abi_info_t abi;
    uint8_t *z = (uint8_t *)&abi;
    for (uint32_t i = 0; i < sizeof(abi); i++) z[i] = 0;
    sc1(SYS_ABI_QUERY, (int64_t)&abi);
    int ok = (abi.flags & NX_ABI_FLAG_RANDOM) && (abi.flags & NX_ABI_FLAG_NET);
    verdict(ok, 1);
    out_str("abi.query flags "); out_hex16(abi.flags); out_str(" (RANDOM and NET)");
    flush();

    static uint8_t a[64], b[64];
    int64_t r0 = sc3(SYS_RANDOM_GET, (int64_t)a, 0, 0);
    int64_t r1 = sc3(SYS_RANDOM_GET, (int64_t)a, 4097, 0);
    int64_t r2 = sc3(SYS_RANDOM_GET, (int64_t)a, 16, 2);
    int64_t r3 = sc3(SYS_RANDOM_GET, 0x10, 16, 0);
    int64_t r4 = sc3(SYS_RANDOM_GET, (int64_t)a, 64, 0);
    int64_t r5 = sc3(SYS_RANDOM_GET, (int64_t)b, 64, NX_RANDOM_NONBLOCK);
    int same = 1, zero = 1;
    for (int i = 0; i < 64; i++) { if (a[i] != b[i]) same = 0; if (a[i]) zero = 0; }
    ok = r0 == -EINVAL && r1 == -EINVAL && r2 == -EINVAL && r3 == -EFAULT &&
         r4 == 64 && r5 == 64 && !same && !zero;
    verdict(ok, 1);
    out_str("random.get: len 0 -> "); out_dec(r0); out_str(", 4097 -> "); out_dec(r1);
    out_str(", bad flag -> "); out_dec(r2); out_str(", unmapped -> "); out_dec(r3);
    out_str(", two 64-byte reads "); out_str(same ? "EQUAL" : "differ");
    flush();
}

static int load_roots(void) {
    nxt_roots_report rep;
    uint64_t t0 = now_ms();
    int n = nxt_roots_load(ROOTS_BLOB, sizeof(ROOTS_BLOB), g_roots, MAX_ROOTS, &rep);
    uint64_t dt = now_ms() - t0;
    verdict(n > 0, 1);
    out_str("roots: "); out_dec(n); out_str(" loaded, "); out_dec((int64_t)rep.skipped);
    out_str(" skipped ("); out_str(rep.first_error ? nxt_x509_err_str(rep.first_error) : "none");
    out_str("), "); out_dec((int64_t)rep.dropped); out_str(" dropped, from " ROOTS_SOURCES " in ");
    out_dec((int64_t)dt); out_str(" ms");
    flush();
    g_store.anchors = g_roots;
    g_store.count = n > 0 ? (size_t)n : 0;
    return n > 0;
}

/* The roots shipped on the image: what every real program uses */
static uint8_t g_sys_buf[NXH_ROOTS_FILE_MAX];
static nxt_x509_cert g_sys_roots[NXH_ROOTS_MAX];
static nxt_trust_store g_sys_store;

static int load_system_roots(void) {
    nxh_neolyx nx;
    nxt_roots_report rep;
    int small = nxh_neolyx_load_roots(&nx, g_sys_buf, 4096, g_sys_roots, NXH_ROOTS_MAX,
                                      &g_sys_store, &rep);
    verdict(small == NXH_ERR_ARG && g_sys_store.count == 0, 1);
    out_str("shipped roots, 4 KiB buffer refused: "); out_str(nxh_err_str(small));
    flush();

    uint64_t t0 = now_ms();
    int rc = nxh_neolyx_load_roots(&nx, g_sys_buf, sizeof(g_sys_buf), g_sys_roots, NXH_ROOTS_MAX,
                                   &g_sys_store, &rep);
    uint64_t dt = now_ms() - t0;
    verdict(rc == NXH_OK && g_sys_store.count > 100 && rep.dropped == 0, 1);
    out_str("shipped roots: "); out_str(nxh_err_str(rc)); out_str(", ");
    out_dec((int64_t)g_sys_store.count); out_str(" loaded, "); out_dec((int64_t)rep.skipped);
    out_str(" skipped, errno "); out_dec(nx.last_errno); out_str(", ");
    out_dec((int64_t)dt); out_str(" ms");
    flush();
    return rc == NXH_OK;
}

static const uint8_t QEMU_HOST[4] = { 10, 0, 2, 2 };
static int g_local_up;

static void check_local_server(void) {
    static fetch_result res;
    fetch("10.0.2.2", QEMU_HOST, 8443, &g_store, &res);
    g_local_up = res.sock_rc != -ECONNREFUSED;
    if (res.sock_rc == -ECONNREFUSED) {
        out_str("[TLSTEST] SKIP local server: nothing listens on 10.0.2.2:8443 "
                "(tests/userland/tlstest/tls_server.py build/pki)");
        flush();
        return;
    }
    report_fetch("local", "10.0.2.2:8443", &res, 1);

    /* Same server, wrong name: refused for the host name */
    fetch("wrong-name.neolyx", QEMU_HOST, 8443, &g_store, &res);
    const nxt_tls_info *in = nxt_tls_get_info(&g_conn);
    int ok = res.tls_rc == NXT_TLS_ERR_CERTIFICATE && in->cert_error == NXT_X509_ERR_HOST_MISMATCH;
    verdict(ok, 1);
    out_str("local, wrong host name refused: "); out_str(nxt_tls_err_str(res.tls_rc));
    out_str(" / "); out_str(nxt_x509_err_str(in->cert_error));
    out_str(", alert sent "); out_str(in->alert_sent >= 0 ? nxt_tls_alert_str(in->alert_sent) : "none");
    flush();

    /* Same server, no trusted roots: refused as unknown issuer */
    static const nxt_trust_store empty = { 0, 0 };
    fetch("10.0.2.2", QEMU_HOST, 8443, &empty, &res);
    in = nxt_tls_get_info(&g_conn);
    ok = res.tls_rc == NXT_TLS_ERR_CERTIFICATE && in->cert_error == NXT_X509_ERR_UNKNOWN_ISSUER;
    verdict(ok, 1);
    out_str("local, untrusted root refused: "); out_str(nxt_tls_err_str(res.tls_rc));
    out_str(" / "); out_str(nxt_x509_err_str(in->cert_error));
    flush();
}

static void check_site(const char *host) {
    static uint8_t addrs[NX_RESOLVE_MAX_ADDRS][4];
    static fetch_result res;
    int64_t n = 0;
    /* This is about TLS. The host's DNS can leave a query unanswered, so ask
     * again after a timeout, and only then; the resolver itself is nettest's. */
    for (int i = 1; i <= 3; i++) {
        n = sc5(SYS_NET_RESOLVE, (int64_t)host, str_len(host), (int64_t)addrs,
                NX_RESOLVE_MAX_ADDRS, 8000);
        if (n != -110) break;       /* -ETIMEDOUT */
        out_str("[TLSTEST]   no DNS answer for "); out_str(host);
        out_str(", try "); out_dec(i); out_str(" of 3");
        flush();
    }
    if (n < 1) {
        verdict(0, 1);
        out_str("site "); out_str(host); out_str(": resolve failed "); out_dec(n);
        flush();
        return;
    }
    fetch(host, addrs[0], 443, &g_sys_store, &res);
    report_fetch("site", host, &res, 1);
}

/* ============ nxhttp ============ */

static nxh_client g_http;           /* ~150 KiB: static */
static nxh_response g_hresp;
static nxh_neolyx g_nx;
static uint8_t g_hbody[4096];
static uint64_t g_sink_bytes;

static int count_sink(void *ctx, const uint8_t *d, size_t n) {
    (void)ctx;
    (void)d;
    g_sink_bytes += n;
    return 0;
}

static void http_log(void *ctx, const char *line) {
    (void)ctx;
    out_str("[TLSTEST]   ");
    out_str(line);
    flush();
}

/* GET url with nxhttp; small bodies land in g_hbody, large ones are counted. */
static int http_get(const char *url, const nxt_trust_store *roots, int stream, uint64_t *ms) {
    static nxh_options o;
    uint8_t *z = (uint8_t *)&o;
    for (uint32_t i = 0; i < sizeof(o); i++) z[i] = 0;
    o.roots = roots;
    o.connect_timeout_ms = 10000;
    o.io_timeout_ms = 10000;
    o.total_timeout_ms = 30000;
    o.log = http_log;
    if (stream) {
        o.body_fn = count_sink;
        o.max_body = 8u << 20;
    } else {
        o.body_buf = g_hbody;
        o.body_cap = sizeof(g_hbody);
    }
    g_sink_bytes = 0;
    nxh_request rq = { NXH_GET, url, 0, 0, 0, 0 };
    uint64_t t0 = now_ms();
    int rc = nxh_request_run(&g_http, &rq, &o, &g_hresp);
    if (ms) *ms = now_ms() - t0;
    return rc;
}

static int body_eq(const char *s) {
    int n = str_len(s);
    if (g_hresp.body_len != (uint64_t)n) return 0;
    for (int i = 0; i < n; i++) if (g_hbody[i] != (uint8_t)s[i]) return 0;
    return 1;
}

static void report_http(int ok, const char *what, int rc, uint64_t ms) {
    verdict(ok, 1);
    out_str("nxhttp "); out_str(what); out_str(": "); out_str(nxh_err_str(rc));
    out_str(", status "); out_dec(g_hresp.status);
    out_str(", "); out_dec((int64_t)(g_hresp.body_len)); out_str(" bytes, ");
    out_dec(g_hresp.redirects); out_str(" redirects, ");
    out_dec((int64_t)ms); out_str(" ms");
    if (rc == NXH_ERR_TLS) {
        out_str(" (TLS "); out_str(nxt_tls_err_str(g_hresp.tls_rc));
        out_str(", certificate "); out_str(nxt_x509_err_str(g_hresp.tls_info.cert_error)); out_str(")");
    }
    if (g_nx.last_errno) { out_str(", last errno "); out_dec(g_nx.last_errno); }
    flush();
}

static void check_nxhttp(void) {
    static const char BODY[] = "hello from the NeolyxOS tlstest server\n";
    nxh_platform plat;
    nxh_platform_neolyx(&plat, &g_nx);
    int rc = nxh_client_init(&g_http, &plat);
    verdict(rc == NXH_OK, 1);
    out_str("nxhttp client init: "); out_str(nxh_err_str(rc));
    flush();
    if (rc != NXH_OK) return;
    uint64_t ms;

    if (g_local_up) {
        rc = http_get("https://10.0.2.2:8443/", &g_store, 0, &ms);
        report_http(rc == NXH_OK && g_hresp.status == 200 && body_eq(BODY) && g_hresp.tls &&
                    g_hresp.tls_info.alpn[0] == 'h', "local GET", rc, ms);
        rc = http_get("https://10.0.2.2:8443/chunked", &g_store, 0, &ms);
        report_http(rc == NXH_OK && g_hresp.status == 200 && body_eq(BODY), "local chunked", rc, ms);
        rc = http_get("https://10.0.2.2:8443/redirect", &g_store, 0, &ms);
        report_http(rc == NXH_OK && g_hresp.status == 200 && g_hresp.redirects == 1 && body_eq(BODY),
                    "local redirect", rc, ms);
        rc = http_get("https://10.0.2.2:8443/down", &g_store, 0, &ms);
        report_http(rc == NXH_ERR_REDIRECT_DOWNGRADE, "local https->http refused", rc, ms);
        rc = http_get("https://10.0.2.2:8443/cut", &g_store, 0, &ms);
        report_http(rc == NXH_ERR_TRUNCATED, "local cut without close_notify", rc, ms);
        static const nxt_trust_store empty = { 0, 0 };
        rc = http_get("https://10.0.2.2:8443/", &empty, 0, &ms);
        report_http(rc == NXH_ERR_TLS && g_hresp.tls_rc == NXT_TLS_ERR_CERTIFICATE &&
                    g_hresp.tls_info.cert_error == NXT_X509_ERR_UNKNOWN_ISSUER,
                    "local untrusted root refused", rc, ms);
        /* The shipped store must not trust the test root */
        rc = http_get("https://10.0.2.2:8443/", &g_sys_store, 0, &ms);
        report_http(rc == NXH_ERR_TLS && g_hresp.tls_rc == NXT_TLS_ERR_CERTIFICATE &&
                    g_hresp.tls_info.cert_error == NXT_X509_ERR_UNKNOWN_ISSUER,
                    "local test root refused by the shipped roots", rc, ms);
    } else {
        out_str("[TLSTEST] SKIP nxhttp local checks: no server on 10.0.2.2:8443");
        flush();
    }

    rc = http_get("https://example.com/", &g_sys_store, 1, &ms);
    report_http(rc == NXH_OK && g_hresp.status == 200 && g_sink_bytes > 0, "https://example.com/", rc, ms);
    rc = http_get("http://example.com/", &g_sys_store, 1, &ms);
    report_http(rc == NXH_OK && g_hresp.status == 200 && g_sink_bytes > 0, "http://example.com/", rc, ms);
    rc = http_get("https://google.com/", &g_sys_store, 1, &ms);
    report_http(rc == NXH_OK && g_hresp.redirects >= 1 && g_hresp.status == 200 && g_sink_bytes > 0,
                "https://google.com/", rc, ms);
}

void _start(void) {
    out_str("[TLSTEST] start");
    flush();

    check_abi_and_random();
    int roots_ok = load_roots();
    if (load_system_roots() && roots_ok) {
        check_local_server();
        check_site("example.com");
        check_site("www.google.com");
        check_site("www.cloudflare.com");
        check_site("letsencrypt.org");
        check_nxhttp();
    }

    out_str(g_fail ? "[TLSTEST] RESULT: FAIL" : "[TLSTEST] RESULT: PASS");
    flush();
    sc1(SYS_EXIT, g_fail ? 1 : 0);
    for (;;) __asm__ volatile("pause");
}
