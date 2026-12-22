# nxhttp

The NeolyxOS HTTP/1.1 client library (stream S6 of the public beta plan).
It runs HTTP over plain TCP and HTTPS over `lib/nxtls` (TLS 1.3), on the
socket, DNS and randomness calls described in
`docs/network/sockets-and-tls.md`. It is meant for the `fetch` command, the
store client and the Zepra browser.

## Rules the code follows

- **Every byte from the server is hostile.** Each length (status line,
  header line, header block, field count, Content-Length, chunk size,
  body) is checked against a limit before it is used. Anything the
  framing rules do not allow is an error with its own code, never a guess.
- **Freestanding core.** `url.c` and `http.c` use no C library, allocate
  nothing and keep no global mutable state, like `lib/nxtls`. The caller
  provides the client's memory and a platform table (sockets, clock,
  randomness). `make test` checks that the core has no calls to
  `memset`, `memcpy` or other C library functions.
- **No I/O or logging of its own.** The platform does the I/O. A log
  callback gets one line per request, redirect and failure.
- **Trust comes from the caller.** HTTPS needs an `nxt_trust_store`, for
  example from `nxt_roots_load()`. Without one, an https URL fails with
  `NXH_ERR_NO_ROOTS` before anything connects. A request never picks roots
  itself; `nxh_neolyx_load_roots()` loads the Mozilla list NeolyxOS ships
  (`config/root-store/`).

## Use

```c
#include "nxhttp/http.h"
#include "nxhttp/neolyx.h"

static nxh_client client;          /* about 150 KiB: static or heap */
static nxh_response resp;          /* about 35 KiB */
static uint8_t body[65536];
static nxh_neolyx nx;

nxh_platform plat;
nxh_platform_neolyx(&plat, &nx);
nxh_client_init(&client, &plat);

static uint8_t roots_buf[NXH_ROOTS_FILE_MAX];   /* both must outlive store */
static nxt_x509_cert roots[NXH_ROOTS_MAX];
nxt_trust_store store;
if (nxh_neolyx_load_roots(&nx, roots_buf, sizeof roots_buf, roots, NXH_ROOTS_MAX,
                          &store, NULL) != NXH_OK)
    log("no root certificates: https will fail");

nxh_options opt = { 0 };
opt.roots = &store;                /* or your own nxt_trust_store */
opt.body_buf = body;
opt.body_cap = sizeof body;        /* or body_fn + max_body to stream */

nxh_request rq = { NXH_GET, "https://example.com/", NULL, 0, NULL, 0 };
int rc = nxh_request_run(&client, &rq, &opt, &resp);
if (rc != NXH_OK)
    log("fetch: %s (TLS: %s)", nxh_err_str(rc), nxt_tls_err_str(resp.tls_rc));
else
    use(resp.status, nxh_response_header(&resp, "content-type"), body, resp.body_len);
```

Link `lib/nxhttp/build/libnxhttp.a`, `lib/nxtls/build/libnxtls.a`,
`lib/nxcrypto/build/libnxcrypto.a` and `sdk/libc/build/libnxc.a`, in that
order. Another platform, such as a host build of Zepra, can fill
`nxh_platform` itself and leave out `neolyx.c`.

| Header | Provides |
| --- | --- |
| `nxhttp/http.h` | `nxh_request_run()`, the request, options, response and platform types, limits |
| `nxhttp/url.h` | `nxh_url_parse()`, `nxh_url_resolve()` (RFC 3986 5.2), `nxh_url_format()` |
| `nxhttp/neolyx.h` | `nxh_platform_neolyx()`: the NeolyxOS platform on nxlibc's `nxsys_*` calls; `nxh_neolyx_load_roots()`: the shipped root certificates |
| `nxhttp/err.h` | result codes and `nxh_err_str()` |

## What it does

**Requests**
- GET, POST and HEAD. A body is allowed with POST only.
- Caller headers are checked: the name must be token characters and the
  value must have no CR, LF, NUL or other control byte, so a header cannot
  be injected.
- The library writes Host, Content-Length and `Connection: close` itself.
  A caller header named Host, Content-Length, Transfer-Encoding,
  Connection, TE, Trailer, Upgrade, Keep-Alive, Proxy-Connection or
  Expect is refused.
- User-Agent (`nxhttp/1.0 (NeolyxOS)`) and `Accept: */*` are defaults the
  caller can override.

**Responses**
- Status line: `HTTP/1.0` or `HTTP/1.1` and a status of 100 to 599. Other
  1.x versions are `NXH_ERR_UNSUPPORTED`. Up to 8 interim 1xx responses
  are skipped. 101 is refused, because the client never asks to upgrade.
- Header fields follow RFC 9112 section 5. Line ends must be CRLF. A bare
  LF, a CR inside a line, obs-fold (a line starting with a space or tab),
  whitespace before the colon, an empty name, and control bytes in a
  value are each `NXH_ERR_MALFORMED`. Values are stored without
  surrounding whitespace, as NUL-terminated strings.
- The body is framed as RFC 9112 section 6.3 says:
  - HEAD, 204 and 304 have no body.
  - `Transfer-Encoding: chunked` is read as chunks. Chunk extensions are
    checked and dropped, trailer fields are checked and dropped, and the
    chunk size line is limited to 1024 bytes. A chunk size that overflows
    64 bits, or a chunk not followed by CRLF, is `NXH_ERR_BAD_CHUNK`.
  - `Content-Length` must be digits only. Repeated identical values are
    accepted; different values, a list ("5, 5"), a sign or an overflow are
    `NXH_ERR_BAD_LENGTH`. A length over the body limit is refused before
    any of the body is read.
  - Both Transfer-Encoding and Content-Length together (a request
    smuggling shape), or Transfer-Encoding in an HTTP/1.0 response, is
    `NXH_ERR_BAD_LENGTH`. Any coding other than exactly `chunked` is
    `NXH_ERR_UNSUPPORTED`.
  - Otherwise the body runs to the end of the connection. Over https the
    end must be the server's close_notify, or the result is
    `NXH_ERR_TRUNCATED`. Over plain http a cut connection cannot be told
    from the end of the body.
- A connection that ends early in the head, a Content-Length body or a
  chunk is `NXH_ERR_TRUNCATED`. `resp.body_len` says how much arrived.

**Redirects**
- Follows 301, 302, 303, 307 and 308 that have a Location header, up to 5
  times by default and at most 20. The limit also ends loops
  (`NXH_ERR_TOO_MANY_REDIRECTS`).
- The Location is resolved against the current URL (RFC 3986 5.2, with
  dot segments removed) and parsed with the same strict rules as the
  first URL. An unusable Location is `NXH_ERR_BAD_REDIRECT`.
- A redirect from https to http is refused with
  `NXH_ERR_REDIRECT_DOWNGRADE` before anything connects. Because of this,
  once a request reaches https it stays on https.
- 303, and 301 or 302 after a POST, continue as GET without a body, as
  browsers do. 307 and 308 keep the method and the body.
- Authorization, Cookie and Proxy-Authorization from the caller are sent
  only while the request stays on its original origin (scheme, host and
  port).
- `no_redirects` returns the 3xx response as it is. A 3xx without a
  Location is returned as the final response.

**Timeouts.** Each wait the platform does gets the smaller of its own
limit and what is left of the total deadline.

| Timeout | Default | Maximum |
| --- | --- | --- |
| Connect (DNS, then each address in turn) | 10 s | 120 s |
| I/O (one wait for data or for room to send) | 15 s | 120 s |
| Total, redirects included | 60 s | 1 hour |

On NeolyxOS, connect is non-blocking (`NX_SO_NONBLOCK_CONNECT`) and
finished with `sock.poll`. send and recv wait in `sock.poll`, and the
socket's own send and receive timeouts are 0, so no call blocks past its
budget. The TLS handshake runs through the same send and recv, so a
silent TLS server also ends in `NXH_ERR_TIMEOUT`.

**Limits**

| What | Default | Hard limit |
| --- | --- | --- |
| Status line, header fields and blank line, per response | 16 KiB | 32 KiB |
| Header fields (trailers count too) | 64 | 128 |
| Body | the caller's buffer, or `max_body` with a callback | caller's choice |
| Chunk size line | 1 KiB | 1 KiB |
| Interim 1xx responses | 8 | 8 |
| Request line and headers | 16 KiB | 16 KiB |
| Caller headers | 64, values up to 8 KiB | the same |
| URL | 2048 bytes | 2048 bytes |

## URLs

`nxh_url_parse()` accepts absolute `http://` and `https://` URLs only, and
refuses anything two parsers could read differently:

- **Host names.** Non-ASCII host names are `NXH_ERR_URL_IDN`. Punycode
  (RFC 3492) is left out: Unicode host names are refused, but hosts that
  are already encoded, such as `xn--bcher-kva.example`, work.
- **Credentials.** `user:password@` is `NXH_ERR_URL_USERINFO`. It is a
  known way to disguise a host, as in `http://bank.com@evil.example/`.
- **IPv6 literals** are `NXH_ERR_URL_IPV6`, because the stack is IPv4 only.
- **Numeric hosts** must be four decimal octets with no leading zeros.
  `010.0.0.1`, `0x7f.0.0.1`, `2130706433` and `1.2.3` are refused rather
  than read as octal, hex or a 32-bit number.
- **Labels** have 1 to 63 bytes of letters, digits and '-', with no '-'
  at either end. The whole host is at most 253 bytes. '_' and '%' are
  refused.
- **Path and query.** No space, control byte, backslash or non-ASCII
  byte, and every '%' must be followed by two hex digits. Callers
  percent-encode such bytes themselves.
- **Normalised:** the scheme and host are lower-cased, one trailing dot
  is removed, the fragment is dropped, and dot segments are removed.

## Left out

- **Protocols:** HTTP/2 and HTTP/3. The TLS ALPN offer is `http/1.1`
  only.
- **Connections:** keep-alive, connection reuse and pipelining. Each
  request, and each redirect, uses its own connection with
  `Connection: close`.
- **Features:** cookies, caching, proxies, authentication schemes,
  `Expect: 100-continue`, content codings (no Accept-Encoding is sent),
  IPv6, IDN/punycode, and TLS 1.2 (nxtls is TLS 1.3 only).
- **Non-blocking requests.** `nxh_request_run()` blocks the calling thread
  until the request ends or a timeout fires. A browser runs requests on
  worker threads, or keeps the timeouts short.

## Tests

| Test | What it runs | Result |
| --- | --- | --- |
| `tests/host/nxhttp_test.c` (`make test`, ASan and UBSan) | URL parsing and refusals, the RFC 3986 5.4.1 resolution examples, the exact request bytes, and refused request headers. Canned server answers, whole and one byte per read: Content-Length, chunked with extensions and trailers, close-delimited bodies, HEAD/204/304, 1xx. Truncated heads, bodies and chunks; oversized header blocks, lines, field counts, trailers and bodies; malformed status lines, fields and chunked bodies; framing conflicts. Redirects: method rewriting, limits and loops, unusable Locations, https to http, credentials across origins. Connect, I/O and total timeouts on a virtual clock, and every socket closed after every request. | 540 checks pass |
| `tlstest` in QEMU (step 5) | nxhttp on the NeolyxOS platform. Against the local test server: a GET, a chunked body, a redirect, a refused https to http redirect, a body cut without close_notify, and an empty trust store. Then https://example.com/, http://example.com/ and https://google.com/, which redirects to www.google.com. | see `docs/network/sockets-and-tls.md` |

17 bugs were injected on purpose to check the host test. Examples: no
downgrade check, Transfer-Encoding and Content-Length accepted together,
no header byte limit, no CRLF check after a chunk, credentials sent
across origins, no total deadline, and octal hosts accepted. The test
fails for 15 of them. The other two:
- The obs-fold check is a second guard: the field-name check already
  refuses those lines.
- Truncation over TLS needs a real TLS connection, so the QEMU `/cut`
  check covers it.

## Building

```sh
make -C lib/nxhttp          # build/libnxhttp.a (needs sdk/libc headers)
make -C lib/nxhttp test     # host test with ASan and UBSan
```

`scripts/run_host_tests.sh` runs `make test` as the `nxhttp_tests` suite.
