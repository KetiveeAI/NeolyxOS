# System Integrity Protection (SIP)

Code: `kernel/src/fs/sip.c`, `kernel/include/fs/sip.h`. Host test:
`tests/host/sip_test.c`.

SIP decides, by path, whether a userspace process may change a file. The
VFS asks it before create, mkdir, write, truncate, delete and rename
(`kernel/src/fs/vfs.c`). Paths are normalized first (repeated slashes, `.`
and `..` resolved; matching ignores case because FAT and NXFS do), so
`/Users/../System` and `/system` cannot slip past a `/System` rule.

A file must have no other spelling that SIP does not know. Until 2026-12-24 the
FAT driver also found files by their hidden short (8.3) name: an ordinary
program could create, change, delete and move things in `/Applications` through
`/APPLIC~1`. The driver now finds a file by its real name only, and the VFS
refuses names with control characters on every file system. FAT and NXFS
ignore the case of A to Z, by the same rule as SIP (NXFS since 2026-12-25).
`tests/host/fs_parity_test.c` tries every rule under many spellings on both file
systems.

## Who is asking

| Caller | How it is known | Treated as |
|--------|-----------------|------------|
| Kernel | no user address space (kernel threads, installer, `fs_init`) | always allowed |
| System process | user process started with `PROC_FLAG_SYSTEM` (the desktop) | passes `SYSTEM` and `SECRET` |
| Ordinary user process | every other user process (apps, tests) | refused by `SYSTEM`, `ADMIN`, `SECRET` |

Before `sip_init()` and in recovery mode nothing is enforced.

## Protection flags

| Flag | Meaning |
|------|---------|
| `READ_ONLY` | nobody in userspace may change it |
| `NO_DELETE` | nobody in userspace may delete or rename it |
| `SYSTEM` | only system processes may change it |
| `ADMIN` | refused to ordinary processes until an accounts service can prove admin rights |
| `IMMUTABLE` | never changed |
| `SECRET` | only system processes may read or list it (since 2026-12-07) |

The longest matching rule wins; for the same path an exact rule beats a
recursive one. The full table is `g_default_rules` in `sip.c`.

## The account store: `/System/Security` (SECRET)

`/System/Security` holds `accounts.nlc`, the account store written by the
desktop (`desktop/lib/nxaccount.c`: names and PBKDF2-HMAC-SHA-256 password
hashes, never passwords), and `accounts-backup.nlc`, its backup copy. Its rules:

| Path | Flags |
|------|-------|
| `/System/Security` (the folder) | `SYSTEM`, `SECRET`, `NO_DELETE` |
| `/System/Security/...` | `SYSTEM`, `SECRET` |

- An ordinary user process gets `-EACCES` for opening anything inside for
  reading or writing, opening the folder, and listing it (`vfs_open_ex`
  checks reads, `vfs_readdir` checks listings).
- The desktop can create, read, replace and rename the files inside, but
  not delete or rename the folder.
- Every refusal is logged as a SIP violation with the path, the operation
  (`read`, `write`, ...) and the PID (`[SIP] *** VIOLATION #n ***`), plus a
  `[VFS] SIP: Read denied to <path>` line for opens.

This was the owner's choice for the beta (2026-12-07): the account hash
stays in a file the desktop owns, behind SIP, with no new syscall. The
kernel accounts service in `docs/desktop/proposals/setup.md` is the
long-term design.

## Known gap: reads are not checked elsewhere

SIP checks reads only for `SECRET` paths. Everything else under `/System`
(for example `/System/Config/*.nlc`, which hold preferences and the app
policy store) can be read by any user process. That is a finding for a
follow-up; widening read checks to other paths needs the owner's decision.
