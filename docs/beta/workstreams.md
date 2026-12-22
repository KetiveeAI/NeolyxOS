# NeolyxOS public beta: workstreams

**Target:** public beta before 2026-12-31 (owner's date; see "Proposed
dates" below for a refreshed schedule that needs the owner's approval).
Testing is in VMs only until about 2026-12-01 (owner decision, 2026-11-01);
no later decision about real hardware is recorded in this repository.
**Plan:** each stream owns its own folders and its own syscall block
(`docs/kernel/syscall-registry.md`). ABI changes go to the owner in batches.
**Last checked:** 2026-12-07 against `main` at fcacb0b (PR #84), the code and
`docs/STATUS.md`. Claims marked "not verified" were not checked.

Each stream edits only its own row, in the same PR as the work. `State` is
one of: Not started, In progress, Waiting on owner, Paused, Done.
`docs/tracker.html` is built from this file by `scripts/gen_tracker.py`.

## Streams

| Stream | Area | State | Merged PRs | Open PRs | Next step |
|--------|------|-------|------------|----------|-----------|
| S1 | Window server, input and display security | In progress | #44, #48, #55 | #96, #101 | Part A of `docs/desktop/proposals/display-security-and-protocol-1.1.md` (approved 2026-12-22) is in review: screen, cursor and global input for system processes only. Next, after it merges: Part B cursor shapes (B1) and text clipboard (B2), approved for the beta 2026-12-22; translucent content (B3) is deferred until after the beta |
| S2 | Built-in apps out of the desktop process | In progress | #68 (Calculator), #69 (Files, protocol 1.1 shell open), #83 (Settings expanded, still in the desktop) | #92 (Text Editor and Task Manager) | Settings as its own process; then fonts loaded from disk. Task Manager lists and closes app windows through window protocol 1.2 and lists and ends processes through proc.list/info/kill (S3); 6 of the 10 old dock apps were empty placeholders and are no longer pinned |
| S3 | Kernel process, file and terminal syscalls | In progress | #49, #58, #86, #88 | ftruncate, statfs, uname, sys.stats, proc.* (#100) | Every S3 number is registered and Task Manager uses proc.*; still to do before the FILEIO flag: `exec` environment and argument limits (section 4.4) and `obj.wait` on fds (4.5); nxlibc wrappers for 28, 37 and 51 to 56 |
| S4 | nxlibc, the NeolyxOS C library | In progress | | #86 | malloc serves blocks of 256 KB or more from mmap (#86), so programs are no longer capped at the 64 MB brk heap |
| S5 | Shell, commands and Terminal | In progress | | Shell in Terminal (PTY) | `/bin/nxsh` runs in each Terminal tab on a PTY, with file commands (`ls cat cp mv rm mkdir rmdir`), line editing and session history (in review); next: large file writes freeze the machine (FAT free-cluster search, kernel), then tab completion and wildcards |
| S6 | Crypto, TLS 1.3 and HTTP | In progress | #52, #54, #56, #57, #62, #64, #65, #66, #93 (nxhttp) | root store on the image (D5) | Update channel for the shipped roots; revocation checks |
| S7 | Signed packages and app store | In progress | #89 | installs survive a power cut | Store client: owner decisions in `docs/desktop/proposals/store-client.md` (separate PR), then the code |
| S8 | USB input and storage | Paused | | | Owner decision was due around 2026-12-01; none is recorded in the repository |
| S9 | Platform and boot | In progress | #50 | #87 | RAM above 4 GB, from-scratch loader; shutdown and flush in review |
| S10 | Release, CI and integration | In progress | #51, #59, #60, #66 | | Fix the flaky wintest crash check (ops #29, this refresh's PR); record a low-end VM run (`scripts/regression.sh`, profile `low`) |
| N | Networking | Waiting on owner | #43, #45, #46, #47, #79, #80 | | Beta ABI networking calls are merged and registered (#79: `sock.poll`, `net.resolve`, `random.get`); owner review of the network stack design (#80) |

## What the beta still needs

| Gap | Stream | State |
|-----|--------|-------|
| C library (stdio, stdlib, string, time) | S4 | In progress (2026-12-07) |
| mmap, fstat, dup, pipe, spawn with argv/envp/fds | S3 | In progress: all calls are registered; `exec` environment and `obj.wait` on fds left |
| Userspace shell in Terminal (PTY) | S3, S5 | In progress (shell on a PTY merged; file commands, line editing and history in review) |
| HTTPS (crypto, TLS 1.3, HTTP client) | S6 | In progress: TLS 1.3 client merged; HTTP/1.1 client `lib/nxhttp` merged (#93); the Mozilla root list ships on the image (D5 decided 2026-12-22, `config/root-store/`) |
| Signed packages, real store client, Store app | S7 | In progress (signed packages and installing; no store yet) |
| Apps outside the desktop process (Files, Settings, Text Editor, Calculator, Task Manager) | S2 | In progress (Calculator, Files, Text Editor, Task Manager; Settings left) |
| Only the window server may touch the screen and global input | S1 | Done in review (2026-12-22): framebuffer mapped for the kernel only, `fb.*`, `cursor.set`, `input.*` and `nxgame.*` refused for apps; `sectest` in QEMU on GOP and virtio-gpu |
| CI on every PR and a QEMU boot smoke test | S10 | Done (#60); the wintest crash check was flaky (ops #29) |
| Low-end VM performance runs (1 CPU, 1 GiB) | S10 | In progress: `scripts/regression.sh` has the `low` profile (#60); no recorded result (not verified) |
| RAM above 4 GB | S9 | Waiting on owner (decision D7, `docs/kernel/proposals/beta-memory-layout.md`) |
| Bootloader without gnu-efi (from-scratch rule) | S9 | Waiting on owner (decision D8, `docs/kernel/proposals/beta-loader-without-gnu-efi.md`); `boot/Makefile` still links gnu-efi |
| Shutdown powers off and flushes files | S9 | Done in QEMU (`scripts/qemu_power_test.sh`); not tried on real hardware |
| AHCI command timeout is reported as success (report 2026-12-02, item 1) | S9 | Done in review (2026-12-07): a timeout, error interrupt or ERR/DF status returns an error, is logged and resets the port; FAT, NXFS and the file syscalls return `-EIO`; ATA and NVMe fixed the same way. `ahci_cmd_test`, QEMU fault-injection run |
| `SYS_INFO` copies uninitialised kernel stack to user space (report 2026-12-02, item 2) | S3 | Done in review (2026-12-07): `sysinfo_t` zeroed and strings terminated; same leak fixed in `fb.info`, `fb.map` and `nxgame.get_buffer` |
| First-run Setup cannot create the account (report 2026-12-02, item 3) | S2 | In review: PR #91 merged (account store with PBKDF2 hashes in `/System/Security`, SIP SECRET rule, Try Again on failure). The password check at sign-in and the lock screen is PR #97 (QEMU-verified 2026-12-22, `docs/desktop/lock-screen.md`). Waiting on owner: whether a damaged account file gets a recovery path (today it stays locked) |
| USB keyboard, mouse and boot stick | S8 | Paused |
| License text matches file headers | Owner | Waiting on owner (not verified) |

## Milestones

The dates are the owner's (set 2026-11-01). States checked 2026-12-07.

| Date | Milestone | State |
|------|-----------|-------|
| 2026-11-06 | Registry merged, CI on, Beta ABI batch sent to the owner | Done 2026-11-08: registry #51 (2026-11-01), CI #60 and ABI batch proposals #63 (2026-11-08) |
| 2026-11-15 | M1: libc core in use, crypto vectors pass, first apps out of process | Done 2026-11-10: nxlibc #61, Wycheproof vectors #57, Calculator #68 and Files #69 |
| 2026-11-29 | M2 (alpha): shell in Terminal, HTTPS fetch, signed install from a local file | Missed: HTTPS in QEMU merged (#79, 2026-11-30); shell and signed install in progress since 2026-12-07 |
| 2026-12-06 | Feature freeze | Missed: features still landing (#83, #84 on 2026-12-07) |
| 2026-12-20 | RC1 image | Not started |
| 2026-12-27 | RC2 image, owner go/no-go | Not started |
| before 2026-12-31 | Public beta | Not started |

## Proposed dates (needs owner approval)

Proposed 2026-12-07 by the plan refresh; nothing above changes until the
owner approves. They assume the four streams started 2026-12-07 (S3/S4 mmap,
S5 shell, S7 package install, S9 shutdown) merge within a week, and that the
AHCI timeout and `SYS_INFO` fixes go in before the freeze. If M2 is not met
by 2026-12-14, the fallback column applies.

| Milestone | Owner's date | Proposed | Fallback if M2 slips |
|-----------|--------------|----------|----------------------|
| M2 (alpha): shell in Terminal, HTTPS fetch, signed install from a local file, power-off with flush | 2026-11-29 | 2026-12-14 | 2026-12-21 |
| Feature freeze (bug fixes only after this) | 2026-12-06 | 2026-12-18 | 2027-01-04 |
| RC1 image | 2026-12-20 | 2026-12-22 | 2027-01-08 |
| RC2 image, owner go/no-go | 2026-12-27 | 2026-12-29 | 2027-01-13 |
| Public beta | before 2026-12-31 | 2026-12-31 | 2027-01-15 |
