# Proposal: free lost space (`fs.reclaim`, 104)

Status: **approved by the owner 2026-12-24 (chat: "New system call"), implemented.**
Stream: S9 (platform and boot). Needed by Erase and Start Over (`installer.md`, part A).

## Why

FAT and NXFS order their writes so that a power cut never damages a file. The
price is space: a cut in the middle of a write or a delete can leave blocks
that are marked as used and belong to no file. Nothing collected them. What was
in them stayed on the disk, and because Erase and Start Over overwrites the
free space, it never reached them: parts of an old private file could still be
read from the raw disk after "Erase".

## The call

```c
int64_t fs.reclaim(const char *path, uint64_t from);   /* 104 */
```

Frees lost space on the volume that holds `path`, one part of the volume per
call. Start with `from` 0 and pass on what the call returns until it is 0.

| Result | Meaning |
|---|---|
| > 0 | This part is done; the `from` of the next call |
| 0 | The volume is done |
| `-EPERM` | The caller is not a system process (checked in the handler and logged) |
| `-ENOENT` | No such path |
| `-EINVAL` | `from` is not a value the call returned, or the file system cannot do this |
| `-EROFS` | The volume is read-only (also FAT12 and FAT16) |
| `-ENOMEM`, `-EIO` | Nothing in this part was freed, except when writing the bitmap or the FAT itself fails: then some lost space may stay. `-EIO` also when the volume is damaged |

It only frees. The bytes stay until something overwrites them, which the erase
does next. There is no ABI flag and no new structure.

## Rules in the drivers

Freeing a block that a file still uses would destroy data, so:

- Every call first follows all names from the root of the volume again and marks
  what they own. It keeps nothing from earlier calls, so the volume may change
  between two calls. Interrupted moves are ended first.
- Nothing is freed in a part unless every folder and file was read and made
  sense. A block with two owners, a broken record, a folder whose `.` is wrong, a
  chain that leads nowhere, or something in use that is marked free: `-EIO`.
- The drive's cache is flushed before anything is freed.
- After a directory entry or an inode could not be written, the call refuses
  until the next start: an open file may then have blocks that the disk does not
  show.
- Bad clusters on FAT stay marked.
- The mount of the EFI folder alone (`fat32-efi`) has no such operation, because
  it does not see who owns the rest of that volume.

**Time and memory.** One call looks at up to 8 million blocks (32 GB with 4 KB
blocks) with 1 MB of memory, or 64 KB when there is less, plus 2 bits per NXFS
inode (at most 256 KB). Like every file call it runs with interrupts off. It
reads one block per file on NXFS, so it is meant for a volume with few files, as
after an erase, and not for regular use.

## In Erase and Start Over

A step "Looking for lost space..." after the files are deleted and before the
free space is overwritten. When the call fails the erase goes on, and the last
page says that the disk could not be fully overwritten.

## Limits

- Names can stay: the slot of a deleted name in a folder that stays (such as a
  user's folder name in `/Users`) is not overwritten.
- A solid-state drive may keep old copies that no software reaches.
- Nothing runs this at start or in daily use. Lost space costs room until then.

## Tests

- `tests/host/erase_powercut_test.c`, FAT32 and NXFS: cuts the power while a
  private file is written, emptied or deleted, erases, and searches the whole
  disk. Without the call most cuts leave old contents; with it none does.
- `tests/host/nxfs_test.c` (`lost_*`) and `fat_powercut_test.c`: after every cut of
  the existing cases nothing stays lost and no file changes; damaged volumes,
  unreadable blocks, failed writes and no memory; a 100 GB NXFS volume.
- `scripts/qemu_erase_test.py`: every scenario starts with a lost private file.
