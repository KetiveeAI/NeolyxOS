# Running from NXFS

An installed NeolyxOS has a FAT32 EFI partition, whose `EFI` folder is at `/EFI`,
and one NXFS partition at `/` (`docs/kernel/proposals/installer.md`, "The disk
contract"). The images we build are still one FAT32 volume. The system has to work
on both. This page says what differs, how it is tested and what is not good enough
yet (ops #753).

## What differs

| | FAT32 | NXFS (format 2) |
|---|---|---|
| Letter case | `Case.txt` and `case.TXT` are one file | the same |
| Names | no control characters, no `\ : * ? " < > \|`, no space or dot at the end, plain ASCII only | everything but `/` and control characters |
| File times | none: a fixed date | none: 0 |
| Owner and permissions | none | stored, not checked by the kernel |
| Growing a file | takes the space at once | leaves a hole that takes no space until it is written to |
| Largest file | 4 GB | the volume |
| `rename` in one folder | the new name, then the old one goes; marked, so a cut is repaired | one write: no moment with both names |
| Free space | per volume: `/` and `/EFI` are two volumes, and nothing moves between them | the same |
| Power cut | can leave lost clusters; only Erase and Start Over collects them | can leave lost blocks and file entries; the same |

**Letter case.** Decided by the owner on 2026-12-25: NXFS ignores it as FAT does,
and keeps a name as it was typed. Before, `Case.txt` and `case.TXT` were two files.
- Only A to Z count as letters with a case, the same rule as FAT and System Integrity
  Protection. `É` and `é` are different names.
- Renaming `notes` to `Notes` is one disk write.
- A path into a mounted volume follows the same rule: `/efi` is `/EFI`.
- The disk format did not change. A volume written before can hold two names that
  differ in case only. Each file is found by its exact name, and the first one by any
  other spelling. `tools/nxfs check` lists such names, and `fill` refuses to make them.

## Tools and tests

- `tools/nxfs`: `format`, `fill`, `put`, `get`, `ls`, `mv`, `rm` through the kernel's
  own driver, and `check`, which reads the raw blocks by itself, writes nothing, and
  reports lost blocks, blocks used twice and two names for one file.
- `scripts/make_gpt_image.sh`: a disk image as the installer leaves a disk.
- `scripts/regression.sh --fs nxfs`: the whole regression with the system on NXFS. The
  volume is checked after every machine. The FAT run stays as it was.
- `scripts/lib/nxfs-tools`: `mcopy`, `mdir`, `fsck.fat` and others for such an image, first
  in `PATH`. The test scripts need no second version.
- `scripts/qemu_fs_cut_test.py`: files are written, replaced, moved and deleted on the
  running system, and QEMU is killed at random moments, again and again on one disk.
  With `--speed` it measures times and how far the pointer falls behind.
- Host tests: `fs_parity_test`, `nxfs_tool_test`, and the install, removal and Store list
  tests with the power cut after every block write (`*_nxfs_test`).

## Results, 2026-12-24

QEMU with KVM, an 800 MiB disk, format 2, one machine at a time. The `normal`
profile ran with 2 GB instead of 4. The table was measured before #164 (more files per
volume). With it, `regression.sh --fs nxfs --profiles low`, 8 more power cuts and Erase
and Start Over on FAT pass; the 2 CPU profile, the Store scripts and the times were not
repeated.

| | NXFS at `/` | FAT |
|---|---|---|
| Start to the desktop | 12 s | 12 s |
| Every test program, 1 CPU / 1 GB and 2 CPUs / 2 GB | pass, volume clean | pass |
| Notes log, browser, Rescue, installing on another disk, Settings, Setup, power, Store, uninstall | pass | pass |
| Boot menu without a password | pass | pass |
| Erase and Start Over | pass | pass |
| App update with the power cut | pass at the three points that exist | pass at all five |
| Power cuts during file work, on one disk | 106 in three runs: no saved file lost or damaged, 24 to 52 KB lost per run | 15: no saved file lost or damaged, 531 clusters (265 KB) lost |
| Write 8 MB, 4 KB calls / 64 KB calls | 1.3 s / 0.3 s | 8.2 s / 6.2 s |
| Read 8 MB | 0.08 s | 1.0 s |
| Copy 24 MB | 2.8 s | 55.8 s |
| Write 200 small files / delete them | 1.0 s / 0.6 s | 1.2 s / 0.8 s |
| Pointer behind during the copy, at worst | 0.03 s | 6.6 s (ops #764) |

Killing QEMU stops the disk between two writes. A drive that loses or reorders what
was in its cache is simulated on the build machine only (`nxfs_test`, `*_nxfs_test`).

## Not good enough yet

- **Not tested on a real disk.** Everything above is QEMU and a disk in memory.
- **Lost space is not collected in daily use**, a few KB per cut. Erase and Start Over
  frees and overwrites it on NXFS and FAT (`docs/kernel/proposals/fs-reclaim.md`, #166,
  merged after these results).
- **No repair.** There are checksums for the superblock, the move note and the chain
  blocks, not for files, folders or the file table. `tools/nxfs check` finds damaged
  structures on the build machine; NeolyxOS has no such tool, and wrong bytes in a file
  are not noticed.
- **No file times**, so nothing can be sorted by date or synchronised. FAT has none
  here either.

**Is it ready to hold people's files?** Good enough for the public beta when people are
told to keep a copy elsewhere, once it has run on real disks. Not
yet as the only place for files somebody cannot lose: for that it also needs a repair
tool, lost space collected in daily use and more power cuts on real drives.
