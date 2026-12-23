# NeolyxOS Rescue

A place to go when NeolyxOS does not start properly: read what happened at
the last start, open the Zepra browser to look for help, and get to the
installer. It follows the idea of macOS Recovery. The name shown to users is
always **NeolyxOS Rescue**; source names (`BOOT_MODE_RECOVERY`,
`recovery.c`) keep "recovery".

Requested and named by the project owner. The browser stays a userspace app:
no browser code is in the kernel or the UEFI loader.

## Getting there

On an installed computer, press F2 while the start-up screen says "Press F2
for boot options". The boot menu has two entries for it:

| Entry | Starts |
| --- | --- |
| NeolyxOS Rescue | the Rescue screen |
| Zepra Browser - Get Help Online | Rescue, and the browser as soon as there is a network connection |

The menu appears only on an installed system (the `instald.mrk` marker). An
installer or build image starts without it, so there is no Rescue there yet.

## How it works

```
F2 boot menu (kernel/boot_firmware.c)
  -> boot_desktop_set_start()          one value in kernel memory
  -> nx_kernel_start()                 the normal kernel start
  -> desktop.elf, argv[1] = "--rescue" or "--rescue=browser"
       desktop/shell/rescue_flow.c     decides: what can start, why not
       desktop/shell/rescue.c          draws it, takes the input
         -> /apps/Zepra --recovery     an ordinary process and window
```

- **No new syscall, no boot info change, no UEFI loader change.** The menu is
  part of the kernel image, and process arguments already exist.
- **Rescue is a mode of the desktop process**, not another program: it uses
  the same window server, fonts and input, and is there whenever the desktop
  itself can be loaded. If `desktop.elf` is damaged, Rescue does not start
  either; the installer in the boot menu does not need it.
- **It does not use the kernel's recovery flags.** `boot_guard`'s
  `BOOT_MODE_RECOVERY` lets System Integrity Protection be turned off
  (`kernel/src/fs/sip.c`). Rescue opens a web browser, so protection stays on.

### What is left out in Rescue

No dock, menu bar, app drawer, search, shortcuts, sign-in, Setup, or files on
the desktop. The only program it starts is Zepra. Requests by a program to
open a file or folder in another app, and the clipboard, are refused as they
are on the lock screen. An interrupted app installation is not repaired (the
next normal start does that).

### The Rescue screen

| Item | What it does |
| --- | --- |
| Zepra Browser | starts `/apps/Zepra --recovery`. Shown disabled, with the reason, when it is not on this system or there is no network connection. |
| Start-up Log | the saved kernel log of the last normal start (`\EFI\NEOLYX\boot.log`). A Rescue start does not overwrite it. The kernel saves it when the desktop starts, so a start that failed before that is not in it. |
| Reinstall or Manage Disks | says how: these tools are in the boot menu, which needs a restart. |
| Restart, Shut Down | the desktop's own dialog (files are flushed first) |

Arrow keys and Enter, or the pointer. When the browser's window closes, the
Rescue screen is back. While it is minimised the screen is back too, and the
Zepra item brings the window up again.

With `--rescue=browser` the browser starts by itself once the network is up.
After 20 s without a connection Rescue stops waiting and says so.

### What Zepra has to do

Started with `--recovery`, Zepra uses a temporary profile and no extensions
and does not write to the user's data (Zepra repository, `docs/neolyxos/PORTING.md`).
The app drawer starts it with no arguments: normal mode.

## Limits

- **It is not a security boundary.** Rescue asks for no password and shows no
  personal files itself, but the disk is not encrypted, and a program running
  in Rescue can read `/Users` like any program. Somebody at the keyboard can
  already read the disk from the boot menu's Terminal. A password for Rescue
  belongs with one for the boot menu, and with disk encryption.
- The installer has no help area to open the browser from: it runs in the
  kernel before any program can. Its users reach Rescue after the restart.
- Rescue runs from the installed disk. A disk that cannot be read needs an
  installer USB stick.
- `kernel/src/core/recovery.c`, an older menu, is compiled but nothing calls
  it. It is unchanged.

## Later: Internet Recovery

Downloading a fresh Rescue image when the disk's own is damaged. It needs a
network stack and TLS before the desktop (in the loader or a small kernel
image), a signed image and a server for it. Not started.

## Test

`scripts/qemu_rescue_test.py` boots an installed image, picks both entries
from the boot menu with the keyboard and checks the behaviour above, with
`cxxhello` standing in for Zepra. `tests/host/rescue_flow_test.c` checks the
decisions.
