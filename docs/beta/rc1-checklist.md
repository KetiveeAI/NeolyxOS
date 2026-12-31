# RC1 checklist

What must be true before an image is called RC1. **Checked 2026-12-24**
against `main` at 44b100e (PR #163). Evidence is runs A to D in
`report/2026-12-24-release-trial.md` and, where a row says so, in
`report/2026-12-22-regression-c358312.md`. Anything marked "not verified" was not
checked. Whoever finishes an item updates its row in the same pull request.

**Today: RC1 is not ready.** Everything the owner asked for is on `main`: the
store client, Settings as its own process, RAM above 4 GB, the loader without
gnu-efi, and since 2026-12-24 the installer. A system that runs from NXFS passed
its tests on 2026-12-26 (items 30 and 31). What is left: owner decisions (items
17 and 18, section 2), the freeze, and the release steps themselves (items 19
and 20).

States: **Met**, **Open** (work left), **Owner** (waits for an owner
decision), **Unknown** (not verified).

## 1. Must be true for RC1

| # | Item | State | Evidence | Who |
|---|------|-------|----------|-----|
| 1 | Feature freeze declared; only bug fixes merged after it | Open, due 2027-01-31 | No freeze is declared. The feature work of items 21 to 24 and the installer (item 29) is on `main` | Owner |
| 2 | Registry check, host tests and `--werror` build pass on the RC1 commit | Met on 12c6829 | Run D: 92 host tests passed, 0 failed; `nxcrypto_ct_test` (constant-time check) was skipped because valgrind is not installed. CI passed on #163. Repeat it on the RC1 commit | S10 |
| 3 | Regression passes with 1 CPU and 1 GiB (`low`) | Met on 6be39f1 with item 25 | `scripts/regression.sh --profiles "low normal"` passed as a whole on 2026-12-25, on `main` at 6be39f1 with the scheduler fix (item 25): 25 program runs, notes, browser, Rescue, boot menu, Erase, installer and Settings. Desktop up in 12 s, 11 MiB not returned with one window still open. Repeat it on the RC1 commit | S10 |
| 4 | Regression passes with 2 CPUs and 4 GiB (`normal`) | Met on 6be39f1 with item 25 | `scripts/regression.sh --profiles "low normal"` passed as a whole on 2026-12-25, on `main` at 6be39f1 with the scheduler fix (item 25): 24 program runs, notes, browser, Rescue, boot menu, Erase, installer and Settings. Desktop up in 12 s, 11 MiB not returned with one window still open. Repeat it on the RC1 commit | S10 |
| 5 | Setup creates the account and it survives a reboot | Met on bf9427c | Runs A to C: `scripts/qemu_setup_test.sh` at 1 CPU and 1 GiB, all 51 checks passed: sign-in, lock screen, and a damaged or missing account file with and without its backup | Accounts |
| 6 | Shut Down and Restart keep files and end the machine | Met in QEMU on bf9427c | Runs A to C: `scripts/qemu_power_test.sh`, 7 of 7 checks passed. Not tried on real hardware | S9 |
| 7 | The lock screen and sign-in check the password | Met on c358312 | #97. `scripts/qemu_setup_test.sh`: wrong passwords refused and the right one accepted at boot and when locked, a wait after five failures, and a damaged or missing account file stays locked | Accounts |
| 8 | Saving a file does not freeze the desktop | Met on c358312 for files up to 300 KB, on the pull request for ops #613 for 1 MB | #100 and #106 (ops #604). bigwrite writes, reads back and deletes 300 KB twice in 2 s at 1 CPU and 1 GiB. 2026-12-23, ops #613: 1 MB written in 1.2 s and copied in 1.1 s in the Terminal at 2 CPUs and 2 GiB, and the pointer followed within 0.4 s | S9 |
| 9 | A power cut during an app install leaves the old or the new app | Met in QEMU on bf9427c | Runs A to C: `scripts/qemu_install_powercut_test.py`, 5 of 5 cut points left a whole version 1 or 2 | S7 |
| 10 | Task Manager lists and ends processes | Met on c358312 for the system calls | #100. proctest passes at both VM sizes: listing, ending and lowering processes, and the refusals. Ending an app from the Task Manager window was not tried in this run. No app reacts to the quit request yet, so End Task takes 3 s and unsaved work is lost | S3 |
| 11 | The Terminal has basic file commands | Met on c358312 | #102. `mkdir cp mv cat ls rm rmdir` typed into a Terminal in QEMU all did what they should | S5 |
| 12 | HTTPS checks servers against root certificates on the image | Met on c358312, no public site tried | #95. tlstest loads the shipped Mozilla list (108 loaded, 4 skipped) and checks connections against a local test server with its own root. No revocation checks; the list changes only with a new image | S6 |
| 13 | Apps cannot read or draw over the whole screen or take global input | Met on 12c6829 with standard VGA | #96, #101 and #103. Run D: sectest, every such call is refused for an ordinary app, `cursor.set` included. Not run on virtio-gpu, which is on by default since #140 | S1 |
| 14 | The regression passes again after those pull requests are merged | Met on 12c6829 for `low` | Run D. Both sizes have to pass on the RC1 commit | S10 |
| 15 | A power cut while a file is being written cannot damage other files | Met in QEMU | #115, ops #608: `fat_powercut_test` cuts writes, resizes, renames and moves at every disk write; it runs with the host tests. Not tried on real hardware | S9 |
| 16 | The image contains a loader built from the RC1 source | Met on bf9427c | Runs A to C: `make -C boot check` finds no third-party code, and the loader in the image is the file built from source, byte for byte. `scripts/make_release.sh` checks it for every candidate | S9, S10 |
| 17 | Nothing in the image or the public repository breaks a font or software licence | Owner | See decisions 8 and 9 | Owner |
| 18 | The app signing key has a backup | Owner | Ops #218, overdue since 2026-12-16: one copy exists. If it is lost, no app update can be signed with the key the image trusts | Owner |
| 19 | RC1 is tagged, with the image, its SHA-256 and release notes | Open | `docs/release/release-procedure.md` and `scripts/make_release.sh` exist and were tried. No candidate was built, and no tag or GitHub release exists | S10, then owner |
| 20 | The known limits (section 3) are in the release notes | Draft | `docs/release/beta-release-notes.md`. Check it against the RC1 commit | S10 |
| 21 | The store client and Store app work | Met in QEMU on bf9427c; the store is not open | #122, #123, #125, #127, #128, #129. Runs A to C: `scripts/qemu_store_test.py` and `scripts/qemu_store_app_test.py` passed with throwaway keys and a local server. The owner opens the store with `docs/beta/store-setup.md` | S7; keys and server: owner |
| 22 | Settings runs as its own process | Met in QEMU on 955a2c2 | #120. `/apps/Settings`, asks the desktop for each change (`docs/desktop/proposals/settings-process.md`); `scripts/qemu_settings_test.sh` (30 of 30 checks) and `settings_check_test` passed. Not tested: changing app permissions, auto-lock or the other password rules in the VM, opening it from Control Center or the network menu, real hardware | S2 |
| 23 | RAM above 4 GB is safe to use | Met in QEMU | #137. The kernel maps all RAM up to 64 GB and the allocator uses the same limit. With 8 GB on q35 and pc, a test kernel wrote and checked every free page, and the desktop runs with no free RAM left below 4 GB (q35). Guests larger than 8 GB and real hardware were not tried (`docs/kernel/proposals/beta-memory-layout.md`, section 4) | S9 |
| 24 | The loader builds without gnu-efi | Met in QEMU on c1956c7 | #117, #118 and #119. Own headers, library and `tools/elf2pe`; `make -C boot check` finds no third-party code and two builds are identical. Boots to the desktop on q35 and pc, with and without `diagnose.flg`, with the same text as the gnu-efi build except two memory addresses the firmware chooses. That comparison, `scripts/qemu_power_test.sh` and `scripts/qemu_setup_test.sh` (all checks passed) ran on the #119 branch; CI booted c1956c7 itself to the desktop on pc. Not tried on real hardware | S9 |
| 25 | Apps get the CPU share they should at 1 CPU | Met | Ops #742: an app now gets the rest of a turn that a wake-up of the desktop or the network thread cuts short. 48 rounds of 3 s: 3.5 to 3.9 to 1, none outside the limit of `classtest`; before the fix 2.9 to 7.6 and 6 of 48 above it (`docs/kernel/app-classes-and-memory-pressure.md`) | S3 |
| 26 | A forgotten password has a way out, and nothing personal is left after it | Met in QEMU on 12c6829, with a gap found on 2026-12-24 (ops #769) | #138. Run D: `scripts/qemu_erase_test.py` passed, the power cut while erasing included. The gap: parts of a file could stay on the disk when the power had failed while it was written or deleted. `fs.reclaim` closes it (`docs/kernel/proposals/fs-reclaim.md`); names of deleted folders can still stay. Anyone at the keyboard can do this; they cannot read the files | S9 |
| 27 | Nothing behind the boot menu shows or changes personal files without the password | Met in QEMU on 12c6829 | #132, #133, #135. Run D: `scripts/qemu_boot_menu_test.py` and `scripts/qemu_rescue_test.py` passed | S9 |
| 28 | An installed app can be removed | Met in QEMU on bf9427c | #127. Runs A to C: `scripts/qemu_uninstall_test.py` passed | S7 |
| 29 | NeolyxOS installs to an empty disk and starts from it | Met in QEMU on 12c6829 | #152, #153, #157. Run D: `scripts/qemu_install_test.py` passed: installs, starts from the new disk alone, on another port and beside the install disk; a power cut during the installation leaves a disk that does not start. Not tried on real hardware | S9 |
| 30 | The regression passes with NXFS as the system disk | Met in QEMU on 84fab6b | 2026-12-25: `scripts/regression.sh --fs nxfs --normal-mem 2G` passed as a whole at 1 CPU and 1 GiB and at 2 CPUs and 2 GiB, and the volume was clean afterwards; the FAT run of the same commit passed too. Not run with 4 GiB on this commit, nor on real hardware. Repeat it on the RC1 commit | S9, S10 |
| 31 | A power cut on an NXFS system disk damages no file | Met in QEMU on 84fab6b for drives that write 4 KB whole | 2026-12-26, `scripts/qemu_fs_cut_test.py`: 40 cuts between two writes on one disk, and with `--cache` 4,030 cuts on a simulated drive that loses or reorders what is in its cache: no saved file lost or damaged. `scripts/qemu_install_powercut_test.py` passed on NXFS. Again on 2026-12-31 with new files in entries that cannot be torn (ops #812): 4,028 cuts, and 4,029 on a drive that only guarantees 512 bytes, no damage. **Limit:** on such a drive a power cut during a rename within a larger folder can lose the file's name (ops #815, open, shown by `tests/host/nxfs_test.c`; `docs/filesystem/nxfs-as-root.md`). Not tried on real hardware | S9 |
| 32 | The desktop comes back after a crash, locked | Met in QEMU on bf9427c | #149, #155, #156, #159. Run C: `scripts/qemu_desktop_crash_test.py` passed. A hang is only logged | S9 |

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
| 9 | Licence: `LICENSE` forbids redistribution, but almost 500 tracked files (392 on 2026-12-22) say `SPDX-License-Identifier: MIT` | Item 17, and what beta users may do with the image | The two texts contradict each other |
| 10 | A damaged account file: **decided 2026-12-23**, a backup copy that still needs the password. With both copies bad it stays locked, and Erase and Start Over is the way out | Nothing now: #113 and #138 are merged | Answered |
| 11 | Store client: 10 decisions (#99, section 11): **decided 2026-12-23**, all 10 as recommended (`docs/desktop/proposals/store-client.md`) | Nothing now; built, see item 21. The public server and the real keys are still the owner's to create | Answered |
| 12 | New system call for the hardware cursor (#103) | Nothing; it is off by default | Answered: #103 was merged on 2026-12-22 |
| 13 | Starting over and the installer. Erase and Start Over: **decided 2026-12-23**, in the beta (#138). The installer: **decided 2026-12-24, in the beta** (this replaces "after the beta" of the day before), with a small FAT32 EFI partition and NXFS for the rest; the loader tells the kernel which disk it started from | Merged (#151, #152, #153, #157); the checks are items 29 to 31 | Not decided: move the freeze if the NXFS tests don't pass by 2027-01-31, or ship without the installer |
| 14 | Is the store open on the day of the beta? It needs root and catalogue keys, a server and an address, and they are built into the image (`docs/beta/store-setup.md`) | The final image: this comes before RC1 is built | The Store ships and says "The store is not open yet" |
| 15 | How users can check that a download is ours: a signature for the SHA-256, and with which key | Step 6 of the release procedure | Only the plain SHA-256 is published |
| 16 | Do the test programs (`memstress`, `cpuhog` and others, about 20) stay in `/apps` on the public image? | Nothing; the regression needs them on the image it tests | They stay and the notes say so |
| 17 | Where to report security problems: `SECURITY.md` names no address | Nothing | Reporters have no private way to reach the project |

## 3. Known limits to state in the beta notes

The list users get is in `docs/release/beta-release-notes.md`. These are the
ones that decide something, each checked in the code on 2026-12-24:

- **VMs only.** Every result is from QEMU with OVMF. NeolyxOS has not been
  verified on real hardware.
- **Installing** works only to a second SATA (AHCI) disk of at least 16 GB in a
  virtual machine, and erases it. No USB or NVMe, no encryption, no installing
  beside another system.
- **Input is PS/2 only.** There is no USB keyboard, mouse or storage driver.
- **One CPU is used**, whatever the machine has. `info` always reports 1.
- **At most 64 GB of memory is used.** More is ignored. Tested in VMs with up
  to 8 GB only.
- **No memory protection hardening**: no NX, SMEP, SMAP or ASLR.
- **If the desktop crashes, all apps close and you have to sign in again.**
  The desktop starts again by itself (#159). Apps get 3 seconds to save; what
  they did not save is lost. If it crashes 4 times in 5 minutes, a text screen
  offers R to restart the computer and S for NeolyxOS Rescue. If the desktop
  hangs, only the power button helps.
- **Any app can read almost every file and change files in `/Users`.** Only
  `/System/Security` can't be read, and `/System` can't be changed (decision 6).
- **One account**, and its password cannot be changed. A forgotten password
  means Erase and Start Over, which anyone at the keyboard can do.
- **The store is not open** until the owner does `docs/beta/store-setup.md`.
  Without a store root key on the image, signing keys can't be rotated or
  revoked either. The Store has no Open button.
- **No sound for apps**, no IPv6, TLS 1.3 only, no revocation checks.
- **No web browser.** Zepra is not on the image.
- **Setup says "Not connected" on wired networks**, because it only looks at
  Wi-Fi (`setup_pages.c:772`), and Files opens `/Users` instead of the user's
  own folders: only the desktop process learns who is signed in
  (`nxrelay_set_user`, `desktop/lib/nxpath_relay.c`).
- **Secure Boot must be off**: the loader is not signed.

## 4. How to check a candidate

`docs/release/release-procedure.md` has the whole way. In short:

1. `scripts/make_release.sh --label NAME --commit COMMIT`. It builds from a
   clean checkout and runs the loader check (item 16), the image contents,
   `scripts/regression.sh` with both profiles (which includes the boot menu,
   Rescue, Erase, Settings and browser tests), and the setup, power,
   install power cut, uninstall and store tests.
2. The look at the screen by hand (step 3 of the procedure).
3. Save the build record under `report/` and update this file.

Run one VM at a time. `qemu_run.sh` waits up to 15 minutes for other VMs to
finish; the setup and power scripts do not.
