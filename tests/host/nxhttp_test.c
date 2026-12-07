/*
 * Host test: lib/nxhttp, the HTTP/1.1 client.
 *
 * The client runs against a mock platform (in-memory sockets, a virtual
 * clock) that plays canned server answers, whole or one byte per read:
 *   - URL parsing and refusal (IDN, userinfo, IPv6, ambiguous numeric
 *     hosts, bad ports, bad bytes) and RFC 3986 5.4.1 reference resolution
 *   - request bytes on the wire (Host, defaults, Content-Length, caller
 *     headers) and refusal of forbidden or injected request headers
 *   - Content-Length, chunked (extensions, trailers) and close-delimited
 *     bodies, HEAD/204/304, 1xx interim responses
 *   - truncated, oversized and malformed heads and chunked bodies,
 *     conflicting framing (TE + CL, two lengths), unsupported codings
 *   - redirects: relative Location, method rewriting, limits and loops,
 *     https -> http refused, credentials dropped across origins
 *   - connect, I/O and total timeouts on the virtual clock; every socket
 *     is closed after every request
 *
 * Built with -DNXH_TESTING (lib/nxhttp/Makefile "make test", and
 * scripts/run_host_tests.sh): https URLs then run without TLS so redirect
 * rules can be tested with canned answers. Real TLS is covered by
 * tlstest in QEMU.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nxhttp/http.h"
#include "../../lib/nxhttp/src/internal.h"

static int g_checks, g_failed;

#define CHECK(cond) do {                                                      \
    g_checks++;                                                               \
    if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

#define CHECK_RC(got, want) do {                                              \
    int g_ = (got), w_ = (want);                                              \
    g_checks++;                                                               \
    if (g_ != w_) { g_failed++; printf("  FAIL %s:%d: got %d (%s), want %d (%s)\n", __FILE__, \
                    __LINE__, g_, nxh_err_str(g_), w_, nxh_err_str(w_)); }    \
} while (0)

/* ============ Mock platform ============ */

#define SERVERS 6
#define CONNS   64

typedef struct {
    const char *host;           /* name the mock DNS knows, or NULL */
    uint8_t ip[4];
    uint16_t port;
    const char *resp;           /* canned answer */
    size_t resp_len;            /* 0 = strlen(resp) */
    size_t step;                /* bytes per recv, 0 = as many as fit */
    int silent;                 /* recv never gets data */
    uint32_t drip_ms;           /* virtual time per recv */
    int refuse;                 /* connect fails with NXH_ERR_CONNECT */
} server;

typedef struct {
    int server;
    int open;
    size_t sent_len;
    char sent[8192];
    size_t pos;                 /* in the server's answer */
} conn;

static server g_srv[SERVERS];
static int g_nsrv;
static conn g_conn[CONNS];
static int g_nconn;
static uint64_t g_clock;
static uint32_t g_max_wait;     /* longest timeout the client gave the platform */
static int g_resolves;
static int g_extra_addr;        /* resolve returns a refusing address first */

static void mock_reset(void) {
    memset(g_srv, 0, sizeof(g_srv));
    memset(g_conn, 0, sizeof(g_conn));
    g_nsrv = g_nconn = 0;
    g_clock = 1000;
    g_max_wait = 0;
    g_resolves = 0;
    g_extra_addr = 0;
}

static server *add_server(const char *host, uint8_t last, uint16_t port, const char *resp) {
    server *s = &g_srv[g_nsrv++];
    s->host = host;
    s->ip[0] = 10; s->ip[1] = 0; s->ip[2] = 0; s->ip[3] = last;
    s->port = port;
    s->resp = resp;
    return s;
}

static void note_wait(uint32_t t) { if (t > g_max_wait) g_max_wait = t; }

static long m_resolve(void *ctx, const char *host, uint8_t (*out)[4], uint32_t cap, uint32_t t) {
    (void)ctx;
    note_wait(t);
    g_resolves++;
    for (int i = 0; i < g_nsrv; i++) {
        if (g_srv[i].host && strcmp(g_srv[i].host, host) == 0) {
            uint32_t n = 0;
            if (g_extra_addr && cap > 1) {
                out[n][0] = 192; out[n][1] = 0; out[n][2] = 2; out[n][3] = 1;   /* refuses */
                n++;
            }
            memcpy(out[n++], g_srv[i].ip, 4);
            return n;
        }
    }
    return NXH_ERR_RESOLVE;
}

static long m_connect(void *ctx, const uint8_t addr[4], uint16_t port, uint32_t t) {
    (void)ctx;
    note_wait(t);
    for (int i = 0; i < g_nsrv; i++) {
        if (memcmp(g_srv[i].ip, addr, 4) == 0 && g_srv[i].port == port) {
            if (g_srv[i].refuse) return NXH_ERR_CONNECT;
            if (g_nconn >= CONNS) return NXH_ERR_IO;
            conn *c = &g_conn[g_nconn];
            memset(c, 0, sizeof(*c));
            c->server = i;
            c->open = 1;
            return g_nconn++;
        }
    }
    return NXH_ERR_CONNECT;
}

static long m_send(void *ctx, long s, const uint8_t *d, size_t n, uint32_t t) {
    (void)ctx;
    note_wait(t);
    conn *c = &g_conn[s];
    if (!c->open) return NXH_ERR_IO;
    if (n > 7) n = 7;                          /* short writes */
    if (c->sent_len + n < sizeof(c->sent)) memcpy(c->sent + c->sent_len, d, n);
    c->sent_len += n;
    return (long)n;
}

static long m_recv(void *ctx, long s, uint8_t *b, size_t cap, uint32_t t) {
    (void)ctx;
    note_wait(t);
    conn *c = &g_conn[s];
    if (!c->open) return NXH_ERR_IO;
    server *sv = &g_srv[c->server];
    if (sv->silent) { g_clock += t; return NXH_ERR_TIMEOUT; }
    if (sv->drip_ms) {
        if (sv->drip_ms > t) { g_clock += t; return NXH_ERR_TIMEOUT; }
        g_clock += sv->drip_ms;
    }
    size_t total = sv->resp_len ? sv->resp_len : strlen(sv->resp);
    size_t left = total - c->pos;
    if (left == 0) return 0;
    size_t n = left < cap ? left : cap;
    if (sv->step && n > sv->step) n = sv->step;
    memcpy(b, sv->resp + c->pos, n);
    c->pos += n;
    return (long)n;
}

static void m_close(void *ctx, long s) { (void)ctx; g_conn[s].open = 0; }
static uint64_t m_clock(void *ctx) { (void)ctx; return g_clock; }
static int64_t m_unix(void *ctx) { (void)ctx; return 1767225600; }
static int m_random(void *ctx, uint8_t *o, size_t n) { (void)ctx; memset(o, 0x5a, n); return 0; }

static int open_conns(void) {
    int n = 0;
    for (int i = 0; i < g_nconn; i++) n += g_conn[i].open;
    return n;
}

/* ============ Helpers ============ */

static nxh_client g_client;
static nxh_response g_resp;
static uint8_t g_body[1 << 16];
static char g_log[64][256];
static int g_nlog;

static void log_cb(void *ctx, const char *line) {
    (void)ctx;
    if (g_nlog < 64) snprintf(g_log[g_nlog++], sizeof(g_log[0]), "%s", line);
}

static void default_opts(nxh_options *o) {
    memset(o, 0, sizeof(*o));
    o->body_buf = g_body;
    o->body_cap = sizeof(g_body);
    o->log = log_cb;
}

static int run_opts(nxh_method m, const char *url, const nxh_options *o) {
    nxh_request rq;
    memset(&rq, 0, sizeof(rq));
    rq.method = m;
    rq.url = url;
    g_nlog = 0;
    int rc = nxh_request_run(&g_client, &rq, o, &g_resp);
    CHECK(open_conns() == 0);
    return rc;
}

static int run(const char *url) {
    nxh_options o;
    default_opts(&o);
    return run_opts(NXH_GET, url, &o);
}

/* One server answering resp at http://srv/ */
static int one(const char *resp) {
    mock_reset();
    add_server("srv", 1, 80, resp);
    return run("http://srv/");
}

static int one_step(const char *resp, size_t step) {
    mock_reset();
    add_server("srv", 1, 80, resp)->step = step;
    return run("http://srv/");
}

static int body_is(const char *s) {
    return g_resp.body_len == strlen(s) && memcmp(g_body, s, strlen(s)) == 0;
}

/* ============ URL ============ */

static int url_rc(const char *s) {
    nxh_url u;
    return nxh_url_parse(s, strlen(s), &u);
}

static void test_url(void) {
    nxh_url u;
    printf("url\n");
    CHECK_RC(nxh_url_parse("HTTP://Example.COM", 18, &u), NXH_OK);
    CHECK(!u.https && u.port == 80 && strcmp(u.host, "example.com") == 0 && strcmp(u.target, "/") == 0);
    const char *s = "https://a.b:8443/x/../y/./z?q=1/../2#frag";
    CHECK_RC(nxh_url_parse(s, strlen(s), &u), NXH_OK);
    CHECK(u.https && u.port == 8443 && strcmp(u.target, "/y/z?q=1/../2") == 0);
    CHECK_RC(nxh_url_parse("http://1.2.3.4/", 15, &u), NXH_OK);
    CHECK(u.host_is_ip && u.ip[0] == 1 && u.ip[3] == 4);
    CHECK_RC(nxh_url_parse("http://255.0.10.0:/", 19, &u), NXH_OK);
    CHECK(u.host_is_ip && u.ip[0] == 255 && u.ip[2] == 10 && u.port == 80);
    CHECK_RC(nxh_url_parse("http://www.example.com./a", 25, &u), NXH_OK);
    CHECK(strcmp(u.host, "www.example.com") == 0);
    CHECK_RC(nxh_url_parse("http://h?x=1", 12, &u), NXH_OK);
    CHECK(strcmp(u.target, "/?x=1") == 0);
    CHECK_RC(nxh_url_parse("http://xn--bcher-kva.example/", 29, &u), NXH_OK);
    CHECK_RC(nxh_url_parse("https://h:65535/%41%7e", 22, &u), NXH_OK);
    CHECK(u.port == 65535);

    char buf[64];
    CHECK_RC(nxh_url_parse("https://H:8443/a?b", 18, &u), NXH_OK);
    CHECK(nxh_url_format(&u, buf, sizeof(buf)) == 18 && strcmp(buf, "https://h:8443/a?b") == 0);
    CHECK(nxh_url_format(&u, buf, 10) == 0 && buf[0] == 0);

    CHECK_RC(url_rc("ftp://h/"), NXH_ERR_URL_SCHEME);
    CHECK_RC(url_rc("javascript:alert(1)"), NXH_ERR_URL_SCHEME);
    CHECK_RC(url_rc("http://b\xc3\xbc" "cher.de/"), NXH_ERR_URL_IDN);
    CHECK_RC(url_rc("http://user:pw@h/"), NXH_ERR_URL_USERINFO);
    CHECK_RC(url_rc("http://evil.com@good.com/"), NXH_ERR_URL_USERINFO);
    CHECK_RC(url_rc("http://[::1]/"), NXH_ERR_URL_IPV6);
    static const char *const bad[] = {
        "http:/h", "http://", "http:///x", "h", "://h", "http//h", "http://h:0/", "http://h:65536/",
        "http://h:123456/", "http://h:8a/", "http://h:1:2/", "http://-a.com/", "http://a-.com/",
        "http://a..b/", "http://.a/", "http://a_b.com/", "http://a%41.com/", "http://010.0.0.1/",
        "http://0x7f.0.0.1/", "http://2130706433/", "http://1.2.3/", "http://1.2.3.4.5/",
        "http://256.1.1.1/", "http://1.2.3.04/", "http://a.1/", "http://h/a b", "http://h/%zz",
        "http://h/%4", "http://h/a\\b", "http://h\\x/", "http://h/\x01", "http://h/\x7f",
        "http://h/\xc3\xa9", "http://h/a\r\nX: y", " http://h/", "http://h/ ", 0
    };
    for (int i = 0; bad[i]; i++) {
        int rc = url_rc(bad[i]);
        if (rc != NXH_ERR_URL) printf("  url %d \"%s\" -> %d\n", i, bad[i], rc);
        CHECK_RC(rc, NXH_ERR_URL);
    }
    char longh[400] = "http://";
    for (int i = 0; i < 64; i++) strcat(longh, "a");
    strcat(longh, ".com/");
    CHECK_RC(url_rc(longh), NXH_ERR_URL);                  /* 64-byte label */
    strcpy(longh, "http://");
    for (int i = 0; i < 42; i++) strcat(longh, "abcde.");
    strcat(longh, "abcdefghijkl/");                        /* 264-byte host */
    CHECK_RC(url_rc(longh), NXH_ERR_URL);
    char *huge = malloc(NXH_URL_MAX + 64);
    strcpy(huge, "http://h/");
    memset(huge + 9, 'a', NXH_URL_MAX);
    huge[NXH_URL_MAX + 9] = 0;
    CHECK_RC(url_rc(huge), NXH_ERR_URL);
    free(huge);
    CHECK_RC(nxh_url_parse(0, 3, &u), NXH_ERR_ARG);
}

static void test_url_resolve(void) {
    printf("url resolve (RFC 3986 5.4.1)\n");
    nxh_url base, out;
    CHECK_RC(nxh_url_parse("http://a/b/c/d;p?q", 18, &base), NXH_OK);
    static const char *const cases[][2] = {
        { "g", "http://a/b/c/g" }, { "./g", "http://a/b/c/g" }, { "g/", "http://a/b/c/g/" },
        { "/g", "http://a/g" }, { "//g", "http://g/" }, { "?y", "http://a/b/c/d;p?y" },
        { "g?y", "http://a/b/c/g?y" }, { "#s", "http://a/b/c/d;p?q" }, { "g#s", "http://a/b/c/g" },
        { "g?y#s", "http://a/b/c/g?y" }, { ";x", "http://a/b/c/;x" }, { "g;x", "http://a/b/c/g;x" },
        { "", "http://a/b/c/d;p?q" }, { ".", "http://a/b/c/" }, { "./", "http://a/b/c/" },
        { "..", "http://a/b/" }, { "../", "http://a/b/" }, { "../g", "http://a/b/g" },
        { "../..", "http://a/" }, { "../../", "http://a/" }, { "../../g", "http://a/g" },
        { "../../../g", "http://a/g" }, { "../../../../g", "http://a/g" }, { "/./g", "http://a/g" },
        { "/../g", "http://a/g" }, { "g.", "http://a/b/c/g." }, { ".g", "http://a/b/c/.g" },
        { "g..", "http://a/b/c/g.." }, { "..g", "http://a/b/c/..g" }, { "./../g", "http://a/b/g" },
        { "./g/.", "http://a/b/c/g/" }, { "g/./h", "http://a/b/c/g/h" }, { "g/../h", "http://a/b/c/h" },
        { "g;x=1/./y", "http://a/b/c/g;x=1/y" }, { "g;x=1/../y", "http://a/b/c/y" },
        { "g?y/./x", "http://a/b/c/g?y/./x" }, { "https://x:9/z", "https://x:9/z" },
        { "HTTP://X", "http://x/" }, { 0, 0 }
    };
    char buf[256];
    for (int i = 0; cases[i][0]; i++) {
        int rc = nxh_url_resolve(&base, cases[i][0], strlen(cases[i][0]), &out);
        nxh_url_format(&out, buf, sizeof(buf));
        int ok = rc == NXH_OK && strcmp(buf, cases[i][1]) == 0;
        if (!ok) printf("  resolve \"%s\" -> %d \"%s\", want \"%s\"\n", cases[i][0], rc, buf, cases[i][1]);
        CHECK(ok);
    }
    nxh_url hb;
    CHECK_RC(nxh_url_parse("https://s:444/p/q", 17, &hb), NXH_OK);
    CHECK_RC(nxh_url_resolve(&hb, "//t/x", 5, &out), NXH_OK);
    CHECK(out.https && out.port == 443 && strcmp(out.host, "t") == 0);
    CHECK_RC(nxh_url_resolve(&hb, "r", 1, &out), NXH_OK);
    CHECK(out.https && out.port == 444 && strcmp(out.target, "/p/r") == 0);
    CHECK_RC(nxh_url_resolve(&base, "javascript:x", 12, &out), NXH_ERR_URL_SCHEME);
    CHECK_RC(nxh_url_resolve(&base, "//[::1]/", 8, &out), NXH_ERR_URL_IPV6);
    CHECK_RC(nxh_url_resolve(&base, "//u@h/", 6, &out), NXH_ERR_URL_USERINFO);
    CHECK_RC(nxh_url_resolve(&base, "a b", 3, &out), NXH_ERR_URL);
    CHECK_RC(nxh_url_resolve(&base, "/\xc3\xa9", 3, &out), NXH_ERR_URL);
    CHECK_RC(nxh_url_resolve(&base, "x", 1, &base), NXH_ERR_ARG);
    CHECK(nxh_url_same_origin(&base, &base));
    CHECK(!nxh_url_same_origin(&base, &hb));
}

/* ============ Requests and bodies ============ */

static const char OK_HELLO[] =
    "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nX-Pad:   spaced value \t \r\n"
    "Content-Length: 5\r\n\r\nhello";

static void test_basic(void) {
    printf("basic responses\n");
    CHECK_RC(one(OK_HELLO), NXH_OK);
    CHECK(g_resp.status == 200 && g_resp.version_minor == 1 && strcmp(g_resp.reason, "OK") == 0);
    CHECK(body_is("hello"));
    CHECK(g_resp.field_count == 3);
    CHECK(nxh_response_header(&g_resp, "content-type") &&
          strcmp(nxh_response_header(&g_resp, "CONTENT-TYPE"), "text/plain") == 0);
    CHECK(strcmp(nxh_response_header(&g_resp, "x-pad"), "spaced value") == 0);
    CHECK(nxh_response_header(&g_resp, "x-missing") == 0);
    CHECK(strcmp(g_resp.url, "http://srv/") == 0 && g_resp.redirects == 0 && !g_resp.tls);
    const char *want = "GET / HTTP/1.1\r\nHost: srv\r\nUser-Agent: nxhttp/1.0 (NeolyxOS)\r\n"
                       "Accept: */*\r\nConnection: close\r\n\r\n";
    CHECK(g_conn[0].sent_len == strlen(want) && memcmp(g_conn[0].sent, want, strlen(want)) == 0);
    CHECK(g_nlog >= 2 && strstr(g_log[0], "GET http://srv/") && strstr(g_log[g_nlog - 1], "status 200"));

    CHECK_RC(one_step(OK_HELLO, 1), NXH_OK);
    CHECK(body_is("hello"));

    /* chunked, one byte per read, with extensions and trailers */
    const char *ch = "HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\n\r\n"
                     "5;name=\"v\"\r\nhello\r\n1A \r\n abcdefghijklmnopqrstuvwxy\r\n"
                     "0\r\nX-Trailer: 1\r\n\r\n";
    CHECK_RC(one_step(ch, 1), NXH_OK);
    CHECK(body_is("hello abcdefghijklmnopqrstuvwxy"));
    CHECK_RC(one(ch), NXH_OK);
    CHECK(body_is("hello abcdefghijklmnopqrstuvwxy"));

    /* close-delimited, HTTP/1.0 */
    CHECK_RC(one_step("HTTP/1.0 200 OK\r\n\r\nuntil the end", 3), NXH_OK);
    CHECK(body_is("until the end") && g_resp.version_minor == 0);

    /* no reason phrase; empty body */
    CHECK_RC(one("HTTP/1.1 404\r\nContent-Length: 0\r\n\r\n"), NXH_OK);
    CHECK(g_resp.status == 404 && g_resp.reason[0] == 0 && g_resp.body_len == 0);

    /* 204 / 304 have no body even with bytes after the head */
    CHECK_RC(one("HTTP/1.1 204 No Content\r\n\r\ngarbage"), NXH_OK);
    CHECK(g_resp.status == 204 && g_resp.body_len == 0);
    CHECK_RC(one("HTTP/1.1 304 Not Modified\r\nContent-Length: 99\r\n\r\n"), NXH_OK);
    CHECK(g_resp.body_len == 0);

    /* 1xx interim answers are skipped */
    CHECK_RC(one_step("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 103 Early Hints\r\nLink: </a>\r\n\r\n"
                      "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", 2), NXH_OK);
    CHECK(g_resp.status == 200 && body_is("ok") && g_resp.field_count == 1);
    /* ...but not forever */
    {
        static char many[2048];
        many[0] = 0;
        for (int i = 0; i < 9; i++) strcat(many, "HTTP/1.1 100 Continue\r\n\r\n");
        strcat(many, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        CHECK_RC(one(many), NXH_ERR_MALFORMED);
    }

    /* HEAD: Content-Length describes GET, nothing is read */
    {
        mock_reset();
        add_server("srv", 1, 80, "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n");
        nxh_options o;
        default_opts(&o);
        CHECK_RC(run_opts(NXH_HEAD, "http://srv/x?y", &o), NXH_OK);
        CHECK(g_resp.body_len == 0);
        CHECK(strncmp(g_conn[0].sent, "HEAD /x?y HTTP/1.1\r\n", 20) == 0);
    }

    /* identical Content-Length twice is fine */
    CHECK_RC(one("HTTP/1.1 200 OK\r\nContent-Length: 2\r\ncontent-length: 2\r\n\r\nab"), NXH_OK);

    /* IP literal: no DNS; non-default port in Host */
    mock_reset();
    add_server(0, 7, 8080, OK_HELLO);
    CHECK_RC(run("http://10.0.0.7:8080/p"), NXH_OK);
    CHECK(g_resolves == 0 && strstr(g_conn[0].sent, "Host: 10.0.0.7:8080\r\n"));
}

static void test_post(void) {
    printf("POST and caller headers\n");
    mock_reset();
    add_server("api", 2, 80, "HTTP/1.1 201 Created\r\nContent-Length: 0\r\n\r\n");
    nxh_header h[] = { { "Content-Type", "application/json" }, { "User-Agent", "zepra/0.1" },
                       { "X-Utf8", "caf\xc3\xa9" } };
    nxh_request rq = { NXH_POST, "http://api/v1/items", h, 3, (const uint8_t *)"{\"a\":1}", 7 };
    nxh_options o;
    default_opts(&o);
    CHECK_RC(nxh_request_run(&g_client, &rq, &o, &g_resp), NXH_OK);
    const char *want = "POST /v1/items HTTP/1.1\r\nHost: api\r\nContent-Type: application/json\r\n"
                       "User-Agent: zepra/0.1\r\nX-Utf8: caf\xc3\xa9\r\nAccept: */*\r\n"
                       "Content-Length: 7\r\nConnection: close\r\n\r\n{\"a\":1}";
    CHECK(g_conn[0].sent_len == strlen(want) && memcmp(g_conn[0].sent, want, strlen(want)) == 0);
    CHECK(g_resp.status == 201);

    /* POST without a body still says Content-Length: 0 */
    mock_reset();
    add_server("api", 2, 80, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    nxh_request rq0 = { NXH_POST, "http://api/", 0, 0, 0, 0 };
    CHECK_RC(nxh_request_run(&g_client, &rq0, &o, &g_resp), NXH_OK);
    CHECK(strstr(g_conn[0].sent, "Content-Length: 0\r\n") != 0);

    /* refused before any connection */
    static const nxh_header bad[][1] = {
        { { "Host", "evil" } }, { { "content-length", "5" } }, { { "Transfer-Encoding", "chunked" } },
        { { "Connection", "keep-alive" } }, { { "Upgrade", "h2c" } }, { { "Expect", "100-continue" } },
        { { "TE", "trailers" } }, { { "X-A", "1\r\nX-Injected: 1" } }, { { "X-A", "a\nb" } },
        { { "X-A", "a\x01" } }, { { "X A", "1" } }, { { "X:A", "1" } }, { { "", "1" } },
        { { "X-\xc3\xa9", "1" } }, { { 0, "1" } }, { { "X", 0 } },
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        mock_reset();
        add_server("api", 2, 80, OK_HELLO);
        nxh_request r = { NXH_GET, "http://api/", bad[i], 1, 0, 0 };
        CHECK_RC(nxh_request_run(&g_client, &r, &o, &g_resp), NXH_ERR_ARG);
        CHECK(g_nconn == 0);
    }
    {
        mock_reset();
        add_server("api", 2, 80, OK_HELLO);
        nxh_request r = { NXH_GET, "http://api/", 0, 0, (const uint8_t *)"x", 1 };
        CHECK_RC(nxh_request_run(&g_client, &r, &o, &g_resp), NXH_ERR_ARG);   /* body on GET */
        nxh_request r2 = { NXH_POST, "http://api/", 0, 0, 0, 5 };
        CHECK_RC(nxh_request_run(&g_client, &r2, &o, &g_resp), NXH_ERR_ARG);  /* NULL body */
        nxh_request r3 = { (nxh_method)7, "http://api/", 0, 0, 0, 0 };
        CHECK_RC(nxh_request_run(&g_client, &r3, &o, &g_resp), NXH_ERR_ARG);
        nxh_request r4 = { NXH_GET, "http://api/", 0, 3, 0, 0 };
        CHECK_RC(nxh_request_run(&g_client, &r4, &o, &g_resp), NXH_ERR_ARG);
        CHECK(g_nconn == 0);
    }
    /* request head too large */
    {
        static char big[NXH_REQ_VALUE_MAX + 1];
        memset(big, 'v', NXH_REQ_VALUE_MAX);
        nxh_header hh[2] = { { "X-1", big }, { "X-2", big } };
        mock_reset();
        add_server("api", 2, 80, OK_HELLO);
        nxh_request r = { NXH_GET, "http://api/", hh, 2, 0, 0 };
        CHECK_RC(nxh_request_run(&g_client, &r, &o, &g_resp), NXH_ERR_REQUEST_TOO_LARGE);
        CHECK(g_nconn == 0);
    }
}

static void test_truncated(void) {
    printf("truncated responses\n");
    CHECK_RC(one(""), NXH_ERR_TRUNCATED);
    CHECK_RC(one("HTTP/1.1 200 OK\r\nContent-Le"), NXH_ERR_TRUNCATED);
    CHECK_RC(one("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n"), NXH_ERR_TRUNCATED);
    CHECK_RC(one_step("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhello", 4), NXH_ERR_TRUNCATED);
    CHECK(g_resp.body_len == 5);
    CHECK_RC(one("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhel"), NXH_ERR_TRUNCATED);
    CHECK_RC(one("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello"), NXH_ERR_TRUNCATED);
    CHECK_RC(one("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r"), NXH_ERR_TRUNCATED);
    CHECK_RC(one("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n"), NXH_ERR_TRUNCATED);
    CHECK_RC(one("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n"), NXH_ERR_TRUNCATED);
    CHECK_RC(one("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nX: 1\r\n"), NXH_ERR_TRUNCATED);
}

static void test_limits(void) {
    printf("limits\n");
    static char big[80000];

    /* header bytes: default 16 KiB */
    strcpy(big, "HTTP/1.1 200 OK\r\n");
    for (int i = 0; i < 60; i++) strcat(big, "X-Fill: 0123456789012345678901234567890123456789"
                                             "0123456789012345678901234567890123456789"
                                             "0123456789012345678901234567890123456789"
                                             "0123456789012345678901234567890123456789"
                                             "0123456789012345678901234567890123456789"
                                             "0123456789012345678901234567890123456789"
                                             "01234567890123456789012345678901234\r\n");
    strcat(big, "Content-Length: 0\r\n\r\n");
    CHECK_RC(one(big), NXH_ERR_HEADER_TOO_LARGE);
    /* the same within a larger limit; with 32 fields allowed it hits the count */
    {
        mock_reset();
        add_server("srv", 1, 80, big);
        nxh_options o;
        default_opts(&o);
        o.max_header_bytes = NXH_HEADER_BYTES_LIMIT;
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_OK);
        CHECK(g_resp.field_count == 61);
        o.max_headers = 32;
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_TOO_MANY_HEADERS);
    }
    /* one header line longer than the whole receive buffer */
    strcpy(big, "HTTP/1.1 200 OK\r\nX-Long: ");
    memset(big + strlen(big), 'a', 70000);
    big[25 + 70000] = 0;
    strcat(big, "\r\n\r\n");
    CHECK_RC(one(big), NXH_ERR_HEADER_TOO_LARGE);
    /* a status line without an end */
    memset(big, 'H', 70000);
    big[70000] = 0;
    CHECK_RC(one(big), NXH_ERR_HEADER_TOO_LARGE);

    /* field count: default 64 */
    strcpy(big, "HTTP/1.1 200 OK\r\n");
    for (int i = 0; i < 65; i++) strcat(big, "A: b\r\n");
    strcat(big, "\r\n");
    CHECK_RC(one(big), NXH_ERR_TOO_MANY_HEADERS);
    /* trailers count against the same limit */
    strcpy(big, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nx\r\n0\r\n");
    for (int i = 0; i < 64; i++) strcat(big, "T: b\r\n");
    strcat(big, "\r\n");
    CHECK_RC(one(big), NXH_ERR_TOO_MANY_HEADERS);

    /* body: Content-Length over the buffer is refused before reading */
    snprintf(big, sizeof(big), "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", sizeof(g_body) + 1);
    CHECK_RC(one(big), NXH_ERR_BODY_TOO_LARGE);
    CHECK(g_resp.body_len == 0);
    CHECK_RC(one("HTTP/1.1 200 OK\r\nContent-Length: 18446744073709551615\r\n\r\n"), NXH_ERR_BODY_TOO_LARGE);
    {
        /* max_body below the buffer; chunked and close-delimited */
        nxh_options o;
        default_opts(&o);
        o.max_body = 4;
        mock_reset();
        add_server("srv", 1, 80, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n2\r\nde\r\n0\r\n\r\n");
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_BODY_TOO_LARGE);
        CHECK(g_resp.body_len == 3);
        mock_reset();
        add_server("srv", 1, 80, "HTTP/1.1 200 OK\r\n\r\nabcde")->step = 1;
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_BODY_TOO_LARGE);
        CHECK(g_resp.body_len == 4);
        mock_reset();
        add_server("srv", 1, 80, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffff\r\n");
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_BODY_TOO_LARGE);
        /* no buffer at all: any body is too large */
        o.body_buf = 0;
        o.body_cap = 0;
        o.max_body = 0;
        mock_reset();
        add_server("srv", 1, 80, OK_HELLO);
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_BODY_TOO_LARGE);
        mock_reset();
        add_server("srv", 1, 80, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_OK);
    }

    /* bad option values */
    {
        nxh_options o;
        default_opts(&o);
        o.max_headers = NXH_HEADERS_LIMIT + 1;
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_ARG);
        default_opts(&o);
        o.max_header_bytes = NXH_HEADER_BYTES_LIMIT + 1;
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_ARG);
        default_opts(&o);
        o.max_redirects = NXH_REDIRECTS_LIMIT + 1;
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_ARG);
        default_opts(&o);
        o.body_buf = 0;
        CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_ARG);
    }
}

static int g_sink_calls;
static size_t g_sink_bytes;
static int g_sink_stop_at;

static int sink(void *ctx, const uint8_t *d, size_t n) {
    (void)ctx;
    (void)d;
    g_sink_calls++;
    g_sink_bytes += n;
    return g_sink_stop_at && g_sink_calls >= g_sink_stop_at;
}

static void test_sink(void) {
    printf("body callback\n");
    static char resp[200000];
    size_t n = (size_t)snprintf(resp, sizeof(resp), "HTTP/1.1 200 OK\r\nContent-Length: 150000\r\n\r\n");
    memset(resp + n, 'z', 150000);
    resp[n + 150000] = 0;
    nxh_options o;
    default_opts(&o);
    o.body_buf = 0;
    o.body_cap = 0;
    o.body_fn = sink;
    o.max_body = 200000;
    mock_reset();
    add_server("srv", 1, 80, resp);
    g_sink_calls = 0; g_sink_bytes = 0; g_sink_stop_at = 0;
    CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_OK);
    CHECK(g_sink_bytes == 150000 && g_resp.body_len == 150000 && g_sink_calls >= 5);
    g_sink_calls = 0; g_sink_bytes = 0; g_sink_stop_at = 2;
    CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_SINK);
    o.max_body = 0;
    CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_ARG);
}

static void test_malformed(void) {
    printf("malformed responses\n");
    static const char *const head_bad[] = {
        "HTTP/1.1 20 OK\r\n\r\n", "HTTP/1.1 2000 OK\r\n\r\n", "HTTP/1.1 600 X\r\n\r\n",
        "HTTP/1.1 099 X\r\n\r\n", "HTTP/1.1 200OK\r\n\r\n", "HTTP/1.1  200 OK\r\n\r\n",
        "HTTP/1.1 2x0 OK\r\n\r\n", "http/1.1 200 OK\r\n\r\n", "HTTP/1.x 200 OK\r\n\r\n",
        "ICY 200 OK\r\n\r\n", "HTTP/1.1\r\n\r\n", "<html>hello</html>\r\n\r\n",
        "HTTP/1.1 200 OK\n\n", "HTTP/1.1 200 OK\r\nA: b\n\r\n", "HTTP/1.1 200 OK\r\nA: b\rc\r\n\r\n",
        "HTTP/1.1 200 OK\r\nA: b\r\n folded\r\n\r\n", "HTTP/1.1 200 OK\r\n\tA: b\r\n\r\n",
        "HTTP/1.1 200 OK\r\nA : b\r\n\r\n", "HTTP/1.1 200 OK\r\nNoColon\r\n\r\n",
        "HTTP/1.1 200 OK\r\n: v\r\n\r\n", "HTTP/1.1 200 OK\r\nA\x01: v\r\n\r\n",
        "HTTP/1.1 200 OK\r\nA: v\x7f\r\n\r\n", "HTTP/1.1 200 OK\r\nA: v\x0b\r\n\r\n",
        "HTTP/1.1 200 \x01\r\n\r\n", "HTTP/1.1 200 OK\r\n(A): v\r\n\r\n", 0
    };
    for (int i = 0; head_bad[i]; i++) {
        int rc = one(head_bad[i]);
        if (rc != NXH_ERR_MALFORMED) printf("  head %d -> %d\n", i, rc);
        CHECK_RC(rc, NXH_ERR_MALFORMED);
    }
    /* NUL inside a value */
    mock_reset();
    static const char nul[] = "HTTP/1.1 200 OK\r\nA: x\0y\r\nContent-Length: 0\r\n\r\n";
    add_server("srv", 1, 80, nul)->resp_len = sizeof(nul) - 1;
    CHECK_RC(run("http://srv/"), NXH_ERR_MALFORMED);

    CHECK_RC(one("HTTP/1.2 200 OK\r\n\r\n"), NXH_ERR_UNSUPPORTED);
    CHECK_RC(one("HTTP/1.1 101 Switching Protocols\r\nUpgrade: h2c\r\n\r\n"), NXH_ERR_UNSUPPORTED);

    printf("framing\n");
    static const struct { const char *r; int rc; } fr[] = {
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n5\r\nhello\r\n0\r\n\r\n", NXH_ERR_BAD_LENGTH },
        { "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n", NXH_ERR_BAD_LENGTH },
        { "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello!", NXH_ERR_BAD_LENGTH },
        { "HTTP/1.1 200 OK\r\nContent-Length: 5, 5\r\n\r\nhello", NXH_ERR_BAD_LENGTH },
        { "HTTP/1.1 200 OK\r\nContent-Length: +5\r\n\r\nhello", NXH_ERR_BAD_LENGTH },
        { "HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n", NXH_ERR_BAD_LENGTH },
        { "HTTP/1.1 200 OK\r\nContent-Length: \r\n\r\n", NXH_ERR_BAD_LENGTH },
        { "HTTP/1.1 200 OK\r\nContent-Length: 0x10\r\n\r\n", NXH_ERR_BAD_LENGTH },
        { "HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999999\r\n\r\n", NXH_ERR_BAD_LENGTH },
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n", NXH_ERR_UNSUPPORTED },
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n", NXH_ERR_UNSUPPORTED },
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n", NXH_ERR_UNSUPPORTED },
        { "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked, identity\r\n\r\n", NXH_ERR_UNSUPPORTED },
        { "HTTP/1.0 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", NXH_ERR_BAD_LENGTH },
        { 0, 0 }
    };
    for (int i = 0; fr[i].r; i++) {
        int rc = one(fr[i].r);
        if (rc != fr[i].rc) printf("  framing %d -> %d\n", i, rc);
        CHECK_RC(rc, fr[i].rc);
    }

    printf("malformed chunked\n");
    static const char *const ch_bad[] = {
        "zz\r\n", "\r\nhello\r\n0\r\n\r\n", "5\r\nhelloXX0\r\n\r\n", "5\r\nhello\n0\r\n\r\n",
        "5;\x01\r\nhello\r\n0\r\n\r\n", "-5\r\nhello\r\n0\r\n\r\n", "0x5\r\nhello\r\n0\r\n\r\n",
        "5\nhello\r\n0\r\n\r\n", "5 z\r\nhello\r\n0\r\n\r\n", "5\r\nhello\r\r\n0\r\n\r\n",
        "10000000000000000\r\n", "fffffffffffffffff\r\n", "5\r\r\nhello\r\n0\r\n\r\n",
        "+5\r\nhello\r\n0\r\n\r\n", " 5\r\nhello\r\n0\r\n\r\n", 0
    };
    static char buf[4096];
    for (int i = 0; ch_bad[i]; i++) {
        snprintf(buf, sizeof(buf), "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n%s", ch_bad[i]);
        int rc = one(buf);
        if (rc != NXH_ERR_BAD_CHUNK) printf("  chunk %d -> %d\n", i, rc);
        CHECK_RC(rc, NXH_ERR_BAD_CHUNK);
    }
    /* a chunk line over NXH_CHUNK_LINE_MAX (long extension) */
    strcpy(buf, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1;e=");
    memset(buf + strlen(buf), 'x', 1100);
    buf[strlen("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1;e=") + 1100] = 0;
    strcat(buf, "\r\nx\r\n0\r\n\r\n");
    CHECK_RC(one(buf), NXH_ERR_BAD_CHUNK);
    /* malformed trailer */
    CHECK_RC(one("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nbad trailer\r\n\r\n"),
             NXH_ERR_MALFORMED);
}

/* ============ Redirects ============ */

static void test_redirects(void) {
    printf("redirects\n");
    nxh_options o;

    /* relative Location; the server answers 301 to every request, so
     * this ends at the default limit */
    mock_reset();
    add_server("a", 1, 80, "HTTP/1.1 301 Moved\r\nLocation: /next?x=1\r\nContent-Length: 3\r\n\r\nabc");
    CHECK_RC(run("http://a/start"), NXH_ERR_TOO_MANY_REDIRECTS);
    CHECK(g_nconn == (int)NXH_REDIRECTS_DEFAULT + 1);
    CHECK(strncmp(g_conn[1].sent, "GET /next?x=1 HTTP/1.1\r\n", 24) == 0);

    mock_reset();
    add_server("a", 1, 80, "HTTP/1.1 302 Found\r\nLocation: http://b:8080/landing#frag\r\n\r\n");
    add_server("b", 2, 8080, OK_HELLO);
    CHECK_RC(run("http://a/"), NXH_OK);
    CHECK(g_resp.status == 200 && body_is("hello") && g_resp.redirects == 1);
    CHECK(strcmp(g_resp.url, "http://b:8080/landing") == 0);
    CHECK(strncmp(g_conn[1].sent, "GET /landing HTTP/1.1\r\nHost: b:8080\r\n", 37) == 0);

    /* loop a -> b -> a ... stops at the limit */
    mock_reset();
    add_server("a", 1, 80, "HTTP/1.1 307 T\r\nLocation: http://b/\r\n\r\n");
    add_server("b", 2, 80, "HTTP/1.1 308 P\r\nLocation: http://a/\r\n\r\n");
    default_opts(&o);
    o.max_redirects = 3;
    CHECK_RC(run_opts(NXH_GET, "http://a/", &o), NXH_ERR_TOO_MANY_REDIRECTS);
    CHECK(g_nconn == 4 && g_resp.redirects == 3);

    /* self-redirect with an empty Location */
    mock_reset();
    add_server("a", 1, 80, "HTTP/1.1 301 M\r\nLocation: \r\n\r\n");
    CHECK_RC(run("http://a/"), NXH_ERR_TOO_MANY_REDIRECTS);

    /* no_redirects returns the 3xx with its body */
    mock_reset();
    add_server("a", 1, 80, "HTTP/1.1 302 Found\r\nLocation: /x\r\nContent-Length: 2\r\n\r\nhi");
    default_opts(&o);
    o.no_redirects = 1;
    CHECK_RC(run_opts(NXH_GET, "http://a/", &o), NXH_OK);
    CHECK(g_resp.status == 302 && body_is("hi") && g_nconn == 1);

    /* 3xx without Location is the final response */
    CHECK_RC(one("HTTP/1.1 301 M\r\nContent-Length: 1\r\n\r\nm"), NXH_OK);
    CHECK(g_resp.status == 301 && body_is("m"));
    /* 300 and 304 are never followed */
    CHECK_RC(one("HTTP/1.1 300 Multiple\r\nLocation: /x\r\nContent-Length: 0\r\n\r\n"), NXH_OK);
    CHECK(g_resp.status == 300 && g_nconn == 1);

    /* unusable Locations */
    static const char *const locs[] = {
        "ftp://x/", "javascript:alert(1)", "http://[::1]/", "http://u:p@x/", "http://b\xc3\xbc.de/",
        "/a b", "http://x:99999/", 0
    };
    for (int i = 0; locs[i]; i++) {
        static char r[256];
        snprintf(r, sizeof(r), "HTTP/1.1 302 F\r\nLocation: %s\r\n\r\n", locs[i]);
        mock_reset();
        add_server("a", 1, 80, r);
        CHECK_RC(run("http://a/"), NXH_ERR_BAD_REDIRECT);
        CHECK(g_nconn == 1);
    }

    /* method rewriting */
    static const struct { const char *st; const char *method; int body; } mr[] = {
        { "301", "GET", 0 }, { "302", "GET", 0 }, { "303", "GET", 0 }, { "307", "POST", 1 }, { "308", "POST", 1 },
    };
    for (int i = 0; i < 5; i++) {
        static char r[128];
        snprintf(r, sizeof(r), "HTTP/1.1 %s X\r\nLocation: http://b/done\r\n\r\n", mr[i].st);
        mock_reset();
        add_server("a", 1, 80, r);
        add_server("b", 2, 80, OK_HELLO);
        nxh_request rq = { NXH_POST, "http://a/form", 0, 0, (const uint8_t *)"k=v", 3 };
        default_opts(&o);
        CHECK_RC(nxh_request_run(&g_client, &rq, &o, &g_resp), NXH_OK);
        CHECK(g_nconn == 2 && g_resp.status == 200);
        CHECK(strncmp(g_conn[1].sent, mr[i].method, strlen(mr[i].method)) == 0);
        CHECK((strstr(g_conn[1].sent, "k=v") != 0) == mr[i].body);
        CHECK((strstr(g_conn[1].sent, "Content-Length: 3") != 0) == mr[i].body);
    }
    /* HEAD stays HEAD through 303 */
    mock_reset();
    add_server("a", 1, 80, "HTTP/1.1 303 S\r\nLocation: http://b/\r\n\r\n");
    add_server("b", 2, 80, "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n");
    default_opts(&o);
    CHECK_RC(run_opts(NXH_HEAD, "http://a/", &o), NXH_OK);
    CHECK(strncmp(g_conn[1].sent, "HEAD / ", 7) == 0);

    /* credentials stay on the original origin */
    mock_reset();
    add_server("a", 1, 80, "HTTP/1.1 302 F\r\nLocation: /same\r\n\r\n");
    add_server("b", 2, 80, OK_HELLO);
    {
        /* a: first answer /same (same origin), then send to b */
        static const char seq[] = "HTTP/1.1 302 F\r\nLocation: http://b/\r\n\r\n";
        nxh_header h[] = { { "Authorization", "Bearer secret" }, { "Cookie", "s=1" },
                           { "Proxy-Authorization", "x" }, { "X-Keep", "1" } };
        nxh_request rq = { NXH_GET, "http://a/", h, 4, 0, 0 };
        default_opts(&o);
        /* first hop: same origin redirect -> credentials kept */
        CHECK_RC(nxh_request_run(&g_client, &rq, &o, &g_resp), NXH_ERR_TOO_MANY_REDIRECTS);
        CHECK(strstr(g_conn[1].sent, "Authorization: Bearer secret") != 0);
        /* now a cross-origin redirect */
        mock_reset();
        add_server("a", 1, 80, seq);
        add_server("b", 2, 80, OK_HELLO);
        CHECK_RC(nxh_request_run(&g_client, &rq, &o, &g_resp), NXH_OK);
        CHECK(strstr(g_conn[0].sent, "Authorization: Bearer secret") != 0);
        CHECK(strstr(g_conn[1].sent, "Authorization") == 0);
        CHECK(strstr(g_conn[1].sent, "Cookie") == 0);
        CHECK(strstr(g_conn[1].sent, "X-Keep: 1") != 0);
        /* port is part of the origin */
        mock_reset();
        add_server("a", 1, 80, "HTTP/1.1 302 F\r\nLocation: http://a:81/\r\n\r\n");
        add_server("a2", 1, 81, OK_HELLO);
        CHECK_RC(nxh_request_run(&g_client, &rq, &o, &g_resp), NXH_OK);
        CHECK(strstr(g_conn[1].sent, "Authorization") == 0);
    }

    /* https -> http is refused before connecting (TLS faked here) */
    nxh__test_fake_tls = 1;
    mock_reset();
    add_server("s", 1, 443, "HTTP/1.1 301 M\r\nLocation: http://plain/\r\n\r\n");
    add_server("plain", 2, 80, OK_HELLO);
    CHECK_RC(run("https://s/"), NXH_ERR_REDIRECT_DOWNGRADE);
    CHECK(g_nconn == 1);
    {
        int seen = 0;
        for (int i = 0; i < g_nlog; i++) if (strstr(g_log[i], "refused redirect from https to http://plain/")) seen = 1;
        CHECK(seen);
    }
    /* also through a scheme-relative Location keeping https, and to https */
    mock_reset();
    add_server("s", 1, 443, "HTTP/1.1 301 M\r\nLocation: //t/x\r\n\r\n");
    add_server("t", 2, 443, OK_HELLO);
    CHECK_RC(run("https://s/"), NXH_OK);
    CHECK(strcmp(g_resp.url, "https://t/x") == 0);
    /* http -> https is fine */
    mock_reset();
    add_server("p", 1, 80, "HTTP/1.1 301 M\r\nLocation: https://p/\r\n\r\n");
    add_server("p2", 1, 443, OK_HELLO);
    CHECK_RC(run("http://p/"), NXH_OK);
    CHECK(g_resp.redirects == 1 && strcmp(g_resp.url, "https://p/") == 0);
    /* https -> https -> http: refused at the second hop */
    mock_reset();
    add_server("s", 1, 443, "HTTP/1.1 302 F\r\nLocation: https://t/\r\n\r\n");
    add_server("t", 2, 443, "HTTP/1.1 302 F\r\nLocation: http://t/\r\n\r\n");
    add_server("t2", 2, 80, OK_HELLO);
    CHECK_RC(run("https://s/"), NXH_ERR_REDIRECT_DOWNGRADE);
    CHECK(g_nconn == 2);
    nxh__test_fake_tls = 0;

    /* https without roots never connects */
    mock_reset();
    add_server("s", 1, 443, OK_HELLO);
    CHECK_RC(run("https://s/"), NXH_ERR_NO_ROOTS);
    CHECK(g_nconn == 0 && g_resolves == 0);
}

/* ============ Timeouts and connection errors ============ */

static void test_timeouts(void) {
    printf("timeouts and connection errors\n");
    nxh_options o;

    /* a silent server: one I/O timeout */
    mock_reset();
    add_server("srv", 1, 80, OK_HELLO)->silent = 1;
    default_opts(&o);
    o.io_timeout_ms = 2000;
    o.connect_timeout_ms = 2000;
    uint64_t t0 = g_clock;
    CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_TIMEOUT);
    CHECK(g_clock - t0 == 2000);
    CHECK(g_max_wait <= 2000);

    /* a server that drips one byte per second: the total deadline ends it */
    mock_reset();
    server *s = add_server("srv", 1, 80, "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n");
    s->step = 1;
    s->drip_ms = 1000;
    default_opts(&o);
    o.io_timeout_ms = 2000;
    o.total_timeout_ms = 5000;
    t0 = g_clock;
    CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_ERR_TIMEOUT);
    CHECK(g_clock - t0 <= 5000 && g_clock - t0 >= 4000);

    /* defaults and caps given to the platform */
    mock_reset();
    add_server("srv", 1, 80, OK_HELLO);
    default_opts(&o);
    o.io_timeout_ms = 999999;
    o.connect_timeout_ms = 999999;
    o.total_timeout_ms = 0xffffffffu;
    CHECK_RC(run_opts(NXH_GET, "http://srv/", &o), NXH_OK);
    CHECK(g_max_wait == NXH_TIMEOUT_LIMIT);
    mock_reset();
    add_server("srv", 1, 80, OK_HELLO);
    CHECK_RC(run("http://srv/"), NXH_OK);
    CHECK(g_max_wait == NXH_IO_TIMEOUT_DEFAULT);

    /* refused, unknown name, second address works */
    mock_reset();
    add_server("srv", 1, 80, OK_HELLO)->refuse = 1;
    CHECK_RC(run("http://srv/"), NXH_ERR_CONNECT);
    mock_reset();
    CHECK_RC(run("http://nowhere/"), NXH_ERR_RESOLVE);
    mock_reset();
    add_server("srv", 1, 80, OK_HELLO);
    g_extra_addr = 1;
    CHECK_RC(run("http://srv/"), NXH_OK);
    CHECK(body_is("hello"));
}

/* ============ Main ============ */

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    nxh_platform p = { 0, m_resolve, m_connect, m_send, m_recv, m_close, m_clock, m_unix, m_random };
    nxh_platform bad = p;
    bad.recv = 0;
    CHECK_RC(nxh_client_init(&g_client, &bad), NXH_ERR_ARG);
    CHECK_RC(nxh_client_init(&g_client, &p), NXH_OK);

    test_url();
    test_url_resolve();
    test_basic();
    test_post();
    test_truncated();
    test_limits();
    test_sink();
    test_malformed();
    test_redirects();
    test_timeouts();

    for (int e = 0; e >= NXH_ERR_RANDOM; e--) CHECK(strcmp(nxh_err_str(e), "unknown error") != 0);
    CHECK(strcmp(nxh_err_str(-99), "unknown error") == 0);

    printf("%d checks, %d failed\n", g_checks, g_failed);
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
