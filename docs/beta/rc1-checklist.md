# RC1 checklist

What must be true before an image is called RC1. **Checked 2026-12-22**
against `main` at 057d868 (PR #94); #95 to #103 were merged later that evening. The
tests ran on 1381f85, one merge earlier (#94 changes `sdk/libc` only). Evidence is in
`report/2026-12-22-regression.md`. Anything marked "not verified" was not
checked. Whoever finishes an item updates its row in the same pull request.

**Today: RC1 is not ready.** Every test that can be run today passes, at
1 CPU and 1 GiB as well as at 2 CPUs and 4 GiB. What is missing is a
regression run on the work merged since (item 14), a bug that freezes the desktop
(item 8), a loader built from source (item 16), owner decisions (section 2) and the
release steps themselves (items 19 and 20). Items 21 to 24 were added when
the owner chose the fuller beta on 2026-12-22.

States: **Met**, **Open** (work left), **Owner** (waits for an owner
decision), **Unknown** (not verified).

## 1. Must be true for RC1

| # | Item | State | Evidence | Who |
|---|------|-------|----------|-----|
| 1 | Feature freeze declared; only bug fixes merged after it | Open, due 2027-01-31 | No freeze is recorded; the feature work in items 21 to 24 is not on `main` | Owner |
| 2 | Registry check, host tests and `--werror` build pass on the RC1 commit | Met on 1381f85 | 38 host tests passed, 0 failed; one more, `nxcrypto_ct_test` (constant-time check), was skipped because valgrind is not installed. CI on `main` passed 2026-12-07 | S10 |
| 3 | Regression passes with 1 CPU and 1 GiB (`low`) | Met on 1381f85 | First recorded low-end result: 19 test programs passed, desktop up in 4 s, 1.9% of the CPU while idle, 9 MiB not returned afterwards with one window still open; survived memory pressure | S10 |
| 4 | Regression passes with 2 CPUs and 4 GiB (`normal`) | Met on 1381f85 | 18 test programs passed, including the HTTPS checks against a local server | S10 |
| 5 | Setup creates the account and it survives a reboot | Met on 1381f85 | `scripts/qemu_setup_test.sh` at 1 CPU and 1 GiB: 12 of 12 checks passed | Accounts |
| 6 | Shut Down and Restart keep files and end the machine | Met in QEMU on 1381f85 | `scripts/qemu_power_test.sh`: 7 of 7 checks passed. Not tried on real hardware | S9 |
| 7 | The lock screen and sign-in check the password | Merged, regression not run yet (item 14) | #97: boot sign-in and lock screen, `docs/desktop/lock-screen.md`. Tested in QEMU by its author before the merge | Accounts |
| 8 | Saving a file does not freeze the desktop | **Open, being fixed** (since 2026-12-22) | `fat_alloc_cluster` (`kernel/src/fs/fat.c`) reads the disk once for each cluster it examines, with interrupts off. The Terminal session measured 8 KB of a 111 KB file in about 25 s on 2026-12-22, with the desktop frozen (ops #604). #100 since reads each FAT sector once per search and remembers where free space starts; not measured again | S9 |
| 9 | A power cut during an app install leaves the old or the new app | Merged, regression not run yet (item 14) | #98: files are flushed before the final rename; `install_powercut_test` and simulated cuts in QEMU, before the merge | S7 |
| 10 | Task Manager lists and ends processes | Merged, regression not run yet (item 14) | #100: `proc.*` registered, Task Manager uses it. No app reacts to the quit request yet, so End Task takes 3 s and unsaved work is lost | S3 |
| 11 | The Terminal has basic file commands | Merged, regression not run yet (item 14) | #102: `ls cat cp mv rm mkdir rmdir` in `/bin` | S5 |
| 12 | HTTPS checks servers against root certificates on the image | Merged, regression not run yet (item 14) | #95: the Mozilla list ships on the image. No revocation checks; the list changes only with a new image | S6 |
| 13 | Apps cannot read or draw over the whole screen or take global input | Merged, regression not run yet (item 14) | #96 and #101. `cursor.set` moved in #103 and got the same check in the merge, covered by `cursor_image_test`; `sectest` has not been run in QEMU on the merged code | S1 |
| 14 | The regression passes again after those pull requests are merged | Open | #95 to #103 were merged on 2026-12-22 after the runs above. They change the kernel, the desktop and the FAT driver, so those results do not cover them | S10 |
| 15 | A power cut while a file is being written cannot damage other files | Open, nobody assigned | After a cut, a half-written file can share disk space with a new one on FAT (ops #608, found by reading the code, not reproduced) | S9 |
| 16 | The image contains a loader built from the RC1 source | Open | `boot/` does not build on this machine (section 3). The committed `BOOTX64.EFI` dates from 2026-11-01 and `boot/main.c` changed on 2026-11-30 (#74), so locally built images carry an older loader. CI builds it from source on Ubuntu 24.04, but its image leaves out `cxxhello` | S9, S10 |
| 17 | Nothing in the image or the public repository breaks a font or software licence | Owner | See decisions 8 and 9 | Owner |
| 18 | The app signing key has a backup | Owner | Ops #218, overdue since 2026-12-16: one copy exists. If it is lost, no app update can be signed with the key the image trusts | Owner |
| 19 | RC1 is tagged, with the image, its SHA-256 and release notes | Open | No git tag, GitHub release or written release procedure exists | S10 |
| 20 | The known limits (section 3) are in the release notes | Open | Release notes not written | S10 |
| 21 | The store client and Store app work | Open | Not on `main`; proposal in #99, waiting for decision 11 | S7 |
| 22 | Settings runs as its own process | Open | Still inside the desktop process on `main` | S2 |
| 23 | RAM above 4 GB is safe to use | Open | Waiting for decision 3 (D7) | S9 |
| 24 | The loader builds without gnu-efi | Open | `boot/Makefile` still links gnu-efi; waiting for decision 4 (D8) | S9 |

## 2. Owner decisions still open

| # | Decision | What it blocks | If there is no answer by the freeze |
|---|----------|----------------|-------------------------------------|
| 1 | Milestone dates and scope: **decided 2026-12-22**, option B in `docs/beta/workstreams.md` (freeze 2027-01-31, RC1 2027-02-14, RC2 2027-02-21, beta 2027-02-25) | Nothing now | Answered |
| 2 | Display security: **decided 2026-12-22** for Part A, cursor shapes and text clipboard; translucent windows wait until after the beta. #96 and #101 are merged | Nothing now | Answered |
| 3 | D7: RAM above 4 GB (`docs/kernel/proposals/beta-memory-layout.md`) | Safe use of machines with more than about 3 GB. The page allocator can hand out memory the kernel has not mapped, and the kernel then stops | In scope for this beta, so the freeze slips or the owner drops it and the beta states a memory limit |
| 4 | D8: loader without gnu-efi (`docs/kernel/proposals/beta-loader-without-gnu-efi.md`) | The from-scratch rule, and building the loader on this machine | In scope for this beta, so the freeze slips or the owner drops it and RC1 uses the gnu-efi loader built by CI |
| 5 | USB keyboard, mouse and boot stick (S8, paused; due about 2026-12-01) | Use on PCs without PS/2 input, and starting from a stick with a working disk | The beta is for VMs only |
| 6 | Who may read files under `/System` (SIP read policy, ops #184) | Today any app can read them, except `/System/Security` | The beta ships that way and must say so |
| 7 | Where the signing key backup goes (ops #218) | Item 18 | The key stays a single copy |
| 8 | Fonts in the public repository (ops #600): 144 of 256 files in `desktop/apps/FontManager.app/resources/fonts` carry Microsoft's "any other use is prohibited" terms, and 87 others name Bitstream. `config/image-apps.list` does not put them on the image | Item 17. Removing them from git history rewrites the public branch, so it needs the owner's word | They stay public |
| 9 | Licence: `LICENSE` forbids redistribution, but 392 tracked files say `SPDX-License-Identifier: MIT` | Item 17, and what beta users may do with the image | The two texts contradict each other |
| 10 | A damaged account file locks the user out for good (#97). Its author recommends keeping that for the beta, because any way back in is also a way around the password | Nothing | It ships that way and must be in the beta notes |
| 11 | Store client: 10 decisions (#99, section 11) | The store client and Store app, which are in scope for this beta | The freeze slips, or the owner drops the store |
| 12 | New system call for the hardware cursor (#103) | Nothing; it is off by default | Answered: #103 was merged on 2026-12-22 |

## 3. Known limits to state in the beta notes

- **VMs only.** Every boot, shutdown and restart result is from QEMU with
  OVMF. NeolyxOS has not been verified on real hardware.
- **Input is PS/2 only.** There is no USB keyboard, mouse or storage driver.
- **One CPU is used**, whatever the machine has. `info` always reports 1.
- **Memory above 4 GB** is not safe to use until D7 is done.
- **No memory protection hardening**: no NX, SMEP, SMAP or ASLR on
  2026-11-30 (`docs/security/weak-points-2026-11-30.md`, item 1; not checked
  again).
- **If the desktop crashes, the screen is gone until a restart** (same
  document, item 4; not checked again).
- **One account**, and its password cannot be changed.
- **An older signed package can replace a newer app** (found in #99).
- **No store**, no app removal, no signing key rotation or revocation.
- **No sound for apps**, no IPv6, TLS 1.3 only.
- **Setup says "Not connected" on wired networks**, because it only looks at
  Wi-Fi (`setup_pages.c:772`), and Files opens `/Users` instead of the user's
  own folders (`Path.app/main.c:472`).
- **Secure Boot must be off**: the loader is not signed.
- **The loader does not build on this machine.** With binutils 2.46, `objcopy`
  stops with "file format not recognized" and `build_all.sh` falls back to
  the committed `boot/BOOTX64.EFI`. A failed `make` in `boot/` deletes that
  file: afterwards always run `git checkout -- boot/BOOTX64.EFI`.

## 4. How to check a candidate

1. `./build_all.sh --werror && ./rebuild_image.sh`, then make sure the loader
   came from source (item 16).
2. `scripts/regression.sh` (profiles `low` and `normal`).
3. `scripts/qemu_setup_test.sh` and `scripts/qemu_power_test.sh`.
4. Save the result under `report/` and update this file.

Run one VM at a time. `qemu_run.sh` waits up to 15 minutes for other VMs to
finish; the setup and power scripts do not.
