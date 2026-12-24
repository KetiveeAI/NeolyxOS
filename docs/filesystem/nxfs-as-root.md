# Running from NXFS

An installed NeolyxOS has a FAT32 EFI partition, whose `EFI` folder is at `/EFI`,
and one NXFS partition at `/` (`docs/kernel/proposals/installer.md`, "The disk
contract"). The images we build are still one FAT32 volume. The system has to work
on both. This page says what differs, how it is tested and what is not good enough
yet (ops #753).

## What differs

| | FAT32 | NXFS (format 2) |
|---|---|---|
| Letter case | `Case.txt` and `case.TXT` are one file | two files; a name is found only as it is spelled |
| Names | no control characters, no `\ : * ? " < > \|`, no space or dot at the end, plain ASCII only | everything but `/` and control characters |
| File times | none: a fixed date | none: 0 |
| Owner and permissions | none | stored, not checked by the kernel |
| Growing a file | takes the space at once | leaves a hole that takes no space until it is written to |
| Largest file | 4 GB | the volume |
| `rename` in one folder | the new name, then the old one goes; marked, so a cut is repaired | one write: no moment with both names |
| Free space | per volume: `/` and `/EFI` are two volumes, and nothing moves between them | the same |
| Power cut | can leave lost clusters | can leave lost blocks and file entries; nothing collects them yet |

**Letter case.** Every path in the source was compared with the names on the image:
no program that runs spells one differently, so nothing breaks. People will notice
it: two files whose names differ only in case cannot both be copied to a FAT disk,
and a typed name must match exactly. System Integrity Protection ignores case on
both, so on NXFS it protects more spellings than there are files, never fewer. If
NXFS should ignore case as FAT does is an open question for the owner. It is easy
to change only while no disk holds two such names.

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

