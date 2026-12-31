# NeolyxOS public beta: workstreams

**Target:** public beta on 2027-02-25 (owner's decision, 2026-12-22; it
replaces "before 2026-12-31"). See "Scope and dates" below.
Testing is in VMs only until about 2026-12-01 (owner decision, 2026-11-01);
no later decision about real hardware is recorded in this repository.
**Plan:** each stream owns its own folders and its own syscall block
(`docs/kernel/syscall-registry.md`). ABI changes go to the owner in batches.
**Last checked:** 2026-12-24 against `main` at 44b100e (PR #163): the merged
pull requests, the code and the tests in `report/2026-12-24-release-trial.md`.
Claims marked "not verified" were not checked. What RC1 needs, item by item: `docs/beta/rc1-checklist.md`.

Each stream edits only its own row, in the same PR as the work. `State` is
one of: Not started, In progress, Waiting on owner, Paused, Done.
`docs/tracker.html` is built from this file by `scripts/gen_tracker.py`.

## Streams

| Stream | Area | State | Merged PRs | Open PRs | Next step |
|--------|------|-------|------------|----------|-----------|
| S1 | Window server, input and display security | In progress | #44, #48, #55, #96, #101, #103, #109, #130, #146, #149 | | Part A of `docs/desktop/proposals/display-security-and-protocol-1.1.md` is merged (#96, #101): screen, cursor and global input for system processes only. Cursor shapes (B1) and the text clipboard (B2), approved 2026-12-22, are merged as window protocol 1.3 (#109) and used by Notes and Terminal. Pointer moves inside an app window no longer redraw the whole screen (#130). The desktop starts again after a crash (#149, #155, #156, #159). Translucent content (B3) is deferred until after the beta |
| S2 | Built-in apps out of the desktop process | In progress | #68 (Calculator), #69 (Files, protocol 1.1 shell open), #83 (Settings expanded, still in the desktop), #91 (Setup creates the account), #92 (Text Editor and Task Manager), #120 (Settings), #124 (Dock checks which program owns a window) | | Fonts loaded from disk. Task Manager lists and closes app windows through window protocol 1.2 and lists and ends processes through proc.list/info/kill (#100); 6 of the 10 old dock apps were empty placeholders and are no longer pinned |
| S3 | Kernel process, file and terminal syscalls | In progress | #49, #58, #86, #88, #100, #107 | | Every S3 number is registered and Task Manager uses proc.*; still to do before the FILEIO flag: `exec` environment and argument limits (section 4.4) and `obj.wait` on fds (4.5) |
| S4 | nxlibc, the NeolyxOS C library | In progress | #61, #67, #86, #94 | | malloc serves blocks of 256 KB or more from mmap (#86), so programs are no longer capped at the 64 MB brk heap |
| S5 | Shell, commands and Terminal | In progress | #88, #102 | | `/bin/nxsh` runs in each Terminal tab on a PTY, with file commands (`ls cat cp mv rm mkdir rmdir`), line editing and session history; files of 1 MB can be written and copied without freezing the desktop; next: tab completion and wildcards |
| S6 | Crypto, TLS 1.3 and HTTP | In progress | #52, #54, #56, #57, #62, #64, #65, #66, #79, #93 (`lib/nxhttp`), #95 (root certificates on the image) | | Update channel for the shipped roots; revocation checks |
| S7 | Signed packages and app store | Waiting on owner | #78, #89, #98 (installs survive a power cut), #99 (store proposal), #122, #123, #125, #127, #128, #129 (store client and Store app) | | The store client is merged: older versions are refused, key list and catalogue, key states, removing an app, the download program and the Store app, with a test of the whole way. Left for the owner: keys, server, weekly signing (`docs/beta/store-setup.md`), and whether the desktop gets a request to start an installed app, for an Open button |
| S8 | USB input and storage | Paused | | | Owner decision was due around 2026-12-01; none is recorded in the repository (checked again 2026-12-22) |
| S9 | Platform and boot | In progress | #50, #63, #87, #90, #106, #111, #115, #117, #118, #119, #132, #133, #135, #137, #138, #139, #144, #145, #147, #150, #151, #152, #153, #155, #156, #157, #158, #159, #160, #161, #162 | #164 | RAM above 4 GB (#137) and the loader without gnu-efi (#117, #118, #119) are done. Files no longer share disk space after a power cut (#115). The F2 boot menu reaches NeolyxOS Rescue (#132, #133, #139), shows nothing personal without the password (#135) and has Erase and Start Over (#138). NXFS has its known bugs fixed (#144) and disk format 2 (#150). The installer is in the beta since 2026-12-24 and merged (#151, #152, #153, #157): a second disk, with NXFS as the system disk. The desktop starts again after a crash (#149, #155, #156, #159). Next: the regression and power-cut tests on NXFS |
| S10 | Release, CI and integration | In progress | #51, #59, #60, #66, #85, #104, #108, #143, #148, #163 | | Tests fail only for a real reason (#148). Release procedure, `scripts/make_release.sh` and draft notes are written. Next: the freeze on 2027-01-31, then RC1 (`docs/beta/rc1-checklist.md`) |
| N | Networking | Waiting on owner | #43, #45, #46, #47, #79, #80 | | Beta ABI networking calls are merged and registered (#79: `sock.poll`, `net.resolve`, `random.get`); owner review of the network stack design (#80) |

## What the beta still needs

| Gap | Stream | State |
|-----|--------|-------|
| C library (stdio, stdlib, string, time) | S4 | In progress: merged (#61, #67, large blocks on mmap #86, `remove()` fixed #94) |
| mmap, fstat, dup, pipe, spawn with argv/envp/fds | S3 | In progress: all calls are registered (#58, #86, #88, #100); `exec` environment and `obj.wait` on fds left |
| Userspace shell in Terminal (PTY) | S3, S5 | Done (#88); file commands, line editing and history (#102) |
| HTTPS (crypto, TLS 1.3, HTTP client) | S6 | In progress: TLS 1.3 client and HTTP/1.1 client `lib/nxhttp` merged (#93); the Mozilla root list ships on the image (#95, `config/root-store/`); no revocation checks |
| Signed packages, real store client, Store app | S7 | Built (#89, #98, #122, #123, #125, #127, #128, #129). Not open: the owner has to make the keys and the server (`docs/beta/store-setup.md`) |
| Apps outside the desktop process (Files, Settings, Text Editor, Calculator, Task Manager) | S2 | Done (#68, #69, #92, #120) |
| Only the window server may touch the screen and global input | S1 | Done (#96, #101): framebuffer mapped for the kernel only, `fb.*`, `cursor.*`, `input.*` and `nxgame.*` refused for apps; `sectest` passes in QEMU on c358312 with GOP; on virtio-gpu it was last run before the merge with #103 |
| CI on every PR and a QEMU boot smoke test | S10 | Done (#60); flaky wintest crash check rewritten in #85 (ops #29) |
| Low-end VM performance runs (1 CPU, 1 GiB) | S10 | Done: first recorded result 2026-12-22, all tests passed; passed again on c358312 (`report/2026-12-22-regression-c358312.md`) |
| RAM above 4 GB | S9 | Done (#137; D7, Option A, `docs/kernel/proposals/beta-memory-layout.md`). Tested in QEMU with up to 8 GB; 16 GB, 64 GB and real hardware were not tried |
| Bootloader without gnu-efi (from-scratch rule) | S9 | Done: own UEFI headers, library and `tools/elf2pe` (#117, #118, #119; design D8, `docs/kernel/proposals/beta-loader-without-gnu-efi.md`). Tested in QEMU only |
| Shutdown powers off and flushes files | S9 | Done in QEMU (`scripts/qemu_power_test.sh`); not tried on real hardware |
| AHCI command timeout is reported as success (report 2026-12-02, item 1) | S9 | Done (#90): a timeout, error interrupt or ERR/DF status returns an error, is logged and resets the port; FAT, NXFS and the file syscalls return `-EIO`; ATA and NVMe fixed the same way. `ahci_cmd_test`, QEMU fault-injection run |
| `SYS_INFO` copies uninitialised kernel stack to user space (report 2026-12-02, item 2) | S3 | Done (#90): `sysinfo_t` zeroed and strings terminated; same leak fixed in `fb.info`, `fb.map` and `nxgame.get_buffer` |
| First-run Setup cannot create the account (report 2026-12-02, item 3) | S2 | Done (#91): with PBKDF2 hashes in `/System/Security`, SIP SECRET rule, Try Again on failure; QEMU-verified 2026-12-07 |
| The lock screen and sign-in check the password | Accounts | Done (#97, `docs/desktop/lock-screen.md`). A damaged account file is recovered (#113) from a backup copy that still needs the password; with both copies bad it stays locked |
| A way out for a forgotten password | S9 | Done (#138): Erase and Start Over in NeolyxOS Rescue |
| Installing to another disk, with NXFS as the system disk | S9 | Merged (#151, #152, #153, #157); in the beta by the owner's decision of 2026-12-24. The regression and the power-cut tests on NXFS pass in QEMU (items 30 and 31 of `docs/beta/rc1-checklist.md`). Left: torn folder blocks on drives without whole 4 KB writes (ops #815), real hardware |
| The desktop comes back after a crash | S9 | Done (#149, #155, #156, #159), locked and with all apps closed. A hang is not noticed yet |
| Memory protection (NX, SMEP, SMAP, stack guards) | S9 | Plan (#154) and step 1 (#160) merged; nothing is turned on yet |
| Fair CPU shares at 1 CPU | S3 | Done (ops #742): an app keeps the rest of a turn that the desktop or the network thread cuts short; 3.5 to 3.9 to 1 in 48 rounds, before 2.9 to 7.6 |
| Release procedure and release notes | S10 | Written; the notes are a draft (`docs/release/`) |
| Writing more than a few KB to the system disk freezes the desktop (FAT cluster search; ops #604) | S9 | Done (#100; #106 reports disk errors and adds tests): bigwrite writes, reads back and deletes 300 KB twice in 2 s at 1 CPU and 1 GiB. Reads and writes no longer walk the file from its start on every call (ops #613): writing or copying 1 MB in the Terminal takes about a second |
| USB keyboard, mouse and boot stick | S8 | Paused |
| License text matches file headers | Owner | Waiting on owner: they do not match. Almost 500 tracked files say `SPDX-License-Identifier: MIT`; `LICENSE` forbids redistribution |
| Fonts that may not be redistributed are in the public repository | Owner | Waiting on owner (ops #600): 144 of the 256 files in `desktop/apps/FontManager.app/resources/fonts` carry Microsoft's "any other use is prohibited" terms |

## Milestones

The dates up to 2026-12-06 are the owner's of 2026-11-01. The owner set the
later ones on 2026-12-22. States checked 2026-12-24.

| Date | Milestone | State |
|------|-----------|-------|
| 2026-11-06 | Registry merged, CI on, Beta ABI batch sent to the owner | Done 2026-11-08: registry #51 (2026-11-01), CI #60 and ABI batch proposals #63 (2026-11-08) |
| 2026-11-15 | M1: libc core in use, crypto vectors pass, first apps out of process | Done 2026-11-10: nxlibc #61, Wycheproof vectors #57, Calculator #68 and Files #69 |
| 2026-11-29 | M2 (alpha): shell in Terminal, HTTPS fetch, signed install from a local file | Done 2026-12-07, 8 days late: HTTPS #79 and #93, shell #88, signed install #89 |
| 2026-12-06 | Feature freeze (first date) | Missed: not declared; moved to 2027-01-31 |
| 2026-12-28 | Owner decisions in `docs/beta/rc1-checklist.md` | In progress: dates, scope, D7, D8, the store, the damaged account file and the installer (in the beta) are decided; the rest are open |
| 2027-01-31 | Feature freeze (bug fixes only after this) | Not started; was 2026-12-06 |
| 2027-02-14 | RC1 image | Not started; was 2026-12-20 |
| 2027-02-21 | RC2 image, owner go/no-go | Not started; was 2026-12-27 |
| 2027-02-25 | Public beta | Not started; was "before 2026-12-31" |

## Scope and dates

**Decided by the owner on 2026-12-22:** the fuller beta ("option B"), on
2027-02-25. A smaller beta without the store on 2027-01-28 ("option A") was the
alternative.

The beta waits for:

- the store client and Store app (S7);
- Settings as its own process (S2);
- RAM above 4 GB (D7) and a loader without gnu-efi (D8), both S9.

All four are merged (checked 2026-12-24). On 2026-12-24 the owner added a fifth:

- the installer, with NXFS as the system disk (S9). This replaces "after the
  beta" from the day before. The dates stay the same; whether the freeze moves
  if the NXFS tests don't pass by 2027-01-31 is not decided.

USB (S8) is not in this beta. Cursor shapes and the text clipboard are in (#109).

The owner approved the D7 and D8 designs later on 2026-12-22, and all 10 store
decisions (#99) on 2026-12-23.

The freeze date is a planning target, not a forecast: nobody has estimated the
remaining work. The steps after it keep the owner's own spacing: freeze to RC1
14 days, RC1 to RC2 7 days, RC2 to beta 4 days. If the freeze moves, the later
dates move with it.
