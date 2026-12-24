# Proposal: NXFS disk format, version 2

Status: **waits for the owner's decision. Nothing here is built.** Written on
2026-12-24, after the driver bugs that need no format change were fixed
(ops #724). Those fixes keep format version 1: the disk layout is the same.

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

## Compatibility

- New volumes get version 2. The driver keeps reading and writing version 1.
- The version 1 driver refuses version 2. Kernels from before ops #724 do not
  check the version and must not be given such a disk.
- No conversion tool: there are no volumes in use.

## Tests

`tests/host/nxfs_test.c` already has the case for 1 (`cut_move`, its only known
bug): the fix is done when it passes with power cut at every write, also during
the repair. For 2: the `too_many_pieces` case, plus random work on small,
scattered disks.

## Decisions for the owner

1. Build version 2 with 1A and 2? Recommended: **yes, before anything
   installs NXFS**.
2. Leave encrypted volumes refused until they have their own proposal?
   Recommended: **yes**.
