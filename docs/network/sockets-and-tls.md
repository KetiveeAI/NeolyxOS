# Sockets, DNS and TLS for applications (Zepra's target API)

This page is the contract a userspace program such as the Zepra browser
builds its HTTP and HTTPS client on. It covers the socket syscalls, the
readiness wait, name resolution, kernel randomness and the TLS 1.3 client
library, with the audit that led to them.

> **Status.** Syscalls 48, 49, 57 and 134 are the networking and
> randomness parts of the Beta ABI batch
> (`docs/desktop/proposals/net.md`, `docs/kernel/proposals/random.md`).
> The code is written and tested in QEMU, but **the owner has not signed
> the batch off yet** (`docs/kernel/syscall-registry.md`, rule 8). Until
> then a program must treat `-ENOSYS` from 48, 49, 57 and 134 as "not
> available", and the numbers may still change.

## Headers

| Header | Contents |
|---|---|
| `kernel/include/core/nx_sock.h` | `nx_sockaddr_in_t`, `NX_SO_*`, `nx_sock_pollfd_t`, `NX_POLL_*`, resolve limits |
| `kernel/include/core/nx_random.h` | `NX_ABI_FLAG_RANDOM`, `NX_RANDOM_MAX`, `NX_RANDOM_NONBLOCK` |
| `kernel/include/core/nx_net.h` | `NX_ABI_FLAG_NET`, `net.if_list` |
| `kernel/include/core/syscall.h` | numbers and errno values |
| `sdk/libc/include/nx/sys.h` | nxlibc wrappers `nxsys_*` with the same constants as `NXSYS_*` |
| `lib/nxtls/include/nxtls/tls.h`, `roots.h`, `x509.h` | TLS 1.3 client, root store loader, certificate errors |

Check `abi.query` (syscall 0) for `NX_ABI_FLAG_NET` (0x0020) and
`NX_ABI_FLAG_RANDOM` (0x0200) before using these calls.

## Socket calls

All calls return a negative errno on failure. Socket numbers are global
integers, owned by the process that created them; another process gets
`-EBADF`. A process's sockets are released when it exits.

| No. | Call (nxlibc) | Notes |
|---|---|---|
| 40 | `nxsys_socket(NXSYS_SOCK_STREAM or _DGRAM, 0)` | `-EMFILE` above 32 per process, `-ENFILE` above 64 in total |
| 41 | `nxsys_bind(fd, &addr)` | port 0 picks a random free port; `-EADDRINUSE` |
| 44 | `nxsys_connect(fd, &addr)` | see below |
| 45 | `nxsys_send(fd, buf, len)` | bytes queued (can be fewer than `len`) |
| 46 | `nxsys_recv(fd, buf, len)` | bytes copied, 0 at end of stream |
| 47 | `nxsys_closesock(fd)` | returns at once; FIN handshake finishes in the background |
| 48 | `nxsys_sock_setopt(fd, name, value)` | timeouts, non-blocking connect |
| 49 | `nxsys_sock_poll(fds, count, timeout_ms)` | readiness wait, up to 16 sockets |
| 134 | `nxsys_net_resolve(name, len, out, cap, timeout_ms)` | host name to IPv4 addresses |
| 57 | `nxsys_random_get(buf, len, flags)` | CSPRNG bytes for TLS |

`listen` and `accept` return `-ENOSYS`: there is no server-side TCP.

### Options (`sock.setopt`, 48)

| Name | Default | Range | Effect |
|---|---|---|---|
| `NX_SO_CONNECT_TIMEOUT_MS` (1) | 16000 | 1..120000 | how long a TCP handshake may take |
| `NX_SO_SEND_TIMEOUT_MS` (2) | 5000 | 0..120000 | how long `send` waits for room; 0 never waits |
| `NX_SO_RECV_TIMEOUT_MS` (3) | 0 | 0..120000 | how long `recv` waits for the first byte; 0 never waits |
| `NX_SO_NONBLOCK_CONNECT` (4) | 0 | 0, 1 | `connect` returns `-EINPROGRESS` at once |

`NX_SO_NONBLOCK_CONNECT` is an addition to the batch proposal (it lists
non-blocking connect as out of scope). It is in the same sign-off.
Without it, a single-threaded browser cannot open several connections at
once: each `connect` would block for a full round trip, or up to the
connect timeout for a host that does not answer.

### Behaviour and errors

| Call | Result |
|---|---|
| `connect` (blocking) | `0`; `-ECONNREFUSED` (RST to the SYN); `-ETIMEDOUT`; `-ENETUNREACH` (no address yet or no route); `-EHOSTUNREACH` (next hop did not answer ARP, about 0.9 s); `-EISCONN`; `-EINVAL`; `-EBADF` |
| `connect` (non-blocking) | `-EINPROGRESS` after the SYN is sent. Wait with `sock.poll` for `NX_POLL_OUT` (connected) or `NX_POLL_ERR` (failed), then call `connect` again with the same address: `0`, `-EALREADY` (still going), or the failure code. Later calls give `-EISCONN`. The first ARP lookup for the gateway can still block up to 0.9 s once per boot. |
| `send` | bytes queued; `-EAGAIN` when the buffer stayed full for the send timeout; `-ENOTCONN` before `connect`; `-EAGAIN` while a non-blocking connect is in progress; `-EPIPE` after `closesock` or in a closing state; `-ECONNRESET` / `-ETIMEDOUT` after the connection failed |
| `recv` | bytes; `0` only after every byte before the peer's FIN; `-EAGAIN` (nothing within the receive timeout); `-ENOTCONN`; after a reset, the bytes that arrived first and then `-ECONNRESET` (or `-ETIMEDOUT` when retransmissions ran out, `-ECONNREFUSED` after a refused connect) |
| UDP `recv` | one datagram per call, the rest of a too-long datagram is discarded |

### Readiness (`sock.poll`, 49)

```c
nxsys_sock_pollfd_t fds[n] = { { fd, NXSYS_POLL_IN | NXSYS_POLL_OUT, 0 }, ... };
long ready = nxsys_sock_poll(fds, n, timeout_ms);   /* n 1..16, timeout 0..120000 */
```

- Returns the number of entries with any `revents` bit, 0 on timeout. A
  timeout of 0 checks once.
- `NX_POLL_IN`: data to read, end of stream, or an error `recv` will report.
- `NX_POLL_OUT`: connected and the send buffer has room.
- `NX_POLL_ERR` (always reported): refused, reset, timed out, or a bad /
  foreign fd in that entry. One bad fd does not fail the call.
- `NX_POLL_HUP` (always reported): the peer closed its side.
- It covers sockets only (`obj.wait` covers IPC handles).
- `-EINVAL` for a bad count or timeout, `-EFAULT` for a bad array.

### Name resolution (`net.resolve`, 134)

```c
uint8_t addrs[8][4];
long n = nxsys_net_resolve("example.com", 11, addrs, 8, 5000);
```

- IPv4 only (A records); there is no IPv6 in the stack, so no AAAA.
- Returns up to `cap` (1..8) addresses in answer order, at least 1.
- A dotted-quad literal returns itself and `localhost` returns 127.0.0.1,
  without a query.
- Names: 1..253 bytes (a trailing dot is allowed), labels of 1..63 bytes
  of `A-Z a-z 0-9 -`, not starting or ending with `-`. Anything else is
  `-EINVAL`, as are `cap` outside 1..8 and `timeout_ms` outside 1..30000.
- Errors: `-ENETUNREACH` (no configured interface), `-ENOENT` (no such
  name or no A record), `-ETIMEDOUT` (no server answered), `-EIO` (every
  server failed), `-EFAULT`.
- The kernel caches up to 32 answers for their TTL (at most 1 hour).
  Failures are not cached. Queries use a random id and a random source
  port, and a reply must come from the server and repeat the question.
- The call blocks the caller up to `timeout_ms`. A browser that must not
  stall should resolve before it starts connecting, or keep the timeout
  short and rely on the cache.

A `getaddrinfo`-like helper is a few lines on top: resolve, then fill one
`nx_sockaddr_in_t` per address with the port in network byte order.

### Limits

| | Value |
|---|---|
| Sockets | 32 per process, 64 in total |
| TCP receive buffer and window | 32 KB (no window scaling) |
| TCP send buffer | 16 KB |
| Data in flight | 8 segments |
| Out-of-order segments kept | 4 separate ranges |
| Retransmission timeout | measured (RFC 6298), 300 ms to 30 s |

## A non-blocking HTTP client loop

This is what `tests/userland/nettest` does for 12 concurrent requests:

```c
for each request i:
    fd[i] = nxsys_socket(NXSYS_SOCK_STREAM, 0);
    nxsys_sock_setopt(fd[i], NXSYS_SO_NONBLOCK_CONNECT, 1);
    nxsys_sock_setopt(fd[i], NXSYS_SO_CONNECT_TIMEOUT_MS, 10000);
    rc = nxsys_connect(fd[i], &addr);          /* -EINPROGRESS */
loop:
    poll entries: NXSYS_POLL_OUT while connecting, NXSYS_POLL_IN while reading
    nxsys_sock_poll(entries, n, 1000);
    connecting and ready:  rc = nxsys_connect(fd, &addr);  0 -> send request
    reading and ready:     recv until -EAGAIN; 0 -> response complete
```

`recv` with the default timeout of 0 never blocks, so draining a socket
after `NX_POLL_IN` is safe.

## Randomness (`random.get`, 57)

`nxsys_random_get(buf, len, 0)` fills `len` (1..4096) bytes from the
kernel CSPRNG and returns `len`; there are no short reads. The generator
is seeded at boot before the first user process (RDSEED, RDRAND and CPU
timing jitter; see `kernel/src/security/random.c`). `NX_RANDOM_NONBLOCK`
returns `-EAGAIN` instead of waiting if it were ever unseeded.

## TLS: `lib/nxtls`

`lib/nxtls` is the NeolyxOS TLS 1.3 client, written from scratch on
`lib/nxcrypto` and tested against RFC 8448, x509-limbo, PKITS and
Wycheproof (see `lib/nxtls/README.md`). Link
`lib/nxtls/build/libnxtls.a` and `lib/nxcrypto/build/libnxcrypto.a`.

What it gives a browser: TLS 1.3 only, X25519, ChaCha20-Poly1305 and
AES-GCM, ECDSA / Ed25519 / RSA-PSS server signatures, web-PKI chain
validation with host name checks (wildcards, IP addresses), SNI, ALPN,
HelloRetryRequest, KeyUpdate, record_size_limit, close_notify handling
that tells a complete response from a cut one.

### Root store

```c
#include "nxtls/roots.h"
static nxt_x509_cert roots[256];
/* file contents in a buffer that stays alive; PEM is decoded in place */
int n = nxt_roots_load(buf, len, roots, 256, &report);
nxt_trust_store store = { roots, n > 0 ? n : 0 };
```

It reads the Mozilla/CCADB PEM bundle or concatenated DER.

The image ships the Mozilla/CCADB list (owner decision D5, 2026-12-22) at
`/System/Library/Keys/roots/mozilla-roots.pem`. The source is
`config/root-store/`; its README covers updates and known limits. Of its
112 roots 108 load; nxtls refuses the algorithms of the other 4. With
nxhttp, one call reads and parses the file:

```c
#include "nxhttp/neolyx.h"
static uint8_t buf[NXH_ROOTS_FILE_MAX];
static nxt_x509_cert roots[NXH_ROOTS_MAX];
nxt_trust_store store;
int rc = nxh_neolyx_load_roots(&nx, buf, sizeof buf, roots, NXH_ROOTS_MAX, &store, NULL);
```

On an error the store is empty, so no server is trusted.

### One connection

```c
static nxt_tls_conn conn;                 /* 96 KiB, keep it off the stack */

static long io_send(void *c, const uint8_t *d, size_t n) { return nxsys_send(*(int *)c, d, n); }
static long io_recv(void *c, uint8_t *b, size_t n)       { return nxsys_recv(*(int *)c, b, n); }
static int  rnd(void *c, uint8_t *o, size_t n) {          /* n can exceed 4096 */
    (void)c;
    while (n) { size_t k = n > 4096 ? 4096 : n;
                if (nxsys_random_get(o, k, 0) != (long)k) return -1; o += k; n -= k; }
    return 0;
}

nxsys_sock_setopt(fd, NXSYS_SO_RECV_TIMEOUT_MS, 10000);   /* nxtls blocks in recv */
nxt_tls_config cfg = { host, &store, (int64_t)nxsys_rtc_unix(), { &fd, io_send, io_recv },
                       rnd, NULL, "http/1.1" };
int rc = nxt_tls_connect(&conn, &cfg);
/* rc != NXT_TLS_OK: nxt_tls_err_str(rc), nxt_tls_get_info(&conn)->cert_error ... */
nxt_tls_write(&conn, req, req_len);
while ((n = nxt_tls_read(&conn, buf, sizeof buf)) > 0) { ... }
/* 0: close_notify. NXT_TLS_ERR_CLOSED: TCP closed without close_notify */
nxt_tls_close(&conn);
nxsys_closesock(fd);
```

The handshake and reads are blocking: give the socket a receive timeout
so a silent server ends in `NXT_TLS_ERR_IO` instead of a hang. A
browser can connect non-blocking, wait for `NX_POLL_OUT`, then run the
handshake; while one handshake runs, other sockets wait. The connection
needs the current time (`rtc.unix`, 132) for certificate validity.

## HTTP: `lib/nxhttp`

`lib/nxhttp` is the HTTP/1.1 client on top of everything above
(`lib/nxhttp/README.md`). One call does the whole request:
`nxh_request_run()` resolves the host, connects, runs the TLS handshake
for https, sends the request, reads the response, follows redirects and
closes the connection.

Its NeolyxOS platform (`nxhttp/neolyx.h`) uses the calls above this way:

- `net.resolve` finds the addresses.
- `connect` is non-blocking (`NX_SO_NONBLOCK_CONNECT`) and finished with
  `sock.poll`.
- send and recv wait in `sock.poll`. The socket's own send and receive
  timeouts are 0, so no call blocks past the request's connect, I/O or
  total time limit. That includes the TLS handshake.

The library checks every server byte against a limit:

- header bytes and header count
- Content-Length and chunk sizes
- the body limit

It refuses redirects from https to http, and sends Authorization and
Cookie only to the original origin.

The caller passes the trust store, as with nxtls ("Root store" above).

```c
static nxh_client client;   /* about 150 KiB, holds the nxt_tls_conn */
nxh_platform plat;
nxh_neolyx nx;
nxh_platform_neolyx(&plat, &nx);
nxh_client_init(&client, &plat);
nxh_options opt = { .roots = &store, .body_buf = buf, .body_cap = sizeof buf };
nxh_request rq = { NXH_GET, "https://example.com/", NULL, 0, NULL, 0 };
int rc = nxh_request_run(&client, &rq, &opt, &resp);   /* nxh_err_str(rc) */
```

**Left out:**
- HTTP/2, cookies, caching, proxies and keep-alive.
- IDN/punycode: Unicode host names are refused.
- Non-blocking requests: the call blocks its thread until the request
  ends or a timeout fires.

## Mapping for Zepra's `zepra::os` net layer

Zepra's `source/platform/include/zepra/os/net.h` (branch
`claude/neolyxos-port` of the Zepra repository) maps onto these calls as
follows. Check `nxsys_abi_has(NXSYS_ABI_FLAG_NET)` and keep today's
fallbacks for `-ENOSYS` until the batch is signed off.

| `zepra::os` | NeolyxOS |
|---|---|
| `tcpConnect(addr, port, timeoutMs, err)` | `nxsys_socket`; `nxsys_sock_setopt(fd, NXSYS_SO_CONNECT_TIMEOUT_MS, timeoutMs)` (when > 0); `nxsys_connect`. Error text from the code: `-ECONNREFUSED`, `-ETIMEDOUT`, `-ENETUNREACH`, `-EHOSTUNREACH`. For many connections at once, set `NXSYS_SO_NONBLOCK_CONNECT` and finish with `nxsys_sock_poll` + a second `nxsys_connect`. |
| `send` | `nxsys_send` (may queue fewer bytes than asked; `-EAGAIN` after the send timeout) |
| `recv` (-2 = nothing yet) | `nxsys_recv` with the default receive timeout 0: `-EAGAIN` maps to -2, 0 is end of stream, `-ECONNRESET` is a cut connection |
| `close` | `nxsys_closesock` |
| `waitReadable(s, timeoutMs)` | `nxsys_sock_poll(&(nxsys_sock_pollfd_t){ s, NXSYS_POLL_IN, 0 }, 1, timeoutMs)`: 1 with `POLL_IN`/`HUP`/`ERR`, 0 on timeout. No more 1 ms sleep loop. |
| `resolve(host, out, timeoutMs)` | `nxsys_net_resolve(host, len, out, 8, timeoutMs)` (literals and `localhost` included, cached by the kernel). Keep the UDP client in `dns_message.h` only for `-ENOSYS`. |
| `dnsServers()` | `nxsys_net_if_list` (unchanged) |
| `randomBytes(out, n)` | `nxsys_random_get` in chunks of at most 4096, when `NXSYS_ABI_FLAG_RANDOM` is set |
| `unixSeconds()` | `nxsys_rtc_unix` (nxtls needs it for certificate dates) |

**Waiting on window input and sockets together.** Socket numbers are not
handles yet, so `obj.wait` cannot cover them; that is phase 4 of
`docs/network/ARCHITECTURE.md` (sockets as handles). Until then, an event
loop can call `nxsys_sock_poll` with a timeout of one frame (for example
16 ms) and check window events between calls.

**C++.** The nxtls and nxcrypto headers have `extern "C"` guards, and
`tests/host/crypto_cxx_link_test.cpp` compiles them as C++20 and links
the C libraries. Link `lib/nxtls/build/libnxtls.a` and
`lib/nxcrypto/build/libnxcrypto.a` (built freestanding with
`-mgeneral-regs-only`, so they are safe in any NeolyxOS process).

**HTTP.** Zepra can use `lib/nxhttp` (above) for plain fetches, or keep
its own HTTP layer and use only the socket and TLS calls.

**Limits Zepra should plan for:** TLS 1.3 with X25519 only (a server
that insists on TLS 1.2, or on a P-256-only key exchange, fails with
`NXT_TLS_ERR_PROTOCOL_VERSION` or `NXT_TLS_ERR_HANDSHAKE_FAILURE`), IPv4
only, and a blocking handshake.

## Verified in QEMU

`scripts/qemu_run.sh --run nettest:240 --run tlstest:240`, e1000 on QEMU
user networking, KVM, 2026-11-30:

- nettest: all 38 checks pass, including 12/12 concurrent GETs to a host
  server and 6/6 concurrent GETs to example.com, a 500 ms recv timeout
  measured at 501 ms, `-ECONNREFUSED` and `-EHOSTUNREACH` (903 ms).
- tlstest: local TLS 1.3 server accepted, refused for the wrong host and
  without its root; HTTPS GETs to example.com, www.google.com,
  www.cloudflare.com and letsencrypt.org (ALPN http/1.1, handshakes of
  14 to 93 ms, up to 264 KB read).

`scripts/qemu_run.sh --run tlstest:300`, KVM, 2026-12-07, with the
nxhttp step: every earlier check passes, plus nxhttp on the NeolyxOS
platform.

Against the local server, all as expected:
- a GET and a chunked body
- one redirect followed
- a redirect to http refused
- a body cut without close_notify reported as truncated
- an empty trust store refused as unknown issuer

Real sites:
- https://example.com/ and http://example.com/: status 200
- https://google.com/: a 301 to www.google.com, followed, then 200
  (91 KB in 660 ms)

Host side for the local checks (they report SKIP without it):

```bash
python3 -m http.server 8080 --bind 127.0.0.1
python3 tests/userland/tlstest/tls_server.py tests/userland/tlstest/build/pki
```

Shipped root store, 2026-12-22 (`--run tlstest:300`): 108 roots read from
the image in 63 ms, 4 skipped; example.com, www.google.com,
www.cloudflare.com and letsencrypt.org accepted with those roots only;
the test server's own root refused by them. `RESULT: PASS`.

## Audit of the stack (2026-11-30)

What the stack had before this change, and what is still missing.

| Area | Before | Now |
|---|---|---|
| e1000 | Polled, RX/TX rings, link detection | Unchanged; every received frame also feeds the CSPRNG's event ring (uncredited) |
| ARP, IPv4, ICMP | Working (32-entry cache, DF on every packet, no fragments) | ARP failure on connect is `-EHOSTUNREACH`, no route is `-ENETUNREACH` |
| UDP | Working, checksums, connected sockets | Unchanged |
| TCP retransmission | Go-back-N on a fixed 1 s RTO, doubling | Plus fast retransmit after 3 duplicate ACKs and a measured RTO (300 ms to 30 s) |
| TCP out-of-order | Dropped; only retransmission filled gaps | Kept in the receive buffer (up to 4 ranges) and delivered when the gap fills |
| TCP windowing | Both windows respected, 32 KB receive window, fixed 8-segment cap in flight | Unchanged (no window scaling, no congestion control beyond the cap) |
| Teardown | Orderly FIN in the background, TIME_WAIT 2 s, RST handling | Unchanged; errors after a reset now say reset, refused or timed out |
| Concurrent connections | 16 per process, 64 total | 32 per process, 64 total (kernel heap is 16 MB, ~48 KB per socket) |
| Non-blocking I/O | `recv` never blocked; `connect` always blocked | Per-socket timeouts, non-blocking connect, `sock.poll` |
| Timeouts | Fixed constants | Per socket (`sock.setopt`) |
| DNS | Kernel-only `dns_resolve`, one A record, no cache | `net.resolve`: up to 8 A records, TTL cache, spoofing checks, distinct errors |
| Ephemeral ports | Random start, then sequential | Every port random |
| Randomness | `net_random32`: TSC and xorshift | Kernel CSPRNG (`random.get`), also used for TCP ISNs, DNS ids and ports |
| Firewall | `kernel/src/security/firewall.c` exists; the TCP/IP input path does not call it | Unchanged (not wired in; see below) |

Still missing, in order of importance for a browser:

1. **TLS 1.2.** nxtls is TLS 1.3 only by design. Most large sites speak
   1.3, but some servers and many intranet devices still offer only 1.2;
   those fail with `NXT_TLS_ERR_PROTOCOL_VERSION`.
2. **Root store updates.** The shipped roots change only with a new
   image, and there are no revocation checks (`config/root-store/README.md`).
3. **Non-blocking TLS handshakes.** `nxt_tls_connect` blocks until done.
4. **IPv6 and AAAA records.**
5. **Window scaling and congestion control.** Downloads are limited to
   32 KB per round trip per connection.
6. **IP fragment reassembly**, server-side TCP (`listen`/`accept`),
   `sendto`/`recvfrom` syscalls.
7. **Per-process socket numbers** (they are one global namespace today)
   and integration with the fd table and `obj.wait`.
8. **Firewall on the input path.** The firewall module is not called by
   `ip_input`; wiring it in is a separate, security-reviewed change.
9. Four Mozilla roots with SHA-1 or ECDSA-SHA512 self-signatures do not
   load; a trust anchor's own signature is never checked, so nxtls could
   accept them as anchors (a policy question for the nxtls owners).
