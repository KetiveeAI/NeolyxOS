# Proposal: NXFS disk format, version 2

Status: **1 and 2 are built (ops #740); 3 waits.** The owner approved the
recommendations on 2026-12-24. Before that, the driver bugs that need no format
change were fixed in version 1 (ops #724). What was built is in "The format as
built" below; the sections before it are the proposal.

## Summary

Three things cannot be done well inside format version 1:

| | Missing today | What it costs the user | Recommendation |
| --- | --- | --- | --- |
| 1 | Finishing an interrupted move | After a power cut during a move between two folders, the file can have both names. Deleting one then breaks the other. | **Yes**, small |
| 2 | Files in more than 12 pieces | Writing to a very scattered file stops with "file too large". Nothing stored is lost. | **Yes**, medium |
| 3 | Encrypted volumes | None are possible. The driver refuses to make or mount one. | **Not yet**, own project |

NeolyxOS runs from FAT and nothing makes NXFS volumes in normal use, so a new
version breaks nobody's disk now. That stops being true once an installer uses
NXFS, so 1 and 2 should come before that.

## 1. Interrupted moves

A rename inside one folder is normally one block write and is already safe. A
move to another folder is two: add the new name, then remove the old one. The
order guarantees that the file is never without a name, but a cut in between
leaves two.

| Option | For | Against |
| --- | --- | --- |
| **A. A note in the superblock (recommended)** | Written before the move, cleared after it: the file, both folders. Mount finishes or undoes the one move it names. Constant cost. | Two more small writes per move |
| B. A mark on both names, as FAT does here (ops #608) | No superblock write | Every lookup must handle marks |
| C. A full journal | Covers every future case | Much more code and testing; the other operations are already safe by the order of their writes |

The note goes into the first 512 bytes of the superblock, with the fields that
are there now, so a half-written block cannot damage it.

## 2. More than 12 pieces

The inode has room for 12 extents and an `extent_tree` field that no code uses.
Proposed: it points to a block with up to 255 more extents and a link to the
next such block. The driver already avoids scattering (files that grow side by
side reserve growing chunks), so few files will need it.

## 3. Encryption

Version 1 was never safe: the key was stored on the disk in plain sight
(each byte XOR 0xAA), and every block used the same starting value, so equal
blocks looked equal. That code now refuses instead of pretending.

Doing it properly means: a random volume key from `random.c`; that key wrapped
with one derived from a password by a slow function; AES-XTS with the block
number as the tweak; a password prompt before the volume can be mounted; and a
plan for a forgotten password. XTS hides data but does not detect tampering.

The prompt and recovery touch boot and accounts, so this needs its own
proposal, once the system can run from NXFS.

## The format as built

`kernel/include/fs/nxfs.h` has the structures. Everything not named here is as
in version 1.

**The move note**: 32 bytes at byte 240 of the superblock: the inode that
moves, the directory it leaves, the one it goes to, and a checksum of these.
Zeros when no move is going on. The superblock's own checksum still covers only
the bytes before 236.

A move writes the note, flushes, adds the new name, flushes, then *settles*:
point the directory's `..` to its new parent, remove the old name, flush, clear
the note. Mount runs the same step when it finds a note. It can be cut off and
repeated at any point. After a disk error the next change of names runs it
first, and is refused while it fails. A read-only mount writes nothing, so a
file can show two names there. A volume whose note is damaged is refused, like
one with a damaged superblock.

A rename inside one directory uses the note only when the new name does not fit
the block that has the old one.

**Chain blocks**: `extent_tree` in the inode leads to the first one.

| Bytes | |
| --- | --- |
| 0-3 | Checksum of the rest |
| 4-5 | 0x5458 |
| 6-7 | Extents used, 1 to 255 |
| 8-15 | Next chain block, or 0 |
| 16-4095 | 255 extents, as in the inode |

- The inode has the newest extents. When its 12 are full, they move to the
  first chain block, or to a new one in front of it. So a growing file writes a
  chain block once every 12 pieces. Extents are in no order.
- A chain block is never changed while an inode leads to it. The changed one is
  written to a free block and flushed, the inode switches over, and the old one
  is freed after another flush.
- At most 128 chain blocks: about 32,000 pieces, and 512 KB of memory for an open
  file. Past that a write gives "file too large".
- Shortening a file that stays in more than 12 pieces can need a free block. On
  a completely full disk it is refused with "no space" and changes nothing.
  Shortening to 12 pieces or fewer, and deleting, always work.

**How many files**: the format fixes the number of inodes: one per 64 KB of
volume, at most 1,048,576 (from 64 GB on), whose table takes 273 MB. It was at
most 65,536 at first (ops #766). The number is in the superblock, so volumes
with either limit work with either driver. It cannot be raised on a volume that
exists.

## Compatibility

- New volumes get version 2. The driver keeps reading and writing version 1.
- The version 1 driver refuses version 2. Kernels from before ops #724 do not
  check the version and must not be given such a disk.
- No conversion tool: there are no volumes in use.

## Tests

`tests/host/nxfs_test.c`, 109 cases. For 1: a power cut after every write of a
move of a file, of a directory and of a long rename, with and without a drive
cache, and again after every write of the repair at mount; every write failing
once; damaged and stale notes; read-only mounts. For 2: files and directories
in up to 1100 pieces, grown and shortened with every block accounted for, the
longest chain, damaged chains, full disks, random work, and memory running out
at every allocation. Version 1 volumes run the basic cases and the random work.

## Decisions

1. Build version 2 with 1A and 2: **yes** (owner, 2026-12-24).
2. Leave encrypted volumes refused until they have their own proposal: **yes**
   (owner, 2026-12-24).
