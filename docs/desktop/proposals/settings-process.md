# Settings as its own process

Status: built. Protected settings: option A, decided by the owner on 2026-12-23 (section 4).

System Settings runs as `/apps/Settings`, an ordinary user process under the
view host (`desktop/viewhost/settings`). It gets no extra rights. It reads what
any app may read, and asks the desktop for everything else over one NXBus link.
No system call and no window protocol message was added or changed.

## 1. What each page reads and changes

"Desktop" means state only the desktop process has. "Stored" means
`/System/Config/user_defaults.nlc`, which ordinary processes can read but not write.

| Page | Reads | Changes | Needs |
|---|---|---|---|
| About, General, Storage, Devices | CPU, screen size, uptime, clock, memory, ABI and network interface lists | nothing | nothing |
| Network | interface list | Wi-Fi, IPv4, host name: the kernel answers "unsupported" today | nothing |
| Appearance | theme, accent, sidebar size | the same | desktop (theme), stored |
| Display | screen size, Night Mode, frosted glass state | Night Mode and its warmth | desktop, stored |
| Wallpaper | the wallpaper | nothing | nothing: the picture is generated, so Settings makes a small copy |
| Dock | layout, position, size, magnification, auto-hide, number of apps | the same, except the number | desktop (the dock saves them) |
| Sound | volume, two switches | the same | desktop (volume), stored |
| Notifications | count, three preferences | the preferences; send a test; clear all | desktop, stored |
| Keyboard, Mouse, Date & Time, Software Update | preferences | the same | stored |
| Fonts, Developer | – | open Font Manager, open Task Manager | desktop |
| Users | three preferences | power buttons at sign-in; **automatic sign-in; password hints** | stored |
| Privacy & Security | firewall state | **where apps may come from; ask for a password** | desktop, stored |
| App Permissions | the policy store, recent refusals | **every app's permissions; clear the list of refusals** | desktop (`app_policy.nlc`) |
| Passwords | password rules; makes passwords locally | **minimum length, wrong attempts, auto-lock time** | desktop (used by the lock screen) |

**Bold**: protected settings, because changing them can weaken the computer's security.

Many stored preferences have no reader outside Settings yet (key repeat, tracking
speed and others). That was so before and is unchanged.

## 2. The service `sys.settings`

The desktop hosts it itself (`nxbus_broker_host`, `desktop/shell/settings_service.c`).
Messages: `desktop/include/settings_proto.h`. Rules: `desktop/shell/settings_check.c`,
pure code covered by `tests/host/settings_check_test.c`.

There are seven requests: read the state, set one value from a fixed table, run
one of five fixed actions, list apps, list refusals, set and reset an app's
permissions. No request carries a path, a section name or free text other than
an app id that must already exist in the policy store.

**Who may connect.** Only a process the desktop itself started as Settings, by PID.
A window title counts for nothing. Everyone else gets "no such service", the same
answer as for a name that does not exist, and the refusal is logged.

**Each request.** The kernel stamps each channel message with the sender's PID. The
desktop checks it again every time. Reads need no more than that. A change also needs:

- the Settings window to be the active one;
- the screen unlocked and Setup not running;
- a key or button in that window in the last 2 seconds, or a button still held.

**Malformed messages** close the link. An unknown setting, a value out of range or a
wrong size is answered with an error and changes nothing.

App Permissions cannot block Settings from this service, or a user could lock
themselves out of undoing it.

## 3. If something fails

- Settings crashes: its window closes, the desktop goes on, nothing is half-saved
  (each change is one request and one verified file save).
- The desktop does not answer or refuses: Settings says so on every page.
- A change applies but cannot be saved: Settings says it lasts until restart.

## 4. The protected settings

Before, these were changed by code inside the desktop process. Now an ordinary
process would ask for them, with requests that every other app is refused.

| Option | For | Against |
|---|---|---|
| **A. The checks in section 2 (recommended)** | Pages work as today. Another app cannot use them. | If Settings itself were taken over, it could change them while the user is working in it. |
| B. A, and the desktop asks "Allow this change?" in its own dialog when a change loosens security | A taken-over Settings cannot loosen anything unseen | One more click; a new dialog to build and test |
| C. A, and the account password for each change | Strongest | Slow to use; accounts without a password need another path |

Recommendation: A for the beta, B afterwards. Settings opens no user files or web
content; the only outside text it shows is app and network names, with fixed sizes.
The version inside the desktop has the same weakness, with far more rights.

**Decision (owner, 2026-12-23): option A.** The desktop also writes an audit line
for every protected change. Option B stays open for after the beta.
