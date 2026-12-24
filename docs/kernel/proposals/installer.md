# Proposal: starting over, and a working installer

Status: **part A is built** (PR #138; the owner approved decisions 1 to 3 on
2026-12-23). **Part B is approved and being built** (ops #695): on 2026-12-24 the
owner approved decision 4, moved the installer **into the public beta**, and chose
a new disk layout. NeolyxOS installs like other systems, also on a virtual disk:
a small FAT32 EFI partition, and the rest of the disk as one NXFS system
partition mounted at `/`. This replaces "FAT32 over the whole disk" and "after
the beta" in the first version of this document. The layout in detail, for
everybody who writes or reads such a disk: [The disk contract](#the-disk-contract).

The owner asked for this document on 2026-12-23, after step 1 of
`boot-menu-password.md` (PR #135) showed that Install erases a disk and puts
nothing on it. "What was found" was checked against `main` at 6a4d626 and PR #135.

## Summary

Install was meant to solve two different problems. They need different work:

| Problem | Answer | Size |
| --- | --- | --- |
| **I forgot my password**, on the one disk I have | **Erase and Start Over** in NeolyxOS Rescue: deletes accounts and personal files, then Setup runs again. Nothing is copied. | Small, no kernel change expected |
| **I want NeolyxOS on another disk** | A repaired installer | Larger: boot info, partitions, copying |

Both are part of the public beta (freeze 2027-01-31, RC1 2027-02-14, beta
2027-02-25).

## What was found

| Finding | How it was checked |
| --- | --- |
| The installer copies to the disk it runs from; the chosen one stays empty | `scripts/qemu_boot_menu_test.py --installer` (PR #135; since replaced by `scripts/qemu_install_test.py`) |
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
erase", but every file is overwritten before it is deleted, and the free space
before step 4, so that files can't be read back with a recovery tool. Space
that a power cut left in use without a file is freed before that
(`fs-reclaim.md`). When that or the overwriting fails, the last page says so.
Names of deleted folders can stay in the folder they were in. A solid-state drive may still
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
The loader passes the GUID of the partition it was started from
(`beta-boot-info.md` 3.3). The kernel looks for it in the GPT of every AHCI disk
and mounts the system partition of the same disk. Without a GUID it does what it
did before, so images without partitions keep working. If the GUID is there but
not found, it mounts nothing and says so, rather than using another disk. GPT
data comes from the disk and is checked as hostile input: checksums, bounds,
overlaps, with host tests. No file system can read or write outside its partition.

**B2. The disk layout.** GPT with two partitions: FAT32 for the firmware and the
loader, NXFS for everything else. No Recovery partition until something uses one.
See [The disk contract](#the-disk-contract). The EFI partition is formatted by
the existing `fat_format()`, checked against `fsck.fat` in a host test, instead
of a second copy of that code in the installer.

**B3. Copying the system.** The new partitions are mounted beside `/`. `/EFI`
goes to the EFI partition; `/System` without accounts and settings and `/apps` go
to the system partition, with empty `/EFI`, `/Users`, `/Applications`, `/Library`, `/tmp`.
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

**Built** (B2 to B4; the menu offers it under Options): `kernel/src/core/install_core.c` does
the work, `kernel/src/storage/gpt_write.c` writes the table,
`kernel/src/core/installer.c` is the wizard. The order on the disk, so that a
half-finished one never starts: the old tables are cleared, both volumes made,
the new table written (backup first, the MBR last), everything copied with the
loader as `BOOTX64.NEW`, both volumes mounted anew and every file compared, and
only then the loader gets its name. `tests/host/install_core_test.c` runs the
real code on a 16 GB disk image, checks it with `sgdisk` and `fsck.fat`, cuts the
power at 110 moments and lets 106 writes fail.
The disk must have at least 16 GB (16,000,000,000 bytes).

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

## The disk contract

Constants are in `kernel/include/storage/gpt.h`. Change this section first, then
the code.

### Partitions

| | EFI partition | System partition |
| --- | --- | --- |
| Type GUID | `C12A7328-F81F-11D2-BA4B-00A0C93EC93B` | `5346584E-0000-0100-4E45-4F4C59584F53` |
| The same, as bytes on the disk | `28 73 2A C1 1F F8 D2 11 BA 4B 00 A0 C9 3E C9 3B` | `4E 58 46 53 00 00 00 01 4E 45 4F 4C 59 58 4F 53` |
| First sector | 2048 | first multiple of 2048 after the EFI partition |
| Size | exactly 512 MiB (1,048,576 sectors) | the rest, up to the last usable sector |
| File system | FAT32, 4 KB clusters (about 130,800) | NXFS |
| GPT name | `EFI System` | `NeolyxOS` |

- Sectors are 512 bytes. The unique GUID of every partition is random and never
  reused, also when the same disk is installed again.
- **512 MiB** because FAT32 needs at least 65,525 clusters: 256 MiB plus the
  tables with 4 KB clusters. With fewer, firmware does not start it and our own
  driver treats it as FAT16. `fat_format()` picks FAT32 only from 512 MiB up.
- The system type is the value the disk manager (`nucleus.c`) already used. The
  old installer wrote another one (`4E 58 46 53`, zeros, `01`): it goes, and no
  such disk ever worked.
- **Exactly one** partition of the system type on the disk. With two the kernel
  cannot know which is meant and mounts neither.
- The type says what the partition is for. The kernel chooses the driver by what
  the partition holds: a system partition with FAT32 works too (tests use it).
- A valid main and backup table. The kernel uses the backup when the main one is
  damaged; it never repairs or writes either.

### Which file is where

| EFI partition | Seen in the running system as |
| --- | --- |
| `\EFI\BOOT\BOOTX64.EFI`, `kernel.bin`, `desktop.elf` | `/EFI/BOOT/...` |
| `\EFI\BOOT\instald.mrk` (installed marker, F2 menu) | `/EFI/BOOT/instald.mrk` |
| `\EFI\BOOT\*.flg` (`diagnose.flg`, `novirtiogpu.flg`) | `/EFI/BOOT/*.flg` |
| `\EFI\BOOT\config\boot.nlc`, if used | `/EFI/BOOT/config/boot.nlc` |
| `\EFI\NEOLYX\boot.log`, exactly 65,536 bytes, made by the installer | `/EFI/NEOLYX/boot.log` |

Everything else is on the system partition: `/System`, `/apps`, `/Applications`,
`/Library`, `/Users`, `/home`, `/tmp`, and an **empty `/EFI`** folder, so that
a listing of `/` shows it.

### Paths in the running system

- The system partition is mounted at `/`.
- **`/EFI` is the `EFI` folder of the EFI partition** (mounted there, not the
  root of the partition). So every existing `/EFI/...` path works unchanged on
  both kinds of disk. Other files in the root of the EFI partition, such as the
  firmware's `NvVars`, are not visible.
- **`/kernel.bin` does not exist** on an installed disk. The loader takes
  `\EFI\BOOT\kernel.bin` first; the copy in the root of FAT images was only a
  spare. Nothing may depend on it.
- `/INSTALLED.MRK` and `/instald.mrk` are not written by the installer. The
  marker is `/EFI/BOOT/instald.mrk`.
- On images without partitions all of this is one FAT volume at `/`, as before.
- `/` and `/EFI` are different volumes: a rename between them fails, copy
  instead, and free space is asked for per path.

### Who may write to `/EFI`

Only the kernel (its log, overwritten in place) and the installer. System
Integrity Protection already refuses every program, the desktop included; that
rule goes by path and stays. An updater that replaces the kernel will need its
own decision.

### How the kernel mounts

| What the loader passes | What happens |
| --- | --- |
| No GUID (image without partitions, MBR disk, older loader) | As before: the disk on AHCI port 0, from its first sector |
| A GUID found on one disk, which has one system partition | The system partition at `/`, the EFI partition's `EFI` folder at `/EFI` |
| A GUID found, no system partition, and the start partition itself holds `/System` (the USB test image) | The start partition at `/` |
| A GUID found, but no usable system partition | Nothing, with the reason in the log |
| A GUID found on two disks (a copied disk) | Nothing, with the reason in the log |
| A GUID that no AHCI disk has (USB, NVMe) | Nothing, with the reason in the log |

If only `/EFI` cannot be mounted, the system still starts and says so.

### For code that opens partitions

- `ahci_block_open_partition(port, first sector, sectors)` gives the device for
  `vfs_mount()`, `fat_format()` and `nxfs_format()`. It refuses a range outside
  the disk, and every read and write is checked against it.
- `nxfs_set_block_ops()` is global: with NXFS at `/`, setting other operations
  sends the running system's reads and writes to the wrong place. Never call it
  outside `ahci_block.c`.
- `boot_volume_port()` tells which AHCI port the running system is on. That is
  the disk to refuse as a target, not port 0.
- `fat_format()` clears both FATs completely, so nothing of an earlier volume
  counts as used space.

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
   Recommended: yes. **Approved 2026-12-24.** It uses flag bit 4, not bit 3 as
   first written: bit 3 has meant `novirtiogpu.flg` since NXGPU G3.4.
5. **When, and which layout?** Decided by the owner on 2026-12-24: in the public
   beta, with a FAT32 EFI partition and one NXFS system partition at `/`.
