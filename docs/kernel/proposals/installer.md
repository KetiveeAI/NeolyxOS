# Proposal: starting over, and a working installer

Status: **part A is built** (PR #138; the owner approved decisions 1 to 3 on
2026-12-23). **Part B is a plan and waits for decision 4** (last section). The owner asked for it on 2026-12-23, after
step 1 of `boot-menu-password.md` (PR #135) showed that Install erases a disk
and puts nothing on it. Checked against `main` at 6a4d626 and PR #135.

## Summary

Install was meant to solve two different problems. They need different work:

| Problem | Answer | Size |
| --- | --- | --- |
| **I forgot my password**, on the one disk I have | **Erase and Start Over** in NeolyxOS Rescue: deletes accounts and personal files, then Setup runs again. Nothing is copied. | Small, no kernel change expected |
| **I want NeolyxOS on another disk** | A repaired installer | Larger: boot info, partitions, copying |

Recommended: Part A before the public beta, Part B after it. The beta is for
virtual machines, which start from a ready disk image.

## What was found

| Finding | How it was checked |
| --- | --- |
| The installer copies to the disk it runs from; the chosen one stays empty | `scripts/qemu_boot_menu_test.py --installer` (PR #135) |
| **The kernel cannot use a partitioned disk.** It mounts AHCI port 0 from sector 0. With the files on a GPT disk the desktop starts, but there is no `/` at all: no apps, no accounts, nothing can be saved | QEMU, 2026-12-23: "ESP mount failed", "No root filesystem mounted" |
| **The installer's EFI partition cannot be started.** 200 MB with 4 KB clusters is about 51,000 clusters; FAT32 needs at least 65,525. The firmware does not find the loader, and our kernel would read it as FAT16 | QEMU, 2026-12-23: the same files start with 512-byte clusters and not with 4 KB ones, with and without partitions |
| The loader (`BOOTX64.EFI`), apps, fonts, certificates and keys are not copied | `installer_copy_files()` |
| A 3 GB "Recovery" and a "NeolyxOS" partition are made as NXFS, but nothing reads them | `boot_firmware.c` tries NXFS only at the start of the whole disk |
| **The wizard offers encryption and shows "Encryption: Enabled", but encrypts nothing.** File system and wipe choices have no effect either | `nxfs_format(..., encrypted = 0)` |
| **Images we build never show the F2 menu**, so NeolyxOS Rescue cannot be reached on them. They contain `/INSTALLED.MRK`; the kernel looks for `/instald.mrk` or `/EFI/BOOT/instald.mrk` | `rebuild_image.sh`, `boot_firmware.c`. The tests add the file themselves |

## Part A: Erase and Start Over

A new last entry in NeolyxOS Rescue, next to Restart and Shut Down.

**What the user sees.** A page that says what goes (accounts, settings, every
personal file, installed apps) and what stays (NeolyxOS itself), that it cannot
be undone, and a field to type ERASE. Then progress, and a restart into
first-run Setup. No password: that is the point of it, and the owner already
allowed erasing without one (`boot-menu-password.md`, decision 2).

**Where.** In the desktop process (`desktop/shell/rescue.c`), which System
Integrity Protection lets change these folders. Programs in Rescue still can't.
The typed word uses the same rule as `install_confirm.c`.

**Order.** At every point where the power can fail, the computer stays locked
or is already empty, and erasing can be started again:

1. Everything in `/Users` and `/home`, then `/tmp`
2. Installed apps (`/Applications`) and `/Library`, except folders the image has
3. Settings in `/System/Config`, except the Setup marker
4. Both account files in `/System/Security`
5. The Setup marker, last. Without accounts but with the marker the lock screen
   is Blocked (`docs/desktop/lock-screen.md`), not open
6. Sync, restart. Empty `/Users/Shared` and `/tmp` are made again before that

A delete that fails stops it with a message. It never continues to the
accounts while personal files are left.

**Old contents.** Deleting only removes the names. The page offers no "secure
erase", but the free space is overwritten with zeros before step 4, so that
files can't be read back with a recovery tool. A solid-state drive may still
keep copies, which only encryption solves. How long this takes depends on the
disk; to be measured.

**What it does not do.** It doesn't repair a damaged system. For that, a new
disk image is still needed.

**Also in Part A:** built images get the marker the kernel looks for. Otherwise
nobody can reach Rescue. This changes how built images start: the splash with
"Press F2", then the desktop as today.

## Part B: a working installer

Each step can be tested on its own; the menu entry stays off until B4 passes.

**B1. The kernel finds the disk it was started from.** `[ABI]`
The loader passes the partition's GUID, as already described in
`beta-boot-info.md` 3.3: `reserved[6..7]` and flag bit 3 (both still unused).
The kernel looks for it in the GPT of every AHCI disk and mounts that
partition. Without a GUID it does what it does today, so existing images keep
working. If the GUID is there but not found, it mounts nothing and says so,
rather than using another disk. GPT data comes from the disk and is checked as
hostile input: checksums, bounds, overlaps, with host tests.

**B2. A simpler disk layout.** GPT with one FAT32 EFI partition over the whole
disk, the same file system NeolyxOS runs from now and that the power-cut tests
cover. No Recovery and no NXFS partition until something uses them. Formatting
goes through the existing `fat_format()`, checked against `fsck.fat` in a host
test, instead of a second copy of that code in the installer.

**B3. Copying the system.** The new partition is mounted beside `/`, and the
system folders are copied: `/EFI`, `/System` without accounts and settings,
`/apps`, `/kernel.bin`, and empty `/Users`, `/Applications`, `/Library`, `/tmp`.
Never personal files, accounts or logs.
- Free space is checked before anything is erased.
- Each file is read back and compared.
- `BOOTX64.EFI` is written last, so a half-finished disk doesn't start.
- Any error ends the installation with the reason. "Ready" appears only after
  the last check.

**B4. An honest wizard.** Only Welcome, disk, summary, typed ERASE, progress
and result remain. Encryption, file system, wipe and usage choices go until
they are real. The disk in use is still refused. The end screen says to remove
the old disk, because the firmware may otherwise start from it.

**Done when** a test installs to an empty second disk, starts the virtual
machine with only that disk, completes Setup, saves a file, restarts and finds
it; and does the same with the new disk on another port, with both disks
attached, and with the power cut at several points.

**Not included:** installing from a USB stick needs USB storage (S8, paused).
NVMe disks need the file system code to stop calling AHCI directly. Until both
exist the installer is for virtual machines with two SATA disks. Installing
beside another system is not planned: the chosen disk is always erased.

**A rule it bends:** the wizard draws its screens in the kernel, against
`CLAUDE.md`. Moving it to Rescue needs system calls for raw disks, a large new
permission. The plan keeps the existing wizard, makes it smaller, and leaves
moving it for a later `[ABI]` proposal.

## Risks

- **Erasing the wrong thing.** The typed word, the disk's name and size on the
  same screen, and refusing the disk in use. The smoke-test stick's write
  protection covers both parts, since both write through the same drivers.
- **Anybody at the keyboard can erase the computer.** They can't read it. This
  is the price of a way out for a forgotten password.
- **B1 changes how every computer finds its disk.** The old way stays for
  images without partitions, and both ways are tested at every regression run.

## Decisions for the owner

1. **Erase and Start Over before the public beta, the installer after it?**
   Recommended: yes. The first solves the forgotten password now; the second
   helps only virtual machines with two disks until USB storage exists.
2. **Overwrite the free space while erasing?** Recommended: yes. It takes
   longer, but otherwise the old files can be read back from the disk.
3. **Show the F2 menu on the images we build?** Recommended: yes. Without it
   Rescue and Erase and Start Over can't be reached.
4. **For Part B: the loader passes the partition's GUID to the kernel?**
   Recommended: yes. Only needed when Part B starts.
