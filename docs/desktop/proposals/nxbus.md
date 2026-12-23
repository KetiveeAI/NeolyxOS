# NXBus: app to app messaging

Area: desktop userspace (`desktop/shell/nxbus/`) and the app SDK (`sdk/nxbus/`).
Status: protocol 1.0 implemented and tested in QEMU (2026-12-07). No kernel
change, syscall, boot flow or memory layout change. Requested by the project
owner on 2026-11-30 (ops #41).

## What it is

A broker inside the desktop listens on the kernel port `nx.bus`. Apps link
`libnxbus.a` and open one connection to it. Through that connection an app can:

- **register a service** name others can find (`user.notes.sync`),
- **connect** to a service: the broker creates a channel pair, gives one end
  to each app and steps out. Messages on that *link* never pass through the
  broker,
- **publish events** on topics under a service it owns, and **subscribe** to
  topics of others,
- **handle and invoke intents** ("open this `.txt` path"): the broker finds
  the handler by extension, then MIME hint, then `*`. With no handler, `open`
  falls back to the shell (Files, the app for the type).

Wire format: `sdk/nxbus/nxbus_proto.h` (16-byte header, fixed-size
structs with size asserts, every message at most 1024 bytes, the kernel's
`NX_CHAN_DATA_MAX`). Client API: `sdk/nxbus/nxbus.h`.

| Piece | File |
| --- | --- |
| Wire format | `sdk/nxbus/nxbus_proto.h` |
| Client library (freestanding, no libc, no allocation) | `sdk/nxbus/nxbus.c`, `make -C sdk/nxbus` |
| Pure checks, tables, built-in policy | `desktop/shell/nxbus/nxbus_check.c` |
| Broker (accept, requests, queues, delivery) | `desktop/shell/nxbus/nxbus_broker.c` |
| Desktop hooks (identity, App Permissions, "open" fallback, "install", the store verbs) | `desktop/shell/nxbus/nxbus_desktop.c` |

The desktop starts the broker right after the window server and polls it once
per frame loop iteration, so a request waits at most one frame tick (16 ms).

## Names

Service names and topics are 2 to 8 segments of `a-z 0-9 _ -` joined by `.`,
at most 63 bytes. A subscription pattern may end in `.*` (that name and
everything under it). A topic belongs to the registered service with the
longest name it lies under, and only that service's owner may publish on it.

| Namespace | Who may register |
| --- | --- |
| `sys.` | system processes only |
| `app.<name>.` | only the identified app whose program name is `<name>` (`/apps/Calculator` owns `app.calculator.`) |
| `user.` | anyone; nothing about the owner is verified |
| anything else | nobody |

## Security model

- **A client never states who it is.** The broker takes the PID from
  `port.accept`; the desktop maps it to an app id (the program path the shell
  started, e.g. `/apps/bustest`) and the broker puts that identity into every
  message that tells one app about another (`nxbus_peer_t`, flag
  `NXB_PEER_IDENTIFIED`). `/apps` is read-only under System Integrity
  Protection, so the path names the code that runs.
- **PID reuse.** The kernel reuses PIDs round-robin after about 255 starts
  and cannot yet say whether a PID is still the same process. The desktop
  therefore trusts a PID's identity only while that process holds a window
  server or bus connection (claimed on connect, released on close), or for
  15 seconds after starting it if it has not connected yet
  (`desktop_spawn_tracked`, `desktop_shell.c`). A per-process app id in the
  kernel PCB would close the remaining window (see
  `devices-policy-passwords.md`).
- **Two policies, both must agree.** The built-in rules (`nxb_default_allow`:
  namespaces, private services visible only to the same app, the `sys.` table)
  run first, then the user's App Permissions:

  | Request | Permission (System Settings > App Permissions) |
  | --- | --- |
  | REGISTER, HANDLE | Offer a service to other apps |
  | CONNECT, PUBLISH, INVOKE | Talk to other apps |
  | LOOKUP, SUBSCRIBE | built-in rules only |

  Defaults: built-in apps allow both; other apps may talk, and "Offer a
  service" is Ask, which refuses until the system can show a prompt. Every
  refusal is listed under "Recently refused".
- **Invoke "open" with no handler** follows the window protocol's SHELL_OPEN
  rules: the caller must own the focused window and have "Open other apps and
  files".
- **Invoke "install"** (verb reserved for the system: no app can HANDLE it)
  goes to the desktop's installer, never to an app. The path must be an
  absolute `.nxpkg` path; App Permissions gate it as "Talk to other apps".
  The desktop verifies the package and its signature, then asks the user in
  a dialog the caller cannot answer (apps cannot send input to the desktop).
  The reply is `NXB_INVOKED_SYSTEM` when the dialog is shown;
  `-NXB_EAGAIN` while another install waits for an answer, `-NXB_EPERM` when
  the package is refused (the desktop shows and logs why), `-NXB_ENOENT`
  for a missing file. See `System/Library/Specs/nxpkg.md`, "Installing on
  NeolyxOS".
- **Invoke "store-keys" and "store-catalogue"** (reserved in the same way) hand
  the desktop a file of the store. It keeps the file when it is correctly
  signed and newer, at most once per 10 seconds for each verb and program.
  Codes: `System/Library/Specs/nxstore.md`, "What the desktop keeps".
- **Events of private services** reach only system processes and the same
  identified app (`nxb_event_visible`).
- **Services of the desktop itself** (`nxbus_broker_host`, at most 4) are
  reached with the same LOOKUP and CONNECT; the desktop keeps the other end
  of the link. Each has its own rule for who may connect, which replaces the
  two policies above. A refused caller gets `-NXB_ENOENT`, as for a name that
  does not exist, and nobody can REGISTER the name. The owner is reported as
  PID 0 with `NXB_PEER_SYSTEM`. The only one is `sys.settings`, for the
  Settings program (`settings-process.md`).
- **Links** are plain channels between two apps; each side must check what it
  receives. `nxbus_link_recv` checks the framing and drops malformed messages
  (`-NXB_EPROTO`); the meaning of `type` and the data is the two apps'
  business.

## Errors and limits

Every request gets exactly one reply: its own reply type or `ERROR` with a
negative code (`NXB_E*`, kernel errno numbers). Limits are in
`nxbus_proto.h`; the main ones:

| Limit | Value |
| --- | --- |
| Message (header included) | 1024 bytes |
| Event data | 256 bytes |
| Link message data | 1000 bytes |
| Broker connections | 24, at most 2 per process |
| Services | 64, 8 per connection |
| Subscriptions | 128, 16 per connection |
| Intent handlers | 32, 8 per connection |
| Rate | 64 requests at once, then 32 per second; 256 refusals in a row close the connection |
| INVOKE | one per connection per 500 ms |
| Reply wait (client) | 2 s |

A protocol violation (bad magic, length, op, flags, id 0, handles with a
request, anything before HELLO, a second HELLO) closes the connection and is
logged with the reason. A client that does not read its replies is closed
once 16 messages wait for it. Events for a slow subscriber are dropped and
counted (`missed` in the next event).

## Tests

| Test | What |
| --- | --- |
| `tests/host/nxbus_check_test.c` (host, also ASan/UBSan) | framing, names, verbs, patterns, paths, namespaces, rate limit, tables, built-in policy, event visibility |
| `tests/userland/bustest` (`scripts/qemu_run.sh --run bustest`) | against the real broker. Default permissions: identity, argument checks, refusals (sys. name, service registration, topic not owned), INVOKE with no handler, an unidentified child, link round trip, malformed link message, closed link. With "Offer a service" allowed for `/apps/bustest`: register, publish to its own subscription, a child connects, the introduction and an echo over the link |

QEMU, 2026-12-07: 27 checks pass with default permissions; 34 pass with a
seeded `app_policy.nlc` that allows `bus-service` for `/apps/bustest`.

## Not done yet

- Shared memory on links (`NXB_F_SHM`, `nxb_shm_ref_t`): in the wire format,
  refused by this library version.
- A prompt for "Ask".
- System events from the desktop itself (`nxbus_broker_publish`, e.g.
  `sys.appearance.changed`): the call exists, nothing publishes yet.
- The broker waits are separate from the window server's: the desktop could
  wait on both sets in one `obj.wait` to answer bus requests without the
  frame-tick delay.
