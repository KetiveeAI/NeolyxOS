# Lock screen and sign-in

One screen does both: sign-in after boot and the lock screen later. It is part of the desktop process.

| File | What it holds |
| --- | --- |
| `desktop/shell/lock_flow.c` | The rules, with no drawing: typed password, check, waits, boot decision |
| `desktop/shell/lock_screen.c` | Drawing, keys and mouse, log lines, reading the store at boot |
| `desktop/lib/nxaccount.c` | The account store and the password check |
| `desktop/shell/desktop_shell.c` | Hooks: input goes to the lock screen first, only the lock screen is drawn, auto-lock |

## At boot

`lock_screen_init()` runs before any app window can open. It reads the account
store (`/System/Security/accounts.nlc`) and the Setup marker
(`/System/Config/setup_complete.nlc`):

| Account store | Setup marker | Result |
| --- | --- | --- |
| Has an account | any | Sign-in |
| None | missing | First-run Setup |
| None | names no account (test images) | Desktop, with a WARNING log line |
| None | names an account, or unreadable | Blocked |
| Unreadable or damaged | any | Blocked |

**Blocked** says what is wrong and offers only Try Again, which reads the store
again. There is no recovery or bypass path; adding one is the owner's decision.

## Locking

- NX+L, or Lock Screen in the system menu.
- After the inactivity time in System Settings > Passwords (5 minutes by
  default, 0 = never). Only keyboard and mouse input counts as activity, so a
  playing video does not hold it off.
- A computer without an account does not lock, because nothing could unlock it.

While locked, `desktop_handle_mouse` and `desktop_handle_key` pass everything
to the lock screen and return, so apps, the dock, menus, shortcuts and dialogs
get nothing. The frame holds only the lock screen: windows, overlays and
notifications are not drawn at all. Apps keep running.

## The password check

- Only `NXACCT_OK` from the account store unlocks. A store that goes missing
  or bad while locked leads to Blocked.
- Characters come from the kernel keymap (Shift and Caps Lock applied), the
  same source as in Setup: all printable ASCII, up to 63 characters.
- The typed password is wiped with volatile stores as soon as a check starts,
  and when the field is cleared. The check's own state (`nxacct_verify_begin`,
  `_step`) is wiped with the answer. Passwords are never logged.
- PBKDF2 with 600,000 rounds takes 0.30 to 0.39 s in QEMU with KVM on
  the development machine, and up to 0.64 s while that machine was busy
  (2026-12-22, 18 checks; the longest part was 11 ms). Not measured on real
  hardware.
  It runs in parts of about 8 ms between frames, so the pointer and the clock
  keep moving. Each check logs its time (`[LOCK] password check took ...`).
- Wrong passwords are counted until a right one. From the limit in System
  Settings (5 by default) on, each costs a wait: 30 s, then twice as long each
  time, up to 15 minutes. The count is in memory, so a restart clears it.
- The hint shows after 3 wrong passwords.

## Known limits

- A program that is already running can poll the input devices (`input.poll`)
  and write to the mapped framebuffer, so a hostile one could read keys or
  draw over the lock screen. This needs a kernel rule on who may do that.
- The kernel's input queue may hold the last keys until new ones overwrite them.
- One account only, and no way to change the password yet.

## Tests

- `tests/host/lock_flow_test.c`: right, wrong, empty and longest passwords,
  every printable character, waits, missing, unreadable and corrupt stores
  before and during a lock, the boot table.
- `scripts/qemu_setup_test.sh`: Setup, then sign-in, lock, wait and unlock,
  then boots with a damaged and a deleted account file.
