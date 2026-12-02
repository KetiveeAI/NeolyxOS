# NeolyxOS test and demo report (2026-12-02)

Tested commit `3503187` (main, after PR #81) on Ubuntu, GCC 15.2, binutils 2.46, gnu-efi 4.0.0, QEMU with KVM
and OVMF. Clean worktree, built with `./build_all.sh clean` then `./rebuild_image.sh`, booted the way
`boot_test.sh` does (AHCI boot disk + 4 GB target disk, 8 GB RAM, `-smp 8`, e1000 on user networking) but
headless, driven and screen-captured over QMP.

Demo video (1080p, 1:46, captioned, for the pitch): `/me/dev/NEOLYXOS/demo-video/NeolyxOS_pitch_demo.mp4`.
Raw take, serial logs and the scripts used to record and cut it are in the same folder
(`take_start.sh`, `nav.py`, `recorder.py`, `edit.py`, `neolyx_spec.json`).

## What works

- Clean build of kernel, desktop and all userland test apps in 52 s (6 warnings, no errors).
- Power-on to the first-run setup screen in about 8 s.
- First-run setup: all 8 steps (language, region and keyboard, accessibility, network, account, Ketivee ID,
  privacy, look), field validation and the password strength meter, settings saved to
  `/System/Config`, home folders created under `/Users/<account>`.
- Desktop: menu bar, clock widget, dock with magnification and tooltips, window open/close/raise.
- Files (Path): browsing the home folders, empty-folder state.
- Notes: typing, Ctrl+S saves to `Documents/Notes/<title>.txt`.
- Settings: About This System, Wallpaper, Appearance. Switching Light and Dark applies live to the whole desktop.
- Shell: `help`, `info system`, `net status` (DHCP gives eth0 10.0.2.15), `ls`, `run`.
- Calculator (REOX) launched with `run /apps/Calculator` runs as its own process and computes correctly.
- Anveshan search bar finds apps and settings.

## What is broken, most severe first

### 1. Critical: AHCI command timeout is reported as success (can freeze the whole OS)

`kernel/src/drivers/ahci.c`, `ahci_issue_command()`: when the completion wait runs out (`timeout` reaches 0 while
`port->ci` still has the slot bit set) the function falls through to `return 0`. The caller then uses a buffer
the disk never filled. The timeouts are loop counts (`1000000` × `pause`), not time, so a slow or busy disk
times out quickly.

Seen once in three setup runs: the OS froze at "Saving your preferences" right after
`[RELAY] user set` while it created the home folder. Mouse and keyboard stopped responding and the serial log
went silent. `info registers` showed CPU 0 in ring 0, looping at `0x138a44`/`0x1387dc`, which
`addr2line -e kernel/kernel.elf` resolves to `ahci_issue_command`. The trigger was QEMU being slow to answer
(the screen recorder held QEMU's main loop for 75 ms per PNG screenshot); real disks under load can do the same.

Suggested change: return an error when `port->ci & (1 << slot)` is still set after the wait; base both waits on
the PIT clock (for example 5 s) instead of loop counts; on timeout, reset the port (clear `ST`, wait for `CR`,
COMRESET) and let the FAT/VFS layer fail the operation instead of looping. Also, `cmd_tables[port_num]` is one
table per port while slots come from `ahci_find_slot()`: two commands in flight on one port would share a
table, so either issue one command at a time per port with a lock, or keep one table per slot.

### 2. High (security): `SYS_INFO` copies uninitialised kernel stack to userspace

`kernel/src/core/syscall.c`, `sys_info_impl()`: `sysinfo_t info;` is not zeroed, and `sc_strcpy()` (line 60)
never writes the terminating NUL. Every unused byte of `os_name`, `os_version` and `arch` is leftover kernel
stack, and the whole struct is copied to the caller. Visible in Settings > About This System, where Kernel
sometimes reads `1.0.0????`.

Suggested change: `sysinfo_t info = {0};` and make `sc_strcpy` always write `dst[i] = '\0'`. Check the other
three `sc_strcpy` callers.

### 3. High: first-run setup cannot create the account

`[SETUP] account create: accounts service unavailable (unsupported)`. Setup shows a warning icon and
"Not available yet" on "Creating your account", and the summary says
"this build has no account service yet, so no password was set". The password typed during setup is thrown
away, `whoami` prints `user` and the shell prompt is `user@neolyx`. On a pitch this is the first thing a viewer
reads after typing a password.

Suggested change: implement the accounts service (store the account and a salted password hash under
`/System/Config`, set the session user) or, until then, skip the password fields and show
"Your account will be created when ..." on the account page instead of a warning after the fact.

### 4. High: the system runs on one CPU

QEMU starts 8 CPUs; Settings reports the processor's 8 cores, but `info system` shows `CPUs 1`.
`sys_info_impl()` hard-codes `info.num_cpus = 1`, and the application processors are not started.
Suggested change: start the APs (INIT-SIPI-SIPI from the BSP, per-CPU GDT/TSS/stack) and report the number online;
until then, report the real count of running CPUs, not a constant.

### 5. High (demo): six of the ten dock apps are empty placeholders

Browser, Messages, Photos, Music, Mail and Trash open a window that says "Nothing to show yet". Only Files,
Notes, Settings and Shell do something. The demo video avoids them.
Suggested change: before showing the OS to anyone, take the placeholders out of the default dock
(or hide them behind a "Coming soon" badge), and put Calculator there, since it works. Wiring the dock's Browser
icon to Zepra would be the strongest single addition.

### 6. Medium: `tasks` (and `ps`/`top`) are not supported

`tasks: not supported by this kernel` (`[NXPROC] unsupported ... process list (proposed proc.list)`), and
`num_processes` is hard-coded to 1. `help` still lists `tasks` and `kill`. Suggested change: add the
`proc.list` syscall, or drop the commands from `help` until it exists.

### 7. Medium: setup says "Network: Not connected" on wired Ethernet

The summary page only looks at a joined Wi-Fi network (`desktop/shell/views/setup_pages.c:728`,
`g_setup.net_joined`), so Ethernet with a DHCP lease (eth0 10.0.2.15, shown by `net status`) reads
"Not connected". Suggested change: ask `nxnet` for any interface that is up with an address and show
"Ethernet" when that is the one in use.

### 8. Medium: home folder paths are wrong in Files and on the desktop

`desktop/apps/Path.app/main.c:472` hard-codes the sidebar to `/Users`, `/Users/Desktop` and `/Users/Documents`
instead of `/Users/<account>/...`. Home opens the list of users, and the desktop keeps looking up
`/Users/Desktop` every few seconds (`[RELAY] list failed path=/Users/Desktop err=-2`, 44 failed lookups in 4
minutes, each printing 10 lines of `VFS_RESOLVE` to serial). Suggested change: build these paths from the
session user's home, and stop the debug `VFS_*` logging in normal builds.

### 9. Medium: the boot partition is the root folder

`ls /` shows `efi/`, `kernel.bin`, `INSTALLED.MRK` and `NvVars` (UEFI variable store) next to `apps/`,
`System/` and `Users/`. Any program can overwrite `kernel.bin`. Suggested change: mount the ESP at
`/System/Boot` (read-only for users) and keep `/` for the system volume.

### 10. Medium: the documented build does not work

- `README.md` says `make clean && make all`. The top-level `Makefile` builds a 32-bit `kernel/main.c` with
  `i386-elf-gcc` from `bootloader/boot.asm`, which does not exist. The working path is `build_all.sh`, then
  `rebuild_image.sh`, then `boot_test.sh`.
- `boot/Makefile` fails with binutils 2.46 and gnu-efi 4.0.0: `objcopy: bootloader.so: file format not
  recognized`. `objdump -f` reads the same file fine, and the error stays the same with `-I elf64-x86-64`
  and with `--target=pei-x86-64 --subsystem=10`, so this objcopy refuses to turn this shared object into a
  PE image at all. `build_all.sh` only warns and the image keeps the committed `boot/BOOTX64.EFI`, so the
  bootloader in every image is whatever was last committed. Not fixed here; options are pinning an older
  binutils in the build, building the loader with `clang -target x86_64-unknown-windows` and `lld-link
  /subsystem:efi_application`, or following gnu-efi 4's current build rules.
- `make clean` in `boot/` deletes the committed `boot/BOOTX64.EFI`, so after a failed rebuild the image has
  no bootloader. Either stop tracking the binary or have `clean` leave it.
- Build outputs are tracked: every build modifies the committed `desktop/bin/neolyx-desktop`, and
  `tests/userland/nxgpudemo/nxgpudemo` is not in `.gitignore`. Untrack them and ignore them.
- On a fresh clone `build_all.sh` ends with "mcopy failed - run ./rebuild_image.sh" because `neolyx.img` is
  gitignored. It should call `rebuild_image.sh` itself when the image is missing.

Suggested change: point the README at `./build_all.sh && ./rebuild_image.sh && ./boot_test.sh`, delete or
fix the top-level `Makefile`, and fix the `objcopy` target.

### 11. Low: keyboard input lags

Keys sent at about 8 per second showed up in text fields up to about a second late (much worse while QEMU was
busy). No keys were lost. Worth timing on real hardware; if it reproduces, read all queued key events every
frame instead of one.

### 12. Low: small UI issues

- Ctrl+A in a text field types `a` instead of selecting all (setup account name became `alexmorganaalex`).
- Clock widget cuts the date: "Wednesday, 2 Decem…". Use a short date ("Wed 2 Dec") or a wider widget.
- The mouse cursor starts in the middle of the welcome screen, on top of "Welcome to NeolyxOS".
- Privacy step: the hovered row's grey background makes its grey text hard to read.
- Files is called "Files" in the dock tooltip and "Path" in its window title and menu bar.
- Settings > Appearance: accent colours are saved but "The desktop keeps its Saffron accent until NXUI can
  apply another one".
- Calculator uses a different look from the rest of the system (flat grey and orange, black display, an empty
  key in the bottom-right corner), and several keys stay highlighted after being pressed.
- Shell `help` wraps lines so the next line starts with a comma (", ps, top, exec").
- Search: "sett" also lists Notes and Photos.
- New windows all open at the same place and cover the clock widget.
- Audio drivers fail to initialise under QEMU (no audio device was attached, so audio was not tested).

## Not tested

Installation to the second disk, Ketivee ID sign-in, Wi-Fi, audio, real hardware, the App Store, `nxpkg`.
