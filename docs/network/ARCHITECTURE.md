# NeolyxOS network stack: architecture and roadmap

Status: **design proposal for the owner's review.** Nothing in this page
changes the ABI by itself. Every new syscall named here needs its own
`[ABI]` proposal and the owner's sign-off before code that uses it merges
(`docs/kernel/syscall-registry.md`, rule 8). Phase 1 is
[KetiveeAI/NeolyxOS#79](https://github.com/KetiveeAI/NeolyxOS/pull/79).

Owner: networking stream (N). Written 2026-11-30.

## 1. Goal

One network stack for the whole system: system services, the desktop,
the package store, the browser and third-party apps all use it. It should
do what macOS, Linux and Windows networking do for a desktop or
workstation, with NeolyxOS's own design and its rules (C in the kernel,
no GUI in the kernel, explicit errors, audit logging, fail closed).

What that means in practice:

- **Modular.** Drivers, protocols, the firewall and services plug in
  through fixed interfaces. Adding a NIC driver or a protocol does not
  touch the TCP code, and the reverse.
- **Dual stack.** IPv4 and IPv6 side by side, with IPv6 as a first-class
  path, not an add-on.
- **A complete socket API.** Client and server TCP, UDP, non-blocking I/O
  and a readiness wait that also covers IPC handles.
- **System services.** DHCP, IPv6 autoconfiguration, a caching resolver,
  routing tables, interface configuration and per-app network permissions.
- **A full firewall.** Stateful filtering with connection tracking,
  inbound and outbound rules, per-app rules and logging.
- **Interop.** RFC behaviour that works with real networks and servers:
  window scaling, SACK, timestamps, CUBIC, keepalive, path MTU discovery.
- **TLS stays in userspace** as a library (`lib/nxtls`) on top of sockets.

## 2. What the three big systems do, and what we take from it

This is a summary of public architecture, to choose a direction. It is
not a design to copy.

| Topic | BSD / macOS | Linux | Windows | NeolyxOS choice |
|---|---|---|---|---|
| Packet buffers | mbuf chains | `sk_buff` with headroom, shared data | NET_BUFFER lists (NDIS) | One `nx_pkt` type: fixed-size pool buffers with headroom, refcounted, no chains in phase 2 |
| Driver interface | `ifnet` | `net_device` + NAPI polling | NDIS miniport | `nxnic_ops`: small, polled, with declared offload features |
| Readiness | kqueue | epoll | IOCP (completion, not readiness) | Sockets become **handles** and use the existing `obj.wait` (`nx_ipc.h`), so one wait covers sockets, channels and ports |
| Firewall | pf / socket filters, NECP for per-app policy | netfilter / nftables with conntrack | Windows Filtering Platform with app-aware layers | One hook API (`nxfw`) at five points, conntrack in the core, rules keyed by **signed app identity**, not by path or PID |
| Configuration | `configd`, routing sockets | netlink, NetworkManager | NetIO / services | A userspace `netcfgd` over audited, privileged syscalls; the kernel holds state, policy lives in userspace |
| DNS | `mDNSResponder` system service | libc stub, often `systemd-resolved` | DNS Client service | Kernel stub resolver today (phase 1); a userspace resolver service with the cache later, reached over an IPC port |

What we deliberately do not take:

- Per-process network namespaces (Linux) and the BSD routing-socket
  protocol: too large for what a desktop needs now.
- Completion-port I/O (Windows): readiness plus non-blocking calls fits
  the existing `obj.wait` model.
- Policy identified by executable path: NeolyxOS will have signed
  packages (stream S7), so app identity comes from the signature.

## 3. Layers

```
 userspace  ┌─────────────────────────────────────────────────────────────┐
            │ apps: Zepra, Store, Settings, nxsh tools                     │
            │ libraries: libnxsock (BSD-shaped API, getaddrinfo, Happy     │
            │   Eyeballs), nxtls (TLS), nxhttp                             │
            │ services: netcfgd (interfaces, DHCP/SLAAC policy, Wi-Fi),    │
            │   nx.resolver (DNS cache), nx.fwd (firewall policy, logs)    │
 ───────────┼──────────── syscalls: sockets, net.*, fw.*, obj.wait ────────┤
 kernel     │ L5 socket layer: socket objects, handles, buffers, options,  │
            │    readiness signals, permission checks                      │
            │ L4 transport: TCP, UDP, ICMP/ICMPv6 echo  (registry by proto)│
            │ L3 network: IPv4, IPv6, FIB (routes), fragments, PMTU        │
            │    ── nxfw hooks: ingress, local-in, forward, local-out,     │
            │       egress; conntrack                                      │
            │ L2 link: Ethernet, ARP, NDP, loopback (VLAN, bridge later)   │
            │ L1 NIC interface: nxnic_ops, nx_pkt pool                     │
            │ L0 drivers: e1000, virtio-net, (realtek, Wi-Fi later)        │
            └─────────────────────────────────────────────────────────────┘
```

Rules between layers:

- A layer calls only the layer below it through its interface, and the
  layer above through a registered callback. TCP never touches a driver,
  and a driver never parses IP.
- Every packet crosses the firewall hooks. There is no path around them,
  including loopback.
- Every input parser treats the packet as hostile: lengths are checked
  before every read, and drops are counted and logged with a rate limit.
- The kernel holds state and enforces policy. Userspace services decide
  policy and push it down through privileged, audited syscalls.

## 4. Module interfaces (kernel-internal, not ABI)

These are internal C interfaces. They can change between releases
without an ABI batch, but each change updates this page.

### 4.1 Packet buffer: `nx_pkt` (`kernel/include/net/pkt.h`, phase 2)

```c
typedef struct nx_pkt {
    uint8_t  *head;          /* start of the buffer */
    uint8_t  *data;          /* current start of the packet (headroom before it) */
    uint32_t  len;           /* bytes from data */
    uint32_t  cap;           /* buffer size */
    struct nx_if *ifp;       /* receiving or sending interface */
    uint16_t  l3_off, l4_off;
    uint16_t  flags;         /* NX_PKT_CSUM_OK, NX_PKT_BCAST, ... */
    uint8_t   family;        /* NX_AF_INET or NX_AF_INET6 */
    uint32_t  ct_id;         /* conntrack entry, 0 = none */
    uint32_t  refs;
} nx_pkt;

nx_pkt *nx_pkt_alloc(uint32_t len, uint32_t headroom);   /* NULL when the pool is empty */
void    nx_pkt_free(nx_pkt *p);
uint8_t *nx_pkt_push(nx_pkt *p, uint32_t n);              /* NULL if headroom is short */
uint8_t *nx_pkt_pull(nx_pkt *p, uint32_t n);              /* NULL if the packet is short */
```

Today every layer copies into stack buffers (`ip_send` builds a full
frame on the stack). The pool removes those copies and bounds memory:
a fixed number of buffers, per-socket and per-interface quotas, and a
drop instead of an allocation failure on the input path.

### 4.2 NIC interface: `nxnic_ops` (phase 2)

```c
typedef struct {
    int  (*open)(struct nx_if *ifp);
    void (*close)(struct nx_if *ifp);
    int  (*xmit)(struct nx_if *ifp, nx_pkt *p);        /* takes ownership */
    int  (*poll_rx)(struct nx_if *ifp, int budget);    /* calls nx_if_input() per frame */
    int  (*link)(struct nx_if *ifp, uint32_t *mbps);   /* 1 up, 0 down */
    int  (*set_filter)(struct nx_if *ifp, const uint8_t (*mcast)[6], int n);
    uint32_t features;   /* NXNIC_F_CSUM_RX, _CSUM_TX, _TSO, _VLAN ... */
    uint32_t mtu;
} nxnic_ops;

int nx_if_register(const char *prefix, const nxnic_ops *ops, void *drv, const uint8_t mac[6]);
void nx_if_input(struct nx_if *ifp, nx_pkt *p);        /* driver to stack */
```

This replaces the `send`/`receive` pointers in `net_interface_t`
(`kernel/include/net/network.h`). e1000 moves first, then a virtio-net
driver. Interrupts stay masked and drivers stay polled until the
interrupt work in the kernel is ready; the interface allows both.

### 4.3 Link layer

`eth_input(ifp, pkt)` and `eth_output(ifp, pkt, dst_l3, family)`.
Neighbour resolution has one cache for ARP (IPv4) and NDP (IPv6), with
states (incomplete, reachable, stale, probe), a queue of a few packets
per pending entry instead of the drop on a miss today, and learning only
from solicited answers and on-link senders.

### 4.4 Network layer and routing

```c
int  nx_ip_output(nx_pkt *p, const nx_addr *src, const nx_addr *dst, uint8_t proto,
                  const nx_route_hint *hint);
void nx_ip_input(struct nx_if *ifp, nx_pkt *p);        /* v4 and v6 */
int  nx_route_lookup(const nx_addr *dst, nx_route *out); /* longest prefix match */
```

- `nx_addr` holds IPv4 or IPv6 with a family tag. IPv4 is not mapped
  into IPv6 inside the kernel.
- The FIB is one table per family: prefix, gateway, interface, metric,
  source (DHCP, router advertisement, manual). It replaces
  `network_default_iface()` and the unused `route_*` code in `netinfra.c`.
- Fragment reassembly for IPv4 and IPv6 with strict limits (bytes per
  datagram, datagrams in flight, 30 s timeout), overlap rejected.
- Path MTU: ICMP "fragmentation needed" and ICMPv6 "packet too big"
  update a per-destination MTU, validated against the connection it names.

### 4.5 Transport registry

```c
typedef struct {
    uint8_t proto;                                     /* 6, 17, 1, 58 */
    void (*input)(nx_pkt *p, const nx_ip_meta *m);
    void (*icmp_error)(const nx_ip_meta *m, int type, int code, const uint8_t *inner, uint32_t n);
    const nx_sock_proto *sock;                         /* socket operations, or NULL */
} nx_transport;

int nx_transport_register(const nx_transport *t);
```

TCP, UDP and ICMP register themselves. A new protocol (for example SCTP
or a QUIC helper) is a new module and does not touch IP.

### 4.6 Socket layer

```c
typedef struct {
    int  (*create)(nx_sock *s);
    int  (*connect)(nx_sock *s, const nx_addr *a, uint16_t port, int nonblock);
    int  (*bind)(nx_sock *s, const nx_addr *a, uint16_t port);
    int  (*listen)(nx_sock *s, int backlog);
    int  (*accept)(nx_sock *s, nx_sock **out);
    long (*send)(nx_sock *s, const void *buf, size_t n, int flags);
    long (*recv)(nx_sock *s, void *buf, size_t n, int flags);
    int  (*shutdown)(nx_sock *s, int how);
    uint32_t (*ready)(nx_sock *s);                     /* NX_SIGNAL_* bits */
    void (*release)(nx_sock *s);
} nx_sock_proto;
```

The socket layer owns what every protocol shares: ownership, quotas,
timeouts, permission checks, readiness signalling and the user copy.
Protocols only implement the operations.

### 4.7 Firewall hooks (`nxfw`)

```c
typedef enum { NXFW_INGRESS, NXFW_LOCAL_IN, NXFW_FORWARD, NXFW_LOCAL_OUT, NXFW_EGRESS } nxfw_hook;
typedef enum { NXFW_ACCEPT, NXFW_DROP, NXFW_REJECT } nxfw_verdict;

nxfw_verdict nxfw_run(nxfw_hook h, nx_pkt *p, const nxfw_ctx *ctx);  /* ctx: socket owner, app id */
```

Section 7 describes the rules behind it.

## 5. Execution model

- **Today:** the kernel is not preemptible and runs on one CPU. Packet
  work happens in the `netd` thread (`network_poll`, timers every 10 ms)
  or in a syscall that waits through `network_wait`, so the stack needs no
  locks. Phase 1 keeps this model.
- **With SMP:** one network worker per CPU, receive queues per CPU when
  the NIC has several, a lock per socket and per conntrack bucket, and a
  read-mostly FIB swapped in whole when it changes. The module interfaces
  above already pass all state explicitly, so this needs no change to them.
- **Timers:** one timer wheel for TCP retransmission, delayed ACKs,
  keepalive, TIME_WAIT, reassembly, neighbour and conntrack expiry,
  instead of scanning every socket each tick.

## 6. Userspace API surface

### 6.1 Now (phase 1, PR #79, waiting for sign-off)

Syscalls 40-47 (socket, bind, listen, accept, connect, send, recv,
closesock), 48 `sock.setopt`, 49 `sock.poll`, 133 `net.if_list`, 134
`net.resolve`, 57 `random.get`. The contract is in
`docs/network/sockets-and-tls.md`.

### 6.2 Planned (each needs an `[ABI]` proposal; numbers are not allocated)

Stream N holds 48-49 and 133-139. The calls below need more numbers,
which S10 allocates on request (`docs/kernel/syscall-registry.md`).

| Call | Purpose | Phase |
|---|---|---|
| `sock.open(family, type, flags)` | IPv6 and flags (non-blocking, close-on-exec) at creation; returns a **handle** | 4 |
| sockets as handles | `obj.wait` with `NX_SIGNAL_READABLE` / `WRITABLE` / `PEER_CLOSED` covers sockets; handles can be passed over channels | 4 |
| `sock.getopt` | read options and the pending error | 4 |
| `sock.shutdown(h, how)` | half close | 4 |
| `sock.name(h, which, out)` | local and peer address | 4 |
| `sock.sendto` / `sock.recvfrom` | unconnected UDP with addresses | 4 |
| `listen` / `accept` implemented | server-side TCP (the numbers exist and return `-ENOSYS`) | 4 |
| `nx_sockaddr_in6_t`, `net.resolve` v2 | IPv6 addresses and AAAA answers | 6 |
| `net.if_config` | addresses, DNS, MTU, up/down (PRIV_SYSTEM, audited; drafted in `net.md`) | 7 |
| `net.route` | add, remove and list routes (PRIV_SYSTEM, audited) | 7 |
| `fw.*` | load a rule set atomically, read counters, read the log ring (PRIV_SYSTEM, audited) | 5 |

The phase 1 socket numbers stay as a compatibility path, as the repo
keeps old calls working: sockets created with `socket` (40) behave as
they do now.

### 6.3 Libraries

- **libnxsock** (new, userspace): the BSD-shaped API most ported code
  expects (`socket`, `connect`, `getaddrinfo`, `poll`, `setsockopt`
  subset, `inet_pton`), mapped onto NeolyxOS calls with NeolyxOS error
  codes. It also does Happy Eyeballs v2 (RFC 8305) once IPv6 exists. It
  is a library, so the kernel ABI stays NeolyxOS's own.
- **nxtls**: TLS 1.3 today; TLS 1.2 (ECDHE with AES-GCM and
  ChaCha20-Poly1305 only), a non-blocking handshake API and session
  resumption are later phases owned with stream S6.
- **nxhttp**: HTTP/1.1 client (S6), HTTP/2 later.

## 7. Firewall model

### 7.1 What exists

`kernel/src/security/firewall.c` has a 256-entry IPv4 rule table, a
connection table, a rate limiter, port-scan detection and per-PID app
permissions. It is initialised at boot, but **no packet path calls it**:
`ip_input` and `ip_send` never ask it for a verdict. Its rules are IPv4
only and its app rules are keyed by PID, which changes on every launch.
The new firewall reuses its data structures where they fit (rule fields,
counters, conntrack states) and wires them into the hooks above.

### 7.2 Connection tracking

- Entries keyed by family, protocol, both addresses and both ports
  (ICMP: id). States: new, established, related (ICMP errors and PMTU
  messages that quote a tracked flow), closing, closed.
- TCP tracking follows the handshake and sequence windows loosely
  enough for real networks (window scaling, SACK) and strictly enough to
  refuse out-of-window RSTs.
- Table size is fixed at boot from memory size. When it is full, new
  flows are refused and logged, never existing ones.

### 7.3 Rules

A rule set is an ordered list per hook. A rule matches on:
direction and interface, family, protocol, address prefixes, port
ranges, ICMP type, conntrack state, **app identity** (package id from its
signature, or "system service X"), and user. A rule ends in accept,
drop, reject (TCP RST or ICMP unreachable), log (with a rate limit) or
rate-limit.

Default policy for a desktop:

- Inbound: drop, except replies to established flows, DHCP and DHCPv6
  replies, NDP, the ICMP and ICMPv6 messages RFC 4890 requires, and
  services the user turned on.
- Outbound: accept, then narrowed by per-app rules.
- Loopback: accept, still counted.

Rule sets are loaded **atomically**: the kernel checks the whole set,
then swaps it in, or keeps the old one and returns an error. If no rule
set loads at boot, the built-in default above applies. The firewall
never falls open.

### 7.4 Per-app network permissions

Two levels, both needed:

1. **Capabilities** (S3's proposal `docs/desktop/proposals/sys-capabilities.md`,
   syscalls 90-99): `CAP_NET_CLIENT` (outbound), `CAP_NET_SERVER`
   (listen), `CAP_NET_RAW`, `CAP_NET_ADMIN`. They are checked at socket
   creation, `connect`, `bind` and `listen`, so a denied app gets an
   error code, not silent drops.
2. **Firewall app rules**, for finer policy ("this app may reach only
   these hosts or ports"), checked in the local-out and local-in hooks
   with the socket owner's app identity.

The app identity comes from the signed package (S7). Until S7 exists,
system services are identified by their fixed image path, and other
apps fall under a single "unsigned apps" identity.

### 7.5 Logging and audit

- Every rule set change, every enable or disable, and every permission
  change is written to the audit log (`security/audit.c`) with who made
  it.
- Dropped and logged packets go to a fixed-size kernel ring with a rate
  limit per rule. `nx.fwd` reads the ring (`fw.*`) for Settings and for
  the log file.

## 8. TCP: what a modern stack needs

| Feature | RFC | Phase |
|---|---|---|
| Out-of-order queue, fast retransmit, measured RTO | 5681, 6298 | 1 (done in #79) |
| Window scaling and timestamps (larger windows, PAWS) | 7323 | 3 |
| Selective acknowledgements and SACK-based recovery | 2018, 6675 | 3 |
| Congestion control: CUBIC, with NewReno as fallback, slow start, initial window 10 | 9438, 5681, 6928 | 3 |
| Keepalive (option per socket) | 9293 | 3 |
| Delayed ACK, Nagle with a per-socket off switch | 9293 | 3 |
| Path MTU discovery and packetization-layer PMTUD | 1191, 8201, 4821 | 3 (IPv4), 6 (IPv6) |
| Initial sequence numbers per RFC 6528, SYN cookies for servers | 6528, 4987 | 3, 4 |
| ECN | 3168 | later |

Receive and send buffers grow with the measured bandwidth-delay
product, up to per-socket and system limits, instead of the fixed 32 KB
and 16 KB of today.

## 9. IPv6

- Addressing: SLAAC (RFC 4862) with stable private interface IDs
  (RFC 7217) and temporary addresses (RFC 8981); DHCPv6 (RFC 8415)
  when the router says so.
- NDP (RFC 4861) in the shared neighbour cache; MLD for the multicast
  groups the host joins.
- ICMPv6 (RFC 4443), with the filtering rules of RFC 4890.
- Source address selection and destination ordering (RFC 6724).
- Resolver: AAAA queries, and Happy Eyeballs v2 in libnxsock, so a
  broken IPv6 path does not slow down connections.

## 10. Services

| Service | Job | Talks to the kernel through |
|---|---|---|
| `netcfgd` | interface bring-up, DHCPv4 and v6, router advertisements, Wi-Fi association, manual configuration from Settings | `net.if_config`, `net.route`, `net.if_list` |
| `nx.resolver` | DNS cache, search domains, per-interface servers, later DNS over TLS / HTTPS and DNSSEC validation | UDP/TCP sockets, nxtls |
| `nx.fwd` | load and validate rule sets, per-app rules from the package database, log collection | `fw.*` |

The kernel keeps a minimal stub resolver (phase 1 `net.resolve`) so the
system can resolve names before the services run, and as a fallback.
DHCPv4 stays in the kernel until `netcfgd` exists, then moves out.

## 11. Testing

- **Host tests per module:** packet parsers fed hostile input (every
  length and offset field), the TCP state machine against a simulated
  network with loss, reordering, duplication and delay, conntrack and
  rule matching, the FIB, reassembly limits.
- **QEMU tests:** `nettest` and `tlstest` (phase 1), then one test per
  phase: IPv6 on QEMU user networking, a server test (listen and accept
  from the host), firewall tests (an inbound connection refused, an app
  rule enforced, the log line written).
- **Interop:** large downloads from real servers under loss (QEMU
  netdev filters), and connections to Linux, Windows and macOS peers.
- **Performance:** throughput and latency on the low (1 CPU, 1 GiB) and
  normal VM profiles of `scripts/regression.sh`.

## 12. Phased roadmap

Each phase is its own PR. Phases that add ABI open with an `[ABI]`
proposal PR and wait for sign-off before the code PR merges.

| Phase | Content | ABI | Depends on |
|---|---|---|---|
| **1** | Socket timeouts, `sock.poll`, non-blocking connect, `net.resolve`, `random.get`, TCP out-of-order/fast retransmit/RTO, nxtls root loading; enough for Zepra over HTTP and HTTPS | Beta batch (48, 49, 57, 134), [#79](https://github.com/KetiveeAI/NeolyxOS/pull/79) | owner sign-off |
| **2** | `nx_pkt` pool, `nxnic_ops`, e1000 on it, virtio-net driver, loopback through the stack, FIB replacing `network_default_iface` | none | 1 |
| **3** | TCP: window scaling, timestamps, SACK, CUBIC, keepalive, delayed ACK, PMTUD, RFC 6528 ISNs, auto-tuned buffers; host TCP simulator | one `sock.setopt` option (keepalive), proposal | 2 |
| **4** | Sockets as handles with `obj.wait`, per-process socket handles, `listen`/`accept`, `sendto`/`recvfrom`, `shutdown`, `getopt`, `name`; libnxsock | proposal | 2 |
| **5** | Firewall: hooks in every path, conntrack, atomic rule sets, default desktop policy, log ring, `fw.*`, `nx.fwd`; per-app rules once capabilities (S3) and app identity (S7) exist | proposal | 2, 4 |
| **6** | IPv6: addresses, NDP, ICMPv6, SLAAC, DHCPv6, AAAA in `net.resolve` v2, Happy Eyeballs in libnxsock | proposal | 2, 4 |
| **7** | `netcfgd`, `nx.resolver`, `net.if_config`, `net.route`, Settings > Network editing; Wi-Fi when the driver can really associate | proposal (drafted in `net.md`) | 4, 6 |
| **8** | nxtls: TLS 1.2, non-blocking handshake, session resumption (with S6) | none (library) | 1 |
| later | VLAN, bridge and NAT on the `netinfra.c` groundwork, multi-queue and offloads, ECN, HTTP/2 and QUIC in userspace | as needed | 2-7 |

Phase 1 is the only one with code today. Phases 2 and 3 change no ABI
and can start while the owner reviews 4 to 7.

## 13. Decisions for the owner

1. **Sign-off of phase 1** (Beta ABI batch plus non-blocking connect).
2. **Sockets as handles** (phase 4): unify readiness on `obj.wait`
   instead of adding a second wait mechanism. Recommended.
3. **Where DNS lives:** the kernel stub stays as a fallback and
   `nx.resolver` takes over caching (recommended), or DNS stays only in
   the kernel.
4. **Default inbound policy:** drop everything that is not a reply or an
   enabled service (recommended for a desktop), or accept.
5. **App identity for firewall rules:** the package signature from S7
   (recommended), with image paths for system services until then.
6. **Root store (D5)**: decided 2026-12-22, the Mozilla/CCADB list
   (`config/root-store/`).
7. **DHCP in userspace** once `netcfgd` exists (recommended), or kept in
   the kernel.
