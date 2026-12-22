/*
 * nxhttp - HTTP/1.1 client over TCP and TLS 1.3 (lib/nxtls).
 *
 * One call, nxh_request_run(), resolves the host, connects, runs the TLS
 * handshake for https, sends the request, reads and checks the response,
 * follows redirects and closes the connection. Every byte from the
 * server is treated as hostile: each length is checked against a limit
 * before it is used, and anything the framing rules do not allow is an
 * error, never a guess.
 *
 * What it does:
 *  - GET, POST and HEAD with caller headers and a request body.
 *  - Status line, header fields, Content-Length, chunked transfer coding
 *    (with chunk extensions and trailers, which are checked and dropped),
 *    and bodies delimited by the end of the connection.
 *  - Redirects 301, 302, 303, 307 and 308, up to a limit, never from
 *    https to http. 303 (and 301/302 after a POST) continue as GET
 *    without a body; 307 and 308 keep the method and body. Authorization,
 *    Cookie and Proxy-Authorization from the caller are sent only to the
 *    original origin.
 *  - A connect timeout, a per-wait I/O timeout and a total deadline, all
 *    enforced through the platform (on NeolyxOS: non-blocking connect and
 *    sock.poll, see nxhttp/neolyx.h).
 *  - Hard limits on header bytes, header count and body size.
 *
 * What it leaves out (by design, for now):
 *  - HTTP/2 and HTTP/3; the request offers ALPN "http/1.1" only.
 *  - Cookies, caches, proxies, authentication schemes.
 *  - Keep-alive and pipelining: every request sends "Connection: close"
 *    and uses its own connection.
 *  - Content codings: no Accept-Encoding is sent, and a Transfer-Encoding
 *    other than exactly "chunked" is refused.
 *  - obs-fold (a header line starting with a space) and bare LF line ends
 *    are refused, not repaired.
 *  - Expect: 100-continue, and 101 Switching Protocols (refused).
 *  - IPv6, IDN/punycode (see nxhttp/url.h), TLS 1.2 (nxtls is TLS 1.3 only).
 *
 * Plain http cannot tell a body cut short by the network from a complete
 * one when the server delimits it by closing the connection; over https
 * that case needs the server's close_notify, or the result is
 * NXH_ERR_TRUNCATED.
 *
 * Trust: the caller passes the root certificates (nxt_trust_store, e.g.
 * from nxt_roots_load()); a request never picks roots itself. On NeolyxOS
 * nxh_neolyx_load_roots() (nxhttp/neolyx.h) loads the shipped list.
 *
 * Freestanding C11 like lib/nxtls: no C library, no allocation, no global
 * mutable state. The caller provides the client's memory (nxh_client,
 * about 150 KiB, static or heap) and the platform (sockets, clock,
 * randomness). The library does not log by itself; give it a log
 * callback to get one line per connection, redirect and failure.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXHTTP_HTTP_H
#define NXHTTP_HTTP_H

#include <stddef.h>
#include <stdint.h>

#include "nxhttp/err.h"
#include "nxhttp/url.h"
#include "nxtls/tls.h"
#include "nxtls/x509_verify.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============ Limits ============ */

#define NXH_HEADER_BYTES_DEFAULT   16384u  /* status line + fields + blank line */
#define NXH_HEADER_BYTES_LIMIT     32768u  /* hard cap for max_header_bytes */
#define NXH_HEADERS_DEFAULT        64u
#define NXH_HEADERS_LIMIT          128u    /* hard cap for max_headers */
#define NXH_REDIRECTS_DEFAULT      5u
#define NXH_REDIRECTS_LIMIT        20u
#define NXH_INTERIM_LIMIT          8u      /* 1xx responses before the final one */
#define NXH_CHUNK_LINE_MAX         1024u   /* chunk size line with extensions */
#define NXH_REQUEST_HEAD_MAX       16384u  /* request line + header fields */
#define NXH_REQ_HEADERS_MAX        64u     /* caller request header fields */
#define NXH_REQ_VALUE_MAX          8192u   /* one caller header value */
#define NXH_RX_SIZE                32768u  /* receive buffer */
#define NXH_ADDRS_MAX              8u      /* addresses tried per host */

#define NXH_CONNECT_TIMEOUT_DEFAULT 10000u /* ms */
#define NXH_IO_TIMEOUT_DEFAULT      15000u /* ms, one wait for data or room */
#define NXH_TOTAL_TIMEOUT_DEFAULT   60000u /* ms, the whole request with redirects */
#define NXH_TIMEOUT_LIMIT           120000u   /* cap for connect and I/O timeouts */
#define NXH_TOTAL_TIMEOUT_LIMIT     3600000u  /* cap for the total timeout */

/* ============ Platform ============ */

/*
 * Sockets, clock and randomness, supplied by the caller. On NeolyxOS
 * nxh_platform_neolyx() (nxhttp/neolyx.h) fills this in. Every function
 * returns a negative nxh_err_t on failure (NXH_ERR_TIMEOUT when its wait
 * ran out) and must not wait longer than the timeout it is given.
 *
 *  resolve   IPv4 addresses of host (a DNS name, never an IP literal):
 *            fills up to cap entries, returns how many (>= 1).
 *  connect   a connected TCP socket to addr:port (network order bytes,
 *            host order port), returns a handle >= 0.
 *  send      queues up to len bytes, returns how many (> 0).
 *  recv      returns bytes read (> 0) or 0 at the end of the stream.
 *  close     releases the socket.
 *  clock_ms  a monotonic clock in milliseconds.
 *  unix_time seconds since 1970 UTC, for certificate validity.
 *  random    fills len bytes from a CSPRNG, returns 0 on success.
 */
typedef struct {
    void *ctx;
    long (*resolve)(void *ctx, const char *host, uint8_t (*out)[4], uint32_t cap,
                    uint32_t timeout_ms);
    long (*connect)(void *ctx, const uint8_t addr[4], uint16_t port, uint32_t timeout_ms);
    long (*send)(void *ctx, long sock, const uint8_t *data, size_t len, uint32_t timeout_ms);
    long (*recv)(void *ctx, long sock, uint8_t *buf, size_t cap, uint32_t timeout_ms);
    void (*close)(void *ctx, long sock);
    uint64_t (*clock_ms)(void *ctx);
    int64_t (*unix_time)(void *ctx);
    int (*random)(void *ctx, uint8_t *out, size_t len);
} nxh_platform;

/* ============ Request ============ */

typedef enum { NXH_GET = 0, NXH_POST = 1, NXH_HEAD = 2 } nxh_method;

typedef struct {
    const char *name;     /* token characters only */
    const char *value;    /* visible ASCII, space, tab, bytes >= 0x80; no CR, LF or NUL */
} nxh_header;

/*
 * The request. The library writes Host, Connection: close and
 * Content-Length itself; a caller header with one of those names, or with
 * Transfer-Encoding, TE, Trailer, Upgrade, Keep-Alive, Proxy-Connection
 * or Expect, is refused with NXH_ERR_ARG. User-Agent and Accept get
 * defaults ("nxhttp/1.0 (NeolyxOS)", "*" "/" "*") unless the caller sets
 * them. A body is allowed with POST only.
 */
typedef struct {
    nxh_method method;
    const char *url;                /* absolute http or https URL, NUL-terminated */
    const nxh_header *headers;
    size_t header_count;            /* at most NXH_REQ_HEADERS_MAX */
    const uint8_t *body;
    size_t body_len;
} nxh_request;

/* Body callback: called with each piece of the body in order. Return 0
 * to go on, anything else to stop the request with NXH_ERR_SINK. */
typedef int (*nxh_body_fn)(void *ctx, const uint8_t *data, size_t len);

/* Log callback: one line of text without a newline, for the caller's log. */
typedef void (*nxh_log_fn)(void *ctx, const char *line);

/*
 * Options. All zero means: defaults for every timeout and limit, follow
 * redirects, no https (no roots), and a body that must fit body_buf.
 */
typedef struct {
    const nxt_trust_store *roots;   /* required for https URLs */
    uint32_t connect_timeout_ms;    /* 0 = default; capped at NXH_TIMEOUT_LIMIT */
    uint32_t io_timeout_ms;         /* 0 = default; capped at NXH_TIMEOUT_LIMIT */
    uint32_t total_timeout_ms;      /* 0 = default; capped at NXH_TOTAL_TIMEOUT_LIMIT */
    uint32_t max_redirects;         /* 0 = default; more than NXH_REDIRECTS_LIMIT is NXH_ERR_ARG */
    uint8_t  no_redirects;          /* 1: return a 3xx response as it is */
    uint32_t max_header_bytes;      /* 0 = default; more than NXH_HEADER_BYTES_LIMIT is NXH_ERR_ARG */
    uint32_t max_headers;           /* 0 = default; more than NXH_HEADERS_LIMIT is NXH_ERR_ARG */
    uint64_t max_body;              /* body limit in bytes; 0 = body_cap (buffer) */
    uint8_t *body_buf;              /* body goes here when body_fn is NULL */
    size_t body_cap;
    nxh_body_fn body_fn;            /* or here, piece by piece (max_body then required) */
    void *body_ctx;
    nxh_log_fn log;                 /* optional */
    void *log_ctx;
} nxh_options;

/* ============ Response ============ */

typedef struct {
    uint16_t name;     /* offsets into nxh_response.store, NUL-terminated strings */
    uint16_t value;    /* value without leading and trailing spaces or tabs */
} nxh_field;

typedef struct {
    int status;                         /* 100..599, 0 if no response was read */
    int version_minor;                  /* HTTP/1.0 or HTTP/1.1 */
    char reason[64];                    /* reason phrase, cut at 63 bytes */
    size_t field_count;
    nxh_field fields[NXH_HEADERS_LIMIT];
    char store[NXH_HEADER_BYTES_LIMIT];
    uint64_t body_len;                  /* bytes delivered (also on errors) */
    uint32_t redirects;                 /* redirects followed */
    char url[NXH_URL_MAX + 32];         /* URL of the final request */
    uint8_t tls;                        /* 1 when the final connection used TLS */
    int tls_rc;                         /* nxt_tls_err_t of the last TLS call */
    nxt_tls_info tls_info;              /* handshake details when tls_rc is set */
} nxh_response;

/* First field named name (case-insensitive), or NULL. */
const char *nxh_response_header(const nxh_response *r, const char *name);

/* ============ Client ============ */

/* The client's memory: keep it static or on the heap (it holds the TLS
 * connection). Its contents are private. */
typedef struct {
    nxh_platform plat;
    nxt_tls_conn tls;
    uint8_t rx[NXH_RX_SIZE];
    uint8_t req[NXH_REQUEST_HEAD_MAX];
    /* private state of the request in progress */
    nxh_url urls[3];                /* current, next (redirect), original */
    long sock;
    size_t rx_pos, rx_len;
    uint64_t deadline;
    uint64_t max_body;
    uint32_t connect_timeout, io_timeout;
    uint32_t max_header_bytes, max_headers, max_redirects;
    size_t hdr_used, store_used;    /* header bytes read and stored for this response */
    uint32_t hdr_count;
    int io_err;
    uint8_t sock_open, use_tls, tls_open, rx_eof, tls_close_notify;
    const nxh_options *opt;
    nxh_response *resp;
    char logbuf[NXH_URL_MAX + 160];
} nxh_client;

/* Set up a client with a platform; plat is copied. Returns NXH_OK or
 * NXH_ERR_ARG when a platform function is missing. */
int nxh_client_init(nxh_client *c, const nxh_platform *plat);

/*
 * Run one request to completion, following redirects. Returns NXH_OK when
 * a whole response was read (any status: 404 is a response, not an
 * error) or a negative nxh_err_t. resp is filled in either way as far as
 * the request got; on NXH_ERR_TLS, resp->tls_rc and resp->tls_info say
 * why. The connection is always closed before this returns.
 */
int nxh_request_run(nxh_client *c, const nxh_request *rq, const nxh_options *opt,
                    nxh_response *resp);

#ifdef __cplusplus
}
#endif

#endif /* NXHTTP_HTTP_H */
