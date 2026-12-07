/*
 * nxhttp - HTTP/1.1 client (see nxhttp/http.h).
 *
 * Structure:
 *   options and request checks   check_options, check_request
 *   time budget                  budget
 *   transport (plain and TLS)    conn_open, conn_send, conn_fill, conn_close
 *   response head                read_line, read_status, read_fields, framing
 *   response body                body_length, body_chunked, body_close
 *   redirects and the main loop  nxh_request_run
 *
 * Every length that comes from the server is compared with a limit before
 * it is used to index, copy or allocate anything.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxhttp/http.h"
#include "internal.h"

#ifdef NXH_TESTING
int nxh__test_fake_tls;
#endif

/* ============ Small helpers (no C library) ============ */

static void zero(void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; i++) b[i] = 0;
}

static void copy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

static size_t slen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static uint8_t lc(uint8_t c) { return (c >= 'A' && c <= 'Z') ? (uint8_t)(c + 32) : c; }

/* a (n bytes) equals the lower-case literal lit, ignoring case */
static int ieq(const char *a, size_t n, const char *lit) {
    size_t i = 0;
    for (; i < n; i++) if (!lit[i] || lc((uint8_t)a[i]) != (uint8_t)lit[i]) return 0;
    return lit[i] == 0;
}

static int is_digit(uint8_t c) { return c >= '0' && c <= '9'; }

static int hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* RFC 9110 5.6.2 tchar */
static int is_tchar(uint8_t c) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || is_digit(c)) return 1;
    switch (c) {
    case '!': case '#': case '$': case '%': case '&': case '\'': case '*': case '+':
    case '-': case '.': case '^': case '_': case '`': case '|': case '~':
        return 1;
    default:
        return 0;
    }
}

/* RFC 9110 5.5 field-vchar, SP or HTAB: no control bytes, no DEL */
static int is_field_byte(uint8_t c) {
    return c == '\t' || (c >= 0x20 && c != 0x7f);
}

/* ============ Log lines ============ */

static void log_put(nxh_client *c, size_t *n, const char *s) {
    size_t cap = sizeof(c->logbuf) - 1;
    while (s && *s && *n < cap) c->logbuf[(*n)++] = *s++;
}

static void log_dec(nxh_client *c, size_t *n, int64_t v) {
    char b[24];
    int i = 23, neg = v < 0;
    uint64_t u = neg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
    b[i] = 0;
    if (!u) b[--i] = '0';
    while (u && i > 1) { b[--i] = (char)('0' + u % 10); u /= 10; }
    if (neg) b[--i] = '-';
    log_put(c, n, &b[i]);
}

static void log_end(nxh_client *c, size_t n) {
    c->logbuf[n] = 0;
    if (c->opt && c->opt->log) c->opt->log(c->opt->log_ctx, c->logbuf);
}

/* "nxhttp: <a><url of u><b>" */
static void log_url(nxh_client *c, const char *a, const nxh_url *u, const char *b) {
    if (!c->opt || !c->opt->log) return;
    size_t n = 0;
    char ub[NXH_URL_MAX + 32];
    log_put(c, &n, "nxhttp: ");
    log_put(c, &n, a);
    if (u && nxh_url_format(u, ub, sizeof(ub)) > 0) log_put(c, &n, ub);
    log_put(c, &n, b);
    log_end(c, n);
}

static void log_err(nxh_client *c, const char *what, int err) {
    if (!c->opt || !c->opt->log) return;
    size_t n = 0;
    log_put(c, &n, "nxhttp: ");
    log_put(c, &n, what);
    log_put(c, &n, ": ");
    log_put(c, &n, nxh_err_str(err));
    if (err == NXH_ERR_TLS && c->resp) {
        log_put(c, &n, " (");
        log_put(c, &n, nxt_tls_err_str(c->resp->tls_rc));
        if (c->resp->tls_rc == NXT_TLS_ERR_CERTIFICATE) {
            log_put(c, &n, ", certificate: ");
            log_put(c, &n, nxt_x509_err_str(c->resp->tls_info.cert_error));
        }
        log_put(c, &n, ")");
    }
    log_end(c, n);
}

/* ============ Result text ============ */

const char *nxh_err_str(int err) {
    switch (err) {
    case NXH_OK:                     return "ok";
    case NXH_ERR_ARG:                return "invalid argument";
    case NXH_ERR_URL:                return "malformed URL";
    case NXH_ERR_URL_SCHEME:         return "URL scheme is not http or https";
    case NXH_ERR_URL_IDN:            return "non-ASCII host name (IDN not supported)";
    case NXH_ERR_URL_USERINFO:       return "user name or password in URL";
    case NXH_ERR_URL_IPV6:           return "IPv6 address in URL (not supported)";
    case NXH_ERR_RESOLVE:            return "host name did not resolve";
    case NXH_ERR_CONNECT:            return "connection refused or host unreachable";
    case NXH_ERR_TIMEOUT:            return "timed out";
    case NXH_ERR_IO:                 return "connection failed while sending or receiving";
    case NXH_ERR_TLS:                return "TLS failure";
    case NXH_ERR_NO_ROOTS:           return "https URL but no trusted roots given";
    case NXH_ERR_TRUNCATED:          return "connection ended before the response was complete";
    case NXH_ERR_MALFORMED:          return "malformed response";
    case NXH_ERR_HEADER_TOO_LARGE:   return "response header too large";
    case NXH_ERR_TOO_MANY_HEADERS:   return "too many response header fields";
    case NXH_ERR_BODY_TOO_LARGE:     return "response body too large";
    case NXH_ERR_BAD_CHUNK:          return "malformed chunked encoding";
    case NXH_ERR_BAD_LENGTH:         return "bad or conflicting message length";
    case NXH_ERR_UNSUPPORTED:        return "unsupported response (transfer coding, version or upgrade)";
    case NXH_ERR_TOO_MANY_REDIRECTS: return "too many redirects";
    case NXH_ERR_REDIRECT_DOWNGRADE: return "redirect from https to http refused";
    case NXH_ERR_BAD_REDIRECT:       return "redirect with an unusable Location";
    case NXH_ERR_SINK:               return "body callback stopped the request";
    case NXH_ERR_REQUEST_TOO_LARGE:  return "request header too large";
    case NXH_ERR_UNAVAILABLE:        return "network calls not available";
    case NXH_ERR_RANDOM:             return "random source failed";
    default:                         return "unknown error";
    }
}

/* ============ Setup and checks ============ */

int nxh_client_init(nxh_client *c, const nxh_platform *plat) {
    if (!c || !plat) return NXH_ERR_ARG;
    if (!plat->resolve || !plat->connect || !plat->send || !plat->recv || !plat->close ||
        !plat->clock_ms || !plat->unix_time || !plat->random)
        return NXH_ERR_ARG;
    c->plat.ctx = plat->ctx;
    c->plat.resolve = plat->resolve;
    c->plat.connect = plat->connect;
    c->plat.send = plat->send;
    c->plat.recv = plat->recv;
    c->plat.close = plat->close;
    c->plat.clock_ms = plat->clock_ms;
    c->plat.unix_time = plat->unix_time;
    c->plat.random = plat->random;
    c->sock = -1;
    c->sock_open = c->use_tls = c->tls_open = 0;
    c->opt = 0;
    c->resp = 0;
    return NXH_OK;
}

static uint32_t pick(uint32_t v, uint32_t def, uint32_t cap) {
    if (v == 0) return def;
    return v > cap ? cap : v;
}

static int check_options(nxh_client *c, const nxh_options *o) {
    c->connect_timeout = pick(o->connect_timeout_ms, NXH_CONNECT_TIMEOUT_DEFAULT, NXH_TIMEOUT_LIMIT);
    c->io_timeout = pick(o->io_timeout_ms, NXH_IO_TIMEOUT_DEFAULT, NXH_TIMEOUT_LIMIT);
    uint32_t total = pick(o->total_timeout_ms, NXH_TOTAL_TIMEOUT_DEFAULT, NXH_TOTAL_TIMEOUT_LIMIT);

    if (o->max_redirects > NXH_REDIRECTS_LIMIT) return NXH_ERR_ARG;
    if (o->max_header_bytes > NXH_HEADER_BYTES_LIMIT) return NXH_ERR_ARG;
    if (o->max_headers > NXH_HEADERS_LIMIT) return NXH_ERR_ARG;
    c->max_redirects = o->no_redirects ? 0 : pick(o->max_redirects, NXH_REDIRECTS_DEFAULT, NXH_REDIRECTS_LIMIT);
    c->max_header_bytes = pick(o->max_header_bytes, NXH_HEADER_BYTES_DEFAULT, NXH_HEADER_BYTES_LIMIT);
    c->max_headers = pick(o->max_headers, NXH_HEADERS_DEFAULT, NXH_HEADERS_LIMIT);

    if (o->body_fn) {
        if (o->max_body == 0) return NXH_ERR_ARG;   /* streaming needs an explicit limit */
        c->max_body = o->max_body;
    } else {
        if (!o->body_buf && o->body_cap > 0) return NXH_ERR_ARG;
        c->max_body = o->body_cap;
        if (o->max_body && o->max_body < c->max_body) c->max_body = o->max_body;
    }
    c->deadline = c->plat.clock_ms(c->plat.ctx) + total;
    return NXH_OK;
}

/* Header names the library writes itself or that change the framing or
 * connection; the caller may not send them. */
static int forbidden_header(const char *n, size_t len) {
    static const char *const names[] = {
        "host", "content-length", "transfer-encoding", "connection", "te", "trailer",
        "upgrade", "keep-alive", "proxy-connection", "expect", 0
    };
    for (int i = 0; names[i]; i++) if (ieq(n, len, names[i])) return 1;
    return 0;
}

/* Sent only while the request stays on its original origin. */
static int sensitive_header(const char *n, size_t len) {
    return ieq(n, len, "authorization") || ieq(n, len, "cookie") ||
           ieq(n, len, "proxy-authorization");
}

static int check_request(const nxh_request *rq) {
    if (rq->method != NXH_GET && rq->method != NXH_POST && rq->method != NXH_HEAD) return NXH_ERR_ARG;
    if (rq->body_len > 0 && (!rq->body || rq->method != NXH_POST)) return NXH_ERR_ARG;
    if (rq->header_count > NXH_REQ_HEADERS_MAX) return NXH_ERR_ARG;
    if (rq->header_count > 0 && !rq->headers) return NXH_ERR_ARG;
    for (size_t i = 0; i < rq->header_count; i++) {
        const char *n = rq->headers[i].name, *v = rq->headers[i].value;
        if (!n || !v) return NXH_ERR_ARG;
        size_t nl = 0;
        while (n[nl]) {
            if (!is_tchar((uint8_t)n[nl])) return NXH_ERR_ARG;
            if (++nl > 256) return NXH_ERR_ARG;
        }
        if (nl == 0 || forbidden_header(n, nl)) return NXH_ERR_ARG;
        size_t vl = 0;
        while (v[vl]) {
            if (!is_field_byte((uint8_t)v[vl])) return NXH_ERR_ARG;
            if (++vl > NXH_REQ_VALUE_MAX) return NXH_ERR_ARG;
        }
    }
    return NXH_OK;
}

/* ============ Time budget ============ */

/* How long the next wait may take: the smaller of limit and what is left
 * of the total deadline. NXH_ERR_TIMEOUT when nothing is left. */
static int budget(nxh_client *c, uint32_t limit, uint32_t *out) {
    uint64_t now = c->plat.clock_ms(c->plat.ctx);
    if (now >= c->deadline) return NXH_ERR_TIMEOUT;
    uint64_t left = c->deadline - now;
    *out = left < limit ? (uint32_t)left : limit;
    return *out ? NXH_OK : NXH_ERR_TIMEOUT;
}

/* Platform results must be negative nxh codes; anything else is IO. */
static int plat_err(long r) {
    return (r < 0 && r >= NXH_ERR_RANDOM) ? (int)r : NXH_ERR_IO;
}

/* ============ Transport ============ */

static long tls_io_send(void *ctx, const uint8_t *d, size_t n) {
    nxh_client *c = (nxh_client *)ctx;
    uint32_t t;
    int rc = budget(c, c->io_timeout, &t);
    if (rc != NXH_OK) { c->io_err = rc; return -1; }
    long r = c->plat.send(c->plat.ctx, c->sock, d, n, t);
    if (r <= 0 || (size_t)r > n) { c->io_err = r < 0 ? plat_err(r) : NXH_ERR_IO; return -1; }
    return r;
}

static long tls_io_recv(void *ctx, uint8_t *b, size_t n) {
    nxh_client *c = (nxh_client *)ctx;
    uint32_t t;
    int rc = budget(c, c->io_timeout, &t);
    if (rc != NXH_OK) { c->io_err = rc; return -1; }
    long r = c->plat.recv(c->plat.ctx, c->sock, b, n, t);
    if (r < 0 || (size_t)r > n) { c->io_err = r < 0 ? plat_err(r) : NXH_ERR_IO; return -1; }
    return r;
}

static int tls_random(void *ctx, uint8_t *o, size_t n) {
    nxh_client *c = (nxh_client *)ctx;
    return c->plat.random(c->plat.ctx, o, n) == 0 ? 0 : -1;
}

/* Map an nxtls result: a transport failure keeps its own reason. */
static int tls_fail(nxh_client *c, long rc) {
    c->resp->tls_rc = (int)rc;
    if (rc == NXT_TLS_ERR_IO && c->io_err != NXH_OK) return c->io_err;
    if (rc == NXT_TLS_ERR_RANDOM) return NXH_ERR_RANDOM;
    return NXH_ERR_TLS;
}

static void conn_close(nxh_client *c) {
    if (c->tls_open) {
        c->io_err = NXH_OK;
        (void)nxt_tls_close(&c->tls);   /* close_notify; best effort at the end */
        c->tls_open = 0;
    }
    if (c->sock_open) {
        c->plat.close(c->plat.ctx, c->sock);
        c->sock_open = 0;
    }
    c->sock = -1;
    c->use_tls = 0;
    c->rx_pos = c->rx_len = 0;
    c->rx_eof = 0;
    c->tls_close_notify = 0;
}

static int conn_open(nxh_client *c, const nxh_url *u) {
    static const uint32_t cap = NXH_ADDRS_MAX;
    uint8_t addrs[NXH_ADDRS_MAX][4];
    long n;
    uint32_t t;
    int rc;

    c->rx_pos = c->rx_len = 0;
    c->rx_eof = 0;
    c->tls_close_notify = 0;
    c->use_tls = 0;

    if (u->host_is_ip) {
        copy(addrs[0], u->ip, 4);
        n = 1;
    } else {
        if ((rc = budget(c, c->connect_timeout, &t)) != NXH_OK) return rc;
        n = c->plat.resolve(c->plat.ctx, u->host, addrs, cap, t);
        if (n < 0) return plat_err(n);
        if (n == 0 || n > (long)cap) return NXH_ERR_RESOLVE;
    }

    int last = NXH_ERR_CONNECT;
    for (long i = 0; i < n; i++) {
        if ((rc = budget(c, c->connect_timeout, &t)) != NXH_OK) return rc;
        long s = c->plat.connect(c->plat.ctx, addrs[i], u->port, t);
        if (s >= 0) {
            c->sock = s;
            c->sock_open = 1;
            break;
        }
        last = plat_err(s);
        if (last == NXH_ERR_UNAVAILABLE) return last;
    }
    if (!c->sock_open) return last;

    if (!u->https) return NXH_OK;
#ifdef NXH_TESTING
    if (nxh__test_fake_tls) return NXH_OK;
#endif

    nxt_tls_config cfg;
    cfg.host = u->host;
    cfg.roots = c->opt->roots;
    cfg.now = c->plat.unix_time(c->plat.ctx);
    cfg.io.ctx = c;
    cfg.io.send = tls_io_send;
    cfg.io.recv = tls_io_recv;
    cfg.random = tls_random;
    cfg.random_ctx = c;
    cfg.alpn = "http/1.1";

    c->io_err = NXH_OK;
    c->resp->tls = 1;
    int tr = nxt_tls_connect(&c->tls, &cfg);
    copy(&c->resp->tls_info, nxt_tls_get_info(&c->tls), sizeof(nxt_tls_info));
    if (tr != NXT_TLS_OK) return tls_fail(c, tr);
    c->resp->tls_rc = NXT_TLS_OK;
    c->use_tls = 1;
    c->tls_open = 1;
    return NXH_OK;
}

static int conn_send(nxh_client *c, const uint8_t *d, size_t len) {
    if (len == 0) return NXH_OK;
    if (c->use_tls) {
        c->io_err = NXH_OK;
        long r = nxt_tls_write(&c->tls, d, len);
        if (r != (long)len) return tls_fail(c, r < 0 ? r : NXT_TLS_ERR_IO);
        return NXH_OK;
    }
    while (len > 0) {
        uint32_t t;
        int rc = budget(c, c->io_timeout, &t);
        if (rc != NXH_OK) return rc;
        long r = c->plat.send(c->plat.ctx, c->sock, d, len, t);
        if (r < 0) return plat_err(r);
        if (r == 0 || (size_t)r > len) return NXH_ERR_IO;
        d += r;
        len -= (size_t)r;
    }
    return NXH_OK;
}

/* Read more bytes into rx after moving what is left to the front.
 * Returns > 0 bytes added, 0 at the end of the stream, or an error. */
static int conn_fill(nxh_client *c) {
    if (c->rx_pos > 0) {
        size_t left = c->rx_len - c->rx_pos;
        for (size_t i = 0; i < left; i++) c->rx[i] = c->rx[c->rx_pos + i];
        c->rx_pos = 0;
        c->rx_len = left;
    }
    if (c->rx_eof) return 0;
    size_t room = sizeof(c->rx) - c->rx_len;
    if (room == 0) return NXH_ERR_ARG;     /* callers bound every read below this */

    long r;
    if (c->use_tls) {
        c->io_err = NXH_OK;
        r = nxt_tls_read(&c->tls, c->rx + c->rx_len, room);
        if (r == 0) { c->rx_eof = 1; c->tls_close_notify = 1; return 0; }
        if (r == NXT_TLS_ERR_CLOSED) { c->rx_eof = 1; return 0; }
        if (r < 0) return tls_fail(c, r);
    } else {
        uint32_t t;
        int rc = budget(c, c->io_timeout, &t);
        if (rc != NXH_OK) return rc;
        r = c->plat.recv(c->plat.ctx, c->sock, c->rx + c->rx_len, room, t);
        if (r < 0) return plat_err(r);
        if (r == 0) { c->rx_eof = 1; return 0; }
    }
    if ((size_t)r > room) return NXH_ERR_IO;
    c->rx_len += (size_t)r;
    return (int)(r > 0x7fffffff ? 0x7fffffff : r);
}

/* ============ Response head ============ */

/*
 * One line ending in CRLF, at most limit bytes with the CRLF. *line and
 * *len exclude the CRLF; the line stays valid until the next read. A
 * bare LF or a CR inside the line is bad_err, a longer line big_err, and
 * the end of the stream before the CRLF NXH_ERR_TRUNCATED.
 */
static int read_line(nxh_client *c, const uint8_t **line, size_t *len, size_t limit,
                     int big_err, int bad_err) {
    size_t scanned = 0;
    for (;;) {
        size_t avail = c->rx_len - c->rx_pos;
        const uint8_t *p = c->rx + c->rx_pos;
        for (size_t i = scanned; i < avail; i++) {
            if (i + 1 > limit) return big_err;
            if (p[i] != '\n') continue;
            if (i == 0 || p[i - 1] != '\r') return bad_err;
            for (size_t k = 0; k + 1 < i; k++) if (p[k] == '\r') return bad_err;
            *line = p;
            *len = i - 1;
            c->rx_pos += i + 1;
            return NXH_OK;
        }
        scanned = avail;
        int r = conn_fill(c);
        if (r < 0) return r == NXH_ERR_ARG ? big_err : r;
        if (r == 0) return NXH_ERR_TRUNCATED;
    }
}

/* A header line, counted against the header byte limit. */
static int read_head_line(nxh_client *c, const uint8_t **line, size_t *len) {
    if (c->hdr_used >= c->max_header_bytes) return NXH_ERR_HEADER_TOO_LARGE;
    int rc = read_line(c, line, len, c->max_header_bytes - c->hdr_used,
                       NXH_ERR_HEADER_TOO_LARGE, NXH_ERR_MALFORMED);
    if (rc == NXH_OK) c->hdr_used += *len + 2;
    return rc;
}

/* "HTTP/1.x SP 3DIGIT [SP reason]" (RFC 9112 4) */
static int read_status(nxh_client *c) {
    nxh_response *r = c->resp;
    const uint8_t *l;
    size_t n;
    int rc = read_head_line(c, &l, &n);
    if (rc != NXH_OK) return rc;
    if (n < 12) return NXH_ERR_MALFORMED;     /* "HTTP/1.1 200" is the shortest */
    static const char pre[] = "HTTP/1.";
    for (int i = 0; i < 7; i++) if (l[i] != (uint8_t)pre[i]) return NXH_ERR_MALFORMED;
    if (l[7] != '0' && l[7] != '1') {
        return is_digit(l[7]) ? NXH_ERR_UNSUPPORTED : NXH_ERR_MALFORMED;
    }
    if (l[8] != ' ') return NXH_ERR_MALFORMED;
    if (l[9] < '1' || l[9] > '5' || !is_digit(l[10]) || !is_digit(l[11])) return NXH_ERR_MALFORMED;
    if (n > 12 && l[12] != ' ') return NXH_ERR_MALFORMED;
    r->version_minor = l[7] - '0';
    r->status = (l[9] - '0') * 100 + (l[10] - '0') * 10 + (l[11] - '0');
    size_t k = 0;
    for (size_t i = 13; i < n; i++) {
        if (!is_field_byte(l[i])) return NXH_ERR_MALFORMED;
        if (k < sizeof(r->reason) - 1) r->reason[k++] = (char)l[i];
    }
    r->reason[k] = 0;
    return NXH_OK;
}

/*
 * Header fields up to the empty line (RFC 9112 5). With keep = 1 they
 * are stored in resp (the head), with keep = 0 only checked (trailers).
 * Both count against the same byte and field limits.
 */
static int read_fields(nxh_client *c, int keep) {
    nxh_response *r = c->resp;
    for (;;) {
        const uint8_t *l;
        size_t n;
        int rc = read_head_line(c, &l, &n);
        if (rc != NXH_OK) return rc;
        if (n == 0) return NXH_OK;
        if (l[0] == ' ' || l[0] == '\t') return NXH_ERR_MALFORMED;     /* obs-fold */
        if (++c->hdr_count > c->max_headers) return NXH_ERR_TOO_MANY_HEADERS;

        size_t nl = 0;
        while (nl < n && l[nl] != ':') {
            if (!is_tchar(l[nl])) return NXH_ERR_MALFORMED;   /* also space before ':' */
            nl++;
        }
        if (nl == 0 || nl == n) return NXH_ERR_MALFORMED;
        size_t vs = nl + 1, ve = n;
        while (vs < ve && (l[vs] == ' ' || l[vs] == '\t')) vs++;
        while (ve > vs && (l[ve - 1] == ' ' || l[ve - 1] == '\t')) ve--;
        for (size_t i = vs; i < ve; i++) if (!is_field_byte(l[i])) return NXH_ERR_MALFORMED;

        if (!keep) continue;
        size_t need = nl + 1 + (ve - vs) + 1;
        if (c->store_used + need > sizeof(r->store) || r->field_count >= NXH_HEADERS_LIMIT)
            return NXH_ERR_HEADER_TOO_LARGE;   /* cannot happen within the limits */
        nxh_field *f = &r->fields[r->field_count++];
        f->name = (uint16_t)c->store_used;
        copy(r->store + c->store_used, l, nl);
        c->store_used += nl;
        r->store[c->store_used++] = 0;
        f->value = (uint16_t)c->store_used;
        copy(r->store + c->store_used, l + vs, ve - vs);
        c->store_used += ve - vs;
        r->store[c->store_used++] = 0;
    }
}

const char *nxh_response_header(const nxh_response *r, const char *name) {
    if (!r || !name) return 0;
    size_t want = slen(name);
    for (size_t i = 0; i < r->field_count && i < NXH_HEADERS_LIMIT; i++) {
        const char *n = r->store + r->fields[i].name;
        size_t k = 0;
        while (k < want && n[k] && lc((uint8_t)n[k]) == lc((uint8_t)name[k])) k++;
        if (k == want && n[k] == 0) return r->store + r->fields[i].value;
    }
    return 0;
}

/* Start a new response head (after a 1xx, or for the next hop). */
static void head_reset(nxh_client *c) {
    nxh_response *r = c->resp;
    r->status = 0;
    r->version_minor = 0;
    r->reason[0] = 0;
    r->field_count = 0;
    c->hdr_used = 0;
    c->hdr_count = 0;
    c->store_used = 0;
}

/* Read the final response head, skipping up to NXH_INTERIM_LIMIT 1xx. */
static int read_head(nxh_client *c) {
    for (uint32_t interim = 0;; interim++) {
        head_reset(c);
        int rc = read_status(c);
        if (rc == NXH_OK) rc = read_fields(c, 1);
        if (rc != NXH_OK) return rc;
        if (c->resp->status >= 200) return NXH_OK;
        if (c->resp->status == 101) return NXH_ERR_UNSUPPORTED;   /* never asked to upgrade */
        if (interim + 1 >= NXH_INTERIM_LIMIT) return NXH_ERR_MALFORMED;
    }
}

enum { BODY_NONE, BODY_LENGTH, BODY_CHUNKED, BODY_CLOSE };

/* RFC 9112 6.3: how the body is delimited. */
static int framing(nxh_client *c, nxh_method m, int *mode, uint64_t *length) {
    nxh_response *r = c->resp;
    *length = 0;
    if (m == NXH_HEAD || r->status == 204 || r->status == 304) { *mode = BODY_NONE; return NXH_OK; }

    int te = 0, cl = 0;
    const char *te_val = 0;
    uint64_t cl_val = 0;
    for (size_t i = 0; i < r->field_count; i++) {
        const char *n = r->store + r->fields[i].name;
        const char *v = r->store + r->fields[i].value;
        if (ieq(n, slen(n), "transfer-encoding")) {
            te++;
            te_val = v;
        } else if (ieq(n, slen(n), "content-length")) {
            uint64_t x = 0;
            size_t k = 0;
            for (; v[k]; k++) {
                if (!is_digit((uint8_t)v[k])) return NXH_ERR_BAD_LENGTH;   /* also "5, 5" */
                uint64_t d = (uint64_t)(v[k] - '0');
                if (x > UINT64_MAX / 10 || (x == UINT64_MAX / 10 && d > UINT64_MAX % 10))
                    return NXH_ERR_BAD_LENGTH;
                x = x * 10 + d;
            }
            if (k == 0) return NXH_ERR_BAD_LENGTH;
            if (cl && x != cl_val) return NXH_ERR_BAD_LENGTH;
            cl = 1;
            cl_val = x;
        }
    }
    if (te) {
        if (cl) return NXH_ERR_BAD_LENGTH;               /* smuggling shape */
        if (r->version_minor == 0) return NXH_ERR_BAD_LENGTH;
        if (te > 1 || !ieq(te_val, slen(te_val), "chunked")) return NXH_ERR_UNSUPPORTED;
        *mode = BODY_CHUNKED;
        return NXH_OK;
    }
    if (cl) {
        if (cl_val > c->max_body) return NXH_ERR_BODY_TOO_LARGE;
        *mode = BODY_LENGTH;
        *length = cl_val;
        return NXH_OK;
    }
    *mode = BODY_CLOSE;
    return NXH_OK;
}

/* ============ Response body ============ */

static int deliver(nxh_client *c, const uint8_t *d, size_t n) {
    nxh_response *r = c->resp;
    if (n == 0) return NXH_OK;
    if (r->body_len > c->max_body || n > c->max_body - r->body_len) return NXH_ERR_BODY_TOO_LARGE;
    if (c->opt->body_fn) {
        if (c->opt->body_fn(c->opt->body_ctx, d, n) != 0) return NXH_ERR_SINK;
    } else {
        copy(c->opt->body_buf + r->body_len, d, n);
    }
    r->body_len += n;
    return NXH_OK;
}

/* Exactly len bytes of body. */
static int body_length(nxh_client *c, uint64_t len) {
    while (len > 0) {
        if (c->rx_pos == c->rx_len) {
            int r = conn_fill(c);
            if (r < 0) return r;
            if (r == 0) return NXH_ERR_TRUNCATED;
        }
        size_t avail = c->rx_len - c->rx_pos;
        size_t take = (uint64_t)avail < len ? avail : (size_t)len;
        int rc = deliver(c, c->rx + c->rx_pos, take);
        if (rc != NXH_OK) return rc;
        c->rx_pos += take;
        len -= take;
    }
    return NXH_OK;
}

/* Everything until the connection ends. Over TLS the end must be the
 * server's close_notify, or the body may have been cut short. */
static int body_close(nxh_client *c) {
    for (;;) {
        int rc = deliver(c, c->rx + c->rx_pos, c->rx_len - c->rx_pos);
        if (rc != NXH_OK) return rc;
        c->rx_pos = c->rx_len;
        int r = conn_fill(c);
        if (r < 0) return r;
        if (r == 0) return (c->use_tls && !c->tls_close_notify) ? NXH_ERR_TRUNCATED : NXH_OK;
    }
}

/* RFC 9112 7.1: chunk-size [ext] CRLF data CRLF ... 0 [ext] CRLF trailers CRLF */
static int body_chunked(nxh_client *c) {
    for (;;) {
        const uint8_t *l;
        size_t n;
        int rc = read_line(c, &l, &n, NXH_CHUNK_LINE_MAX, NXH_ERR_BAD_CHUNK, NXH_ERR_BAD_CHUNK);
        if (rc != NXH_OK) return rc;

        uint64_t size = 0;
        size_t i = 0;
        for (; i < n; i++) {
            int v = hex_val(l[i]);
            if (v < 0) break;
            if (size > (UINT64_MAX >> 4)) return NXH_ERR_BAD_CHUNK;
            size = (size << 4) | (uint64_t)v;
        }
        if (i == 0) return NXH_ERR_BAD_CHUNK;
        while (i < n && (l[i] == ' ' || l[i] == '\t')) i++;
        if (i < n) {
            if (l[i] != ';') return NXH_ERR_BAD_CHUNK;
            for (; i < n; i++) if (!is_field_byte(l[i])) return NXH_ERR_BAD_CHUNK;
        }
        if (size == 0) break;
        if (size > c->max_body - c->resp->body_len) return NXH_ERR_BODY_TOO_LARGE;
        rc = body_length(c, size);
        if (rc != NXH_OK) return rc;

        while (c->rx_len - c->rx_pos < 2) {
            int r = conn_fill(c);
            if (r < 0) return r;
            if (r == 0) return NXH_ERR_TRUNCATED;
        }
        if (c->rx[c->rx_pos] != '\r' || c->rx[c->rx_pos + 1] != '\n') return NXH_ERR_BAD_CHUNK;
        c->rx_pos += 2;
    }
    /* Trailer fields share the header limits and are checked, not kept. */
    return read_fields(c, 0);
}

/* ============ Request ============ */

typedef struct { uint8_t *b; size_t n, cap; int over; } wbuf;

static void w_bytes(wbuf *w, const char *s, size_t len) {
    if (w->over || len > w->cap - w->n) { w->over = 1; return; }
    copy(w->b + w->n, s, len);
    w->n += len;
}
static void w_str(wbuf *w, const char *s) { w_bytes(w, s, slen(s)); }
static void w_dec(wbuf *w, uint64_t v) {
    char d[24];
    int k = 0;
    do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 20);
    char o[24];
    int j = 0;
    while (k > 0) o[j++] = d[--k];
    w_bytes(w, o, (size_t)j);
}

static const char *method_str(nxh_method m) {
    return m == NXH_POST ? "POST" : m == NXH_HEAD ? "HEAD" : "GET";
}

static int has_header(const nxh_request *rq, const char *lit) {
    for (size_t i = 0; i < rq->header_count; i++)
        if (ieq(rq->headers[i].name, slen(rq->headers[i].name), lit)) return 1;
    return 0;
}

static int build_request(nxh_client *c, const nxh_url *u, nxh_method m, const nxh_request *rq,
                         int same_origin, size_t body_len, size_t *out_len) {
    wbuf w = { c->req, 0, sizeof(c->req), 0 };
    w_str(&w, method_str(m));
    w_str(&w, " ");
    w_str(&w, u->target);
    w_str(&w, " HTTP/1.1\r\nHost: ");
    w_str(&w, u->host);
    if (u->port != (u->https ? 443 : 80)) { w_str(&w, ":"); w_dec(&w, u->port); }
    w_str(&w, "\r\n");
    for (size_t i = 0; i < rq->header_count; i++) {
        const char *n = rq->headers[i].name;
        if (!same_origin && sensitive_header(n, slen(n))) continue;
        w_str(&w, n);
        w_str(&w, ": ");
        w_str(&w, rq->headers[i].value);
        w_str(&w, "\r\n");
    }
    if (!has_header(rq, "user-agent")) w_str(&w, "User-Agent: nxhttp/1.0 (NeolyxOS)\r\n");
    if (!has_header(rq, "accept")) w_str(&w, "Accept: */*\r\n");
    if (m == NXH_POST) { w_str(&w, "Content-Length: "); w_dec(&w, body_len); w_str(&w, "\r\n"); }
    w_str(&w, "Connection: close\r\n\r\n");
    if (w.over) return NXH_ERR_REQUEST_TOO_LARGE;
    *out_len = w.n;
    return NXH_OK;
}

static int is_redirect(int status) {
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

/* ============ Main loop ============ */

int nxh_request_run(nxh_client *c, const nxh_request *rq, const nxh_options *opt,
                    nxh_response *resp) {
    if (!c || !rq || !opt || !resp || !rq->url || !c->plat.clock_ms) return NXH_ERR_ARG;
    zero(resp, sizeof(*resp));
    resp->tls_info.alert_sent = -1;
    resp->tls_info.alert_received = -1;
    resp->tls_info.cert_failed_index = -1;
    c->opt = opt;
    c->resp = resp;
    c->sock = -1;
    c->sock_open = c->use_tls = c->tls_open = 0;

    int rc = check_options(c, opt);
    if (rc == NXH_OK) rc = check_request(rq);
    if (rc != NXH_OK) { log_err(c, "request refused", rc); return rc; }

    nxh_url *cur = &c->urls[0], *next = &c->urls[1], *orig = &c->urls[2];
    size_t ul = slen(rq->url);
    rc = nxh_url_parse(rq->url, ul, orig);
    if (rc == NXH_OK) rc = nxh_url_parse(rq->url, ul, cur);
    if (rc != NXH_OK) { log_err(c, "URL refused", rc); return rc; }

    nxh_method method = rq->method;
    const uint8_t *body = rq->body;
    size_t body_len = rq->body_len;

    for (;;) {
        (void)nxh_url_format(cur, resp->url, sizeof(resp->url));
        resp->tls = 0;
        int fake = 0;
#ifdef NXH_TESTING
        fake = nxh__test_fake_tls;
#endif
        if (cur->https && !opt->roots && !fake) { rc = NXH_ERR_NO_ROOTS; break; }

        log_url(c, method == NXH_POST ? "POST " : method == NXH_HEAD ? "HEAD " : "GET ", cur, "");
        size_t head_len;
        rc = build_request(c, cur, method, rq, nxh_url_same_origin(cur, orig), body_len, &head_len);
        if (rc != NXH_OK) break;
        rc = conn_open(c, cur);
        if (rc != NXH_OK) break;
        rc = conn_send(c, c->req, head_len);
        if (rc == NXH_OK) rc = conn_send(c, body, body_len);
        if (rc == NXH_OK) rc = read_head(c);
        if (rc != NXH_OK) break;

        const char *loc = nxh_response_header(resp, "location");
        if (is_redirect(resp->status) && loc && !opt->no_redirects) {
            if (resp->redirects >= c->max_redirects) { rc = NXH_ERR_TOO_MANY_REDIRECTS; break; }
            int urc = nxh_url_resolve(cur, loc, slen(loc), next);
            if (urc != NXH_OK) {
                log_err(c, "redirect Location refused", urc);
                rc = NXH_ERR_BAD_REDIRECT;
                break;
            }
            if (cur->https && !next->https) {
                log_url(c, "refused redirect from https to ", next, "");
                rc = NXH_ERR_REDIRECT_DOWNGRADE;
                break;
            }
            /* RFC 9110 15.4: 303 continues as GET; 301/302 after POST
             * do too, as every browser does; 307/308 keep everything. */
            if (resp->status == 303 ? method != NXH_HEAD
                                    : (method == NXH_POST && (resp->status == 301 || resp->status == 302))) {
                method = NXH_GET;
                body = 0;
                body_len = 0;
            }
            conn_close(c);
            resp->redirects++;
            {
                size_t n = 0;
                if (opt->log) {
                    log_put(c, &n, "nxhttp: redirect ");
                    log_dec(c, &n, resp->status);
                    log_end(c, n);
                }
            }
            nxh_url *t = cur;
            cur = next;
            next = t;
            continue;
        }

        int mode;
        uint64_t length;
        rc = framing(c, method, &mode, &length);
        if (rc == NXH_OK) {
            if (mode == BODY_LENGTH) rc = body_length(c, length);
            else if (mode == BODY_CHUNKED) rc = body_chunked(c);
            else if (mode == BODY_CLOSE) rc = body_close(c);
        }
        break;
    }

    conn_close(c);
    if (rc != NXH_OK) {
        log_err(c, "request failed", rc);
    } else if (opt->log) {
        size_t n = 0;
        log_put(c, &n, "nxhttp: status ");
        log_dec(c, &n, resp->status);
        log_put(c, &n, ", ");
        log_dec(c, &n, (int64_t)resp->body_len);
        log_put(c, &n, " body bytes");
        log_end(c, n);
    }
    return rc;
}
