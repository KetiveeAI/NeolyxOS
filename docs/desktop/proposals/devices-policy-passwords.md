# Proposal: kernel support for Devices, App Permissions and Passwords

Area: Settings and security (`desktop/shell/views/settings_panes_security.c`,
`desktop/lib/nxpolicy.c`, `desktop/lib/nxpassword.c`).
Status: proposal only. No syscall numbers, kernel ABI, boot flow or memory
layout were changed. Each item needs the project owner's sign-off.

## What works today without kernel changes

| Piece | Where | Enforced by |
| --- | --- | --- |
| Per-app policy store: allow / ask / deny for 10 permissions, stored in `/System/Config/app_policy.nlc` with a CRC-32 line | `desktop/lib/nxpolicy.c` | The file is under `/System/Config`, which System Integrity Protection lets only system processes write |
| "Open other apps and files" (`shell-open`) | `desktop/shell/nxserver/nxserver.c`, `req_shell_open` | The window server, before it hands a path to the shell |
| "Talk to other apps", "Offer a service" (`bus-talk`, `bus-service`) | `desktop/shell/nxbus/nxbus_desktop.c` | The NXBus broker, on every request (`nxbus.md`) |
| Password rules (length; mix and common passwords always on) | `desktop/lib/nxpassword.c` | Setup, when it checks a new account password |
| Password generator | System Settings > Passwords | Draws from `random.get` (57); refuses to produce a password when the kernel does not answer |
| Devices pane: display, processor, memory, network adapters | `settings_sysinfo.c`, `nxnet.c` | Read-only |

The app id is the program path the desktop started (`/apps/Path`), looked
up from the client's PID; a window title is never trusted. A process the
desktop did not start has no id and gets the defaults for "other apps".

The kernel reuses PIDs (round-robin, after about 255 starts) and has no
call that tells whether a PID is still the same process, so the desktop
trusts a PID only while that process holds a connection to the window
server (claimed on connect, dropped on disconnect), or for 15 seconds after
starting it if it has not connected yet. A per-process app id in the PCB
(section 3) would remove this gap.

"Ask" has no prompt yet, so it refuses (fail closed) and the refusal is
listed under System Settings > App Permissions > Recently refused.

## What needs the kernel

### 1. Device list (Devices pane)

The kernel finds PS/2 and USB controllers, disks and audio controllers, but
no call lists them for userspace, so the pane shows "No device list" for
those classes.

Proposed call: `long sys_device_list(nx_device_info_t *out, uint32_t cap, uint32_t *count)`.

```c
typedef struct {
    uint32_t class;          /* NX_DEV_INPUT, NX_DEV_STORAGE, NX_DEV_AUDIO, NX_DEV_USB, ... */
    uint32_t flags;          /* present, driver bound, removable, boot device */
    uint16_t vendor, device; /* PCI or USB ids, 0 when not applicable */
    char     name[48];       /* driver's description, NUL-terminated */
    char     driver[24];     /* "ahci", "e1000", "ps2kbd" */
} nx_device_info_t;
```

- `PRIV_USER`, read-only. No serial numbers or MAC addresses (those stay with
  the network service), so it does not identify the machine.
- Errors: `-EFAULT` for bad pointers, `-EINVAL` when `cap` is 0 or above 64.

### 2. Account passwords (Users & Accounts, sign-in window)

Setup cannot create accounts ("unsupported", `setup_store.c`), and the kernel's
`user_auth.c` is unreachable and unsafe (weak-points item 2). The rules in
`nxpassword.c` are ready to be applied by whatever sets account passwords.

Proposed: an account service (a system process, not the desktop) that owns
`/System/Accounts`, stores PBKDF2-HMAC-SHA-256 hashes (`lib/nxcrypto`,
`nxc_pbkdf2_sha256`, at least 600,000 iterations, 16-byte salt from
`random.get`) and answers `verify`, `set_password` and `lock_after_failures`
over a named port (`nx.accounts`). The kernel needs only a per-process user id
in the PCB so the service can tell who is asking; that is the same change as
weak-points item 2 and belongs in the capability proposal.

The "Wrong passwords before a wait" and "Lock after inactivity" values in
System Settings are stored in the `passwords` section of the user config for
that service to read.

### 3. Enforcing the other permissions

| Permission | Who could enforce it | Needs |
| --- | --- | --- |
| Files outside the app's folder | Kernel VFS, with the caller's app id | Per-process app id in the PCB, set by `spawn` from the image path |
| Network | Kernel socket layer | Same app id; a check in `sock.open` |
| Play sound | The future audio service | A sound-output path (none exists yet) |
| Microphone, Camera | Their drivers' services | Device paths (none yet) |
| Talk to other apps, Offer a service | The NXBus broker (`nxbus_desktop.c`) | **Done** (2026-12-07): the broker checks them on every request; see `nxbus.md` |
| Notifications | The desktop | A notification request in the window protocol |
| Run in the background | The kernel scheduler and the desktop | App classes (`proc.set_class`) plus an app id |

Until a row lands, System Settings marks the permission with `*`
("stored, but nothing checks this permission yet").

## Decisions for the owner

- **Turning off "Require a mix" and "Refuse common passwords".** Setup has
  always enforced both, so `nxpw_policy_set` refuses to switch them off and
  System Settings shows them as "Always on". Making them optional is a
  security-vs-usability choice.
- **Non-ASCII passwords.** `nxpw_policy_check` accepts printable ASCII only
  (the sign-in keyboard path is ASCII today). Setup did not check this
  before.

## Not in scope

- An encrypted password vault for users' web and app passwords. It needs the
  account service (for the key) and is a separate proposal.
- Prompts for "Ask". They need a system modal the window server can show above
  the requesting app.
