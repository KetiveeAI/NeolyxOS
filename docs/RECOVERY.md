# NeolyxOS Rescue

A place to go when NeolyxOS does not start properly: read what happened at
the last start, and open the Zepra browser to look for help. It follows the idea of macOS Recovery. The name shown to users is
always **NeolyxOS Rescue**; source names (`BOOT_MODE_RECOVERY`) keep
"recovery".

Requested and named by the project owner. The browser stays a userspace app:
no browser code is in the kernel or the UEFI loader.

## Getting there

On an installed computer, press F2 while the start-up screen says "Press F2
for boot options". The boot menu has two icons for it. Choose one with the
arrow keys and Enter, or click it and then its Start button:

| Icon | Starts |
| --- | --- |
| NeolyxOS Rescue | the Rescue screen |
| Zepra Browser | Rescue, and the browser as soon as there is a network connection |

The menu appears when the disk has the `instald.mrk` marker: on an installed
system, and on the images `rebuild_image.sh` makes.

When the desktop has crashed 4 times in 5 minutes, a text screen offers S for
NeolyxOS Rescue as well. It opens without a restart and follows the same rules
(`kernel/src/core/desktop_supervisor.c`).

## How it works

```
F2 boot menu (kernel/src/video/boot_menu.c, run by kernel/boot_firmware.c)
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
  either.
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
| Restart, Shut Down | the desktop's own dialog (files are flushed first) |
| Erase and Start Over | deletes everything people added to this computer, after the word ERASE is typed. NeolyxOS stays and first-run Setup starts again. See below. |

Arrow keys and Enter, or the pointer. When the browser's window closes, the
Rescue screen is back. While it is minimised the screen is back too, and the
Zepra item brings the window up again.

With `--rescue=browser` the browser starts by itself once the network is up.
After 20 s without a connection Rescue stops waiting and says so.

### Erase and Start Over

For a forgotten password, or before giving the computer away. Decided by the
owner on 2026-12-23. `desktop/shell/erase.c` holds the steps (no drawing, no
system calls), `erase_fs.c` the file calls:

1. Everything in `/Users`, `/home`, `/tmp`, `/var/tmp`, `/Applications`,
   `/Library` and `/System/Config` (but Setup's marker): each file is
   overwritten with zeros where it is, then deleted.
2. The free space is filled with zeros, for files deleted earlier.
3. The account files are overwritten and deleted, and Setup's marker last.

The order makes a power cut at any point safe: while a personal file is left
the accounts lock the computer; when they are gone the marker keeps the lock
screen shut, and without it there is nothing left to see. Erasing again
finishes the job. A filler left in `/tmp` is removed at the next normal start.

- It asks for no password. That is its purpose, and it shows nobody any file.
  Somebody with the computer in their hands can delete everything on it, as
  they could with a USB stick.
- File names may stay in unused folder entries, and an SSD keeps old blocks
  where no program can reach them. Only disk encryption solves the second.
- If some place cannot be overwritten, the rest is erased and the last page
  says so.
- Speed is limited by the FAT driver, which allocates one cluster at a time.
  In QEMU: 64 MB on a disk with 4 KB clusters took about 12 s.

### What Zepra has to do

Started with `--recovery`, Zepra uses a temporary profile and no extensions
and does not write to the user's data (Zepra repository, `docs/neolyxos/PORTING.md`).
The app drawer starts it with no arguments: normal mode.

## Limits

- **It asks for no password**, so programs in it cannot read, list or change
  `/Users` and `/home`: System Integrity Protection hides them for the whole
  Rescue start (`sip_set_rescue`). Tools that need personal files come later,
  behind the account password: `docs/kernel/proposals/boot-menu-password.md`.
  The disk is not encrypted, so this does not stop somebody who takes the disk
  out or starts from another one.
- There is no way to reinstall NeolyxOS from here: the installer does not work
  yet. Erase and Start Over keeps the installed system files as they are.
- Rescue runs from the installed disk. If that cannot be read, Rescue cannot
  start.

## Later: Internet Recovery

Downloading a fresh Rescue image when the disk's own is damaged. It needs a
network stack and TLS before the desktop (in the loader or a small kernel
image), a signed image and a server for it. Not started.

## Test

`scripts/qemu_rescue_test.py` boots an installed image, picks both entries
from the boot menu with the keyboard and checks the behaviour above, with
`cxxhello` standing in for Zepra. `tests/host/rescue_flow_test.c` checks the
decisions.

`scripts/qemu_erase_test.py` erases a disk with accounts, files, settings and
an app, searches the raw disk for the old text, and cuts the power during the
files, the free space and the accounts. `tests/host/erase_test.c` does the
same after every single change, and with every change failing once.
