# RC1 checklist

What must be true before an image is called RC1. **Checked 2026-12-22**
against `main`. The tests ran on c358312 (PR #106); #105 and #107 were merged
while they ran. Evidence is in
`report/2026-12-22-regression-c358312.md`. Anything marked "not verified" was not
checked. Whoever finishes an item updates its row in the same pull request.

**Today: RC1 is not ready.** Every test that can be run today passes, at
1 CPU and 1 GiB as well as at 2 CPUs and 4 GiB. What is missing is
a loader built from source
(item 16), owner decisions (section 2), the release steps themselves (items 19
and 20) and the work in items 21 to 24. Items 21 to 24 were added when
the owner chose the fuller beta on 2026-12-22.

States: **Met**, **Open** (work left), **Owner** (waits for an owner
decision), **Unknown** (not verified).

## 1. Must be true for RC1

| # | Item | State | Evidence | Who |
|---|------|-------|----------|-----|
| 1 | Feature freeze declared; only bug fixes merged after it | Open, due 2027-01-31 | No freeze is recorded; the feature work in items 21 to 24 is not on `main` | Owner |
| 2 | Registry check, host tests and `--werror` build pass on the RC1 commit | Met on c358312 | 47 host tests passed, 0 failed; `nxcrypto_ct_test` (constant-time check) was skipped because valgrind is not installed. On 773cd80: 53 passed, and CI on `main` passed | S10 |
| 3 | Regression passes with 1 CPU and 1 GiB (`low`) | Met on c358312 | 21 test programs passed, desktop up in 3 s, 1.3% of the CPU while idle, 9 MiB not returned afterwards with one window still open; survived memory pressure | S10 |
| 4 | Regression passes with 2 CPUs and 4 GiB (`normal`) | Met on c358312 | 20 test programs passed, including the HTTPS checks against a local server | S10 |
| 5 | Setup creates the account and it survives a reboot | Met on c358312 | `scripts/qemu_setup_test.sh` at 1 CPU and 1 GiB: all 34 checks passed, sign-in and lock screen included | Accounts |
| 6 | Shut Down and Restart keep files and end the machine | Met in QEMU on c358312 | `scripts/qemu_power_test.sh`: 7 of 7 checks passed. Not tried on real hardware | S9 |
| 7 | The lock screen and sign-in check the password | Met on c358312 | #97. `scripts/qemu_setup_test.sh`: wrong passwords refused and the right one accepted at boot and when locked, a wait after five failures, and a damaged or missing account file stays locked | Accounts |
| 8 | Saving a file does not freeze the desktop | Met on c358312 for files up to 300 KB, on the pull request for ops #613 for 1 MB | #100 and #106 (ops #604). bigwrite writes, reads back and deletes 300 KB twice in 2 s at 1 CPU and 1 GiB. 2026-12-23, ops #613: 1 MB written in 1.2 s and copied in 1.1 s in the Terminal at 2 CPUs and 2 GiB, and the pointer followed within 0.4 s | S9 |
| 9 | A power cut during an app install leaves the old or the new app | Met in QEMU on c358312 | #98. `scripts/qemu_install_powercut_test.py`: 5 of 5 cut points left a whole version 1 or 2 | S7 |
| 10 | Task Manager lists and ends processes | Met on c358312 for the system calls | #100. proctest passes at both VM sizes: listing, ending and lowering processes, and the refusals. Ending an app from the Task Manager window was not tried in this run. No app reacts to the quit request yet, so End Task takes 3 s and unsaved work is lost | S3 |
| 11 | The Terminal has basic file commands | Met on c358312 | #102. `mkdir cp mv cat ls rm rmdir` typed into a Terminal in QEMU all did what they should | S5 |
| 12 | HTTPS checks servers against root certificates on the image | Met on c358312, no public site tried | #95. tlstest loads the shipped Mozilla list (108 loaded, 4 skipped) and checks connections against a local test server with its own root. No revocation checks; the list changes only with a new image | S6 |
| 13 | Apps cannot read or draw over the whole screen or take global input | Met on c358312 with standard VGA | #96, #101 and #103. sectest: every such call is refused for an ordinary app, `cursor.set` included. Not run on virtio-gpu since the merge with #103 | S1 |
| 14 | The regression passes again after those pull requests are merged | Met on c358312 | `report/2026-12-22-regression-c358312.md`: #95 to #103 and #106 are covered. #105 and #107 were merged during the run and do not change the kernel or the desktop. It has to run again on the RC1 commit | S10 |
| 15 | A power cut while a file is being written cannot damage other files | Met in QEMU once #115 is merged | Ops #608, reproduced and fixed on FAT: `fat_powercut_test` failed before and passes now for writes, resizes, renames and moves, cut at every disk write. `scripts/qemu_install_powercut_test.py`: 5 of 5 cut points. Not tried on real hardware | S9 |
| 16 | The image contains a loader built from the RC1 source | Met on c1956c7 | `build_all.sh` now builds the loader on this machine and stops if that fails; it uses the committed `BOOTX64.EFI` only without GCC. Checked 2026-12-23 on c1956c7: the loader in the image is the file built from source, byte for byte. Check it again on the RC1 commit | S9, S10 |
| 17 | Nothing in the image or the public repository breaks a font or software licence | Owner | See decisions 8 and 9 | Owner |
| 18 | The app signing key has a backup | Owner | Ops #218, overdue since 2026-12-16: one copy exists. If it is lost, no app update can be signed with the key the image trusts | Owner |
| 19 | RC1 is tagged, with the image, its SHA-256 and release notes | Open | No git tag, GitHub release or written release procedure exists | S10 |
| 20 | The known limits (section 3) are in the release notes | Open | Release notes not written | S10 |
| 21 | The store client and Store app work | PR open | Design approved 2026-12-23 (decision 11). Built in six stacked pull requests, all up for review (#122, #123, #125, #127, #128 and the one after it); tested with throwaway keys and a local server. Then the owner opens the store: `docs/beta/store-setup.md` | S7 |
| 22 | Settings runs as its own process | Met in QEMU on 955a2c2 | #120. `/apps/Settings`, asks the desktop for each change (`docs/desktop/proposals/settings-process.md`); `scripts/qemu_settings_test.sh` (30 of 30 checks) and `settings_check_test` passed. Not tested: changing app permissions, auto-lock or the other password rules in the VM, opening it from Control Center or the network menu, real hardware | S2 |
| 23 | RAM above 4 GB is safe to use | Met in QEMU once the D7 pull request is merged | The kernel maps all RAM up to 64 GB and the allocator uses the same limit. With 8 GB on q35 and pc, a test kernel wrote and checked every free page, and the desktop runs with no free RAM left below 4 GB (q35). Guests larger than 8 GB and real hardware were not tried (`docs/kernel/proposals/beta-memory-layout.md`, section 4) | S9 |
| 24 | The loader builds without gnu-efi | Met in QEMU on c1956c7 | #117, #118 and #119. Own headers, library and `tools/elf2pe`; `make -C boot check` finds no third-party code and two builds are identical. Boots to the desktop on q35 and pc, with and without `diagnose.flg`, with the same text as the gnu-efi build except two memory addresses the firmware chooses. That comparison, `scripts/qemu_power_test.sh` and `scripts/qemu_setup_test.sh` (all checks passed) ran on the #119 branch; CI booted c1956c7 itself to the desktop on pc. Not tried on real hardware | S9 |

## 2. Owner decisions still open

| # | Decision | What it blocks | If there is no answer by the freeze |
|---|----------|----------------|-------------------------------------|
| 1 | Milestone dates and scope: **decided 2026-12-22**, option B in `docs/beta/workstreams.md` (freeze 2027-01-31, RC1 2027-02-14, RC2 2027-02-21, beta 2027-02-25) | Nothing now | Answered |
| 2 | Display security: **decided 2026-12-22** for Part A, cursor shapes and text clipboard; translucent windows wait until after the beta. #96 and #101 are merged | Nothing now | Answered |
| 3 | D7: RAM above 4 GB: **decided 2026-12-22**, Option A (`docs/kernel/proposals/beta-memory-layout.md`) | Nothing now; the work is item 23 | Answered |
| 4 | D8: loader without gnu-efi: **decided 2026-12-22**, as proposed (`docs/kernel/proposals/beta-loader-without-gnu-efi.md`) | Nothing now; built, see item 24 | Answered |
| 5 | USB keyboard, mouse and boot stick (S8, paused; due about 2026-12-01) | Use on PCs without PS/2 input, and starting from a stick with a working disk | The beta is for VMs only |
| 6 | Who may read files under `/System` (SIP read policy, ops #184) | Today any app can read them, except `/System/Security` | The beta ships that way and must say so |
| 7 | Where the signing key backup goes (ops #218) | Item 18 | The key stays a single copy |
| 8 | Fonts in the public repository (ops #600): 144 of 256 files in `desktop/apps/FontManager.app/resources/fonts` carry Microsoft's "any other use is prohibited" terms, and 87 others name Bitstream. `config/image-apps.list` does not put them on the image | Item 17. Removing them from git history rewrites the public branch, so it needs the owner's word | They stay public |
| 9 | Licence: `LICENSE` forbids redistribution, but 392 tracked files say `SPDX-License-Identifier: MIT` | Item 17, and what beta users may do with the image | The two texts contradict each other |
| 10 | A damaged account file locks the user out for good (#97). Its author recommends keeping that for the beta, because any way back in is also a way around the password | Nothing | It ships that way and must be in the beta notes |
| 11 | Store client: 10 decisions (#99, section 11): **decided 2026-12-23**, all 10 as recommended (`docs/desktop/proposals/store-client.md`) | Nothing now; the work is item 21. The public server and the real keys are still the owner's to create | Answered |
| 12 | New system call for the hardware cursor (#103) | Nothing; it is off by default | Answered: #103 was merged on 2026-12-22 |

## 3. Known limits to state in the beta notes

- **VMs only.** Every boot, shutdown and restart result is from QEMU with
  OVMF. NeolyxOS has not been verified on real hardware.
- **Input is PS/2 only.** There is no USB keyboard, mouse or storage driver.
- **One CPU is used**, whatever the machine has. `info` always reports 1.
- **At most 64 GB of memory is used.** More is ignored. Tested in VMs with up
  to 8 GB only.
- **No memory protection hardening**: no NX, SMEP, SMAP or ASLR on
  2026-11-30 (`docs/security/weak-points-2026-11-30.md`, item 1; not checked
  again).
- **If the desktop crashes, all apps close and you have to sign in again.**
  The desktop starts again by itself. Apps get 3 seconds to save; what they did
  not save is lost. If it crashes 4 times in 5 minutes, a text screen offers R
  to restart the computer (same document, item 4). If the desktop hangs, only the power button
  helps.
- **One account**, and its password cannot be changed.
- **No store** and no app removal. Signing keys can be rotated and revoked only
  once the owner has created a store root key and it is on the image.
- **No sound for apps**, no IPv6, TLS 1.3 only.
- **Setup says "Not connected" on wired networks**, because it only looks at
  Wi-Fi (`setup_pages.c:772`), and Files opens `/Users` instead of the user's
  own folders (`Path.app/main.c:472`).
- **Secure Boot must be off**: the loader is not signed.

## 4. How to check a candidate

1. `./build_all.sh --werror && ./rebuild_image.sh`, then
   `make -C boot check` (item 16).
2. `scripts/regression.sh` (profiles `low` and `normal`).
3. `scripts/qemu_setup_test.sh`, `scripts/qemu_power_test.sh` and
   `scripts/qemu_install_powercut_test.py`.
4. Save the result under `report/` and update this file.

Run one VM at a time. `qemu_run.sh` waits up to 15 minutes for other VMs to
finish; the setup and power scripts do not.
