# NeolyxOS Application Package Format (.nxpkg)

Format version: 2

Reference implementation: `sdk/nxpkg/` (freestanding C, shared by the build
host and NeolyxOS). Host tool: `sdk/tools/nxpkg/`. Tests:
`tests/host/nxpkg_test.c`.

## Names

Each name means one thing.

| Name                     | Meaning                                                    |
| ------------------------ | ---------------------------------------------------------- |
| `Name.app/`              | Application bundle: a folder with the program and its files |
| `manifest.npa`           | The JSON manifest at the top of a bundle                    |
| `.npa`                   | Manifest files only. It is never an archive                 |
| `.nxpkg`                 | One file that carries a whole bundle, for distribution      |
| `/Applications/Name.app` | Where an installed bundle lives                             |
| `/apps`                  | Test and system programs shipped in the image, not bundles  |

The kernel's older "NPA1" archive (`kernel/src/fs/npa_archive.c`,
`kernel/src/core/npa_manager.c`) is not this format and is not used for
applications. It is kept until its callers are moved.

## Bundle layout

```
Name.app/
├── manifest.npa        required
├── bin/<program>       required, named by "binary"
├── resources/          optional: icons, themes, data
├── lib/                optional
├── LICENSE             optional
└── README.md           optional
```

A package carries exactly these parts: `manifest.npa`, the program, the
icon, everything under `resources/` and `lib/`, and `LICENSE` and
`README.md` when present. Sources, build output and tests are not packaged.
Hidden files are skipped. Symbolic links are refused.

## Manifest (manifest.npa)

A JSON object. Fields the system does not know are allowed and ignored.

| Field         | Required | Rule                                                        |
| ------------- | -------- | ----------------------------------------------------------- |
| `name`        | yes      | 1-63 characters: letters, digits, space, `.`, `_`, `-`       |
| `version`     | yes      | `MAJOR.MINOR.PATCH`, digits only                             |
| `bundle_id`   | yes      | Reverse-DNS, at least three parts of `[a-z0-9-]`             |
| `category`    | yes      | One of the categories below                                  |
| `binary`      | yes      | Path of the program inside the bundle                        |
| `permissions` | yes      | Array of permission names below; may be empty                |
| `icon`        | no       | Path of the icon inside the bundle                           |
| `language`    | no       | Source language, for example `reox` or `c`                   |

Paths are relative, use `/`, and have no empty, `.` or `..` part, no
backslash, no colon and no control character. The manifest is at most 64 KB.
A field may appear once. Escape sequences are not allowed in the fields
above.

```json
{
  "name": "Calculator",
  "version": "2.0.0",
  "bundle_id": "com.neolyx.calculator",
  "category": "Utilities",
  "language": "reox",
  "binary": "bin/calculator",
  "icon": "resources/calculator.nxi",
  "permissions": []
}
```

### Categories

`Utilities`, `System`, `Games`, `Productivity`, `Development`, `Graphics`,
`Media`

### Permissions

| Permission          | Description                 |
| ------------------- | --------------------------- |
| `filesystem.read`   | Read user files             |
| `filesystem.write`  | Write user files            |
| `filesystem.delete` | Delete user files           |
| `storage.volumes`   | See and manage disk volumes |
| `network`           | Network access              |
| `camera`            | Camera access               |
| `microphone`        | Microphone access           |
| `location`          | Location services           |
| `bluetooth`         | Bluetooth access            |
| `clipboard`         | Read and write the clipboard |
| `process.spawn`     | Start other programs        |
| `pty.create`        | Create a terminal session   |
| `pty.read`          | Read from a terminal session |
| `pty.write`         | Write to a terminal session |
| `system.registry`   | Modify the system registry  |

A name outside this table is an error. These names are declarations: the
system does not enforce them yet.

## Binary format

All integers are little-endian. The sections follow each other with no gap.

```
+--------------------+ 0
| header (48 bytes)  |
+--------------------+ manifest_off = 48
| manifest.npa bytes |
+--------------------+ table_off
| file entries       |  file_count * 272 bytes, sorted by path
+--------------------+ data_off
| file data          |  concatenated in table order
+--------------------+ total_size
```

### Header (48 bytes)

| Offset | Type | Field         | Value                                    |
| ------ | ---- | ------------- | ---------------------------------------- |
| 0      | 4    | magic         | `NXPK`                                   |
| 4      | u16  | version       | 2                                        |
| 6      | u16  | flags         | 0, or 1 (`SIGNED`, see Signatures)       |
| 8      | u32  | header_size   | 48                                       |
| 12     | u32  | total_size    | Size of the whole package                |
| 16     | u32  | manifest_off  | 48                                       |
| 20     | u32  | manifest_size | 1 to 65536                               |
| 24     | u32  | table_off     | manifest_off + manifest_size             |
| 28     | u32  | file_count    | 0 to 4096                                |
| 32     | u32  | data_off      | table_off + file_count * 272             |
| 36     | u32  | data_size     | total_size - data_off                    |
| 40     | u32  | meta_crc      | CRC-32 of the manifest, then the table   |
| 44     | u32  | header_crc    | CRC-32 of header bytes 0 to 43           |

### File entry (272 bytes)

| Offset | Type | Field    | Value                                   |
| ------ | ---- | -------- | --------------------------------------- |
| 0      | 256  | path     | NUL-terminated, zero padded             |
| 256    | u32  | offset   | From data_off                           |
| 260    | u32  | size     |                                         |
| 264    | u32  | crc32    | CRC-32 of the file contents             |
| 268    | u16  | mode     | 0 = data file, 1 = executable program   |
| 270    | u16  | reserved | 0                                       |

CRC-32 is the IEEE 802.3 one (as in zlib). It detects damage; it is not a
signature and gives no protection against a deliberately altered package:
that is what the signature is for.

### Signatures

A signed package has flag 1 (`SIGNED`) in its header (the header checksum
covers the flag) and a 128-byte signature block right after `total_size`.
The file is exactly `total_size + 128` bytes; an unsigned one is exactly
`total_size` bytes. `sdk/nxpkg/nxsign.h` is the reference.

| Offset | Type | Field     | Value                                        |
| ------ | ---- | --------- | -------------------------------------------- |
| 0      | 4    | magic     | `NXSG`                                       |
| 4      | u16  | version   | 1                                            |
| 6      | u16  | algorithm | 1 = Ed25519                                  |
| 8      | 32   | key_id    | SHA-256 of the signer's 32-byte public key   |
| 40     | 64   | signature | Ed25519 over the 72-byte message below       |
| 104    | 24   | reserved  | 0                                            |

The signed message is block bytes 0 to 39 followed by the SHA-256 of
package bytes 0 to `total_size - 1`. Every byte except the signature
itself is covered, including the key the block names.

Keys are one-line text files: `nxpkg-ed25519-public <64 hex digits>` and
`nxpkg-ed25519-secret <64 hex digits>` (the seed). NeolyxOS trusts the
public keys in `/System/Library/Keys/packages/*.pub` (read-only under
System Integrity Protection; the image takes them from
`config/package-keys/`). Secret keys never enter the repository or the
image.

### What a reader must refuse

- A wrong magic, a version other than 2, a flag other than `SIGNED`
- A file that is not exactly the package (plus the signature block when
  signed)
- A header, manifest or table that fails its checksum
- Any offset or size outside the file, any gap or overlap between sections
- A path that breaks the path rules, paths not in strictly ascending byte
  order (so duplicates are impossible), a path field with non-zero padding
- File data that is not contiguous in table order, or an unknown mode
- Before using a file's contents: contents that fail their CRC-32
- A package whose `manifest.npa` entry differs from the manifest section,
  or that lacks the program named by `binary` (which must be executable)
  or the icon named by `icon`
- A program that NeolyxOS cannot run: it must be a static x86-64 ELF
  executable (`ET_EXEC`, no `PT_INTERP` or `PT_DYNAMIC`), the rule the
  kernel loader applies. Programs built for another system's C library
  are refused (`nxapp_program_check`)

The installer also refuses a package that is unsigned, signed by a key it
does not trust, or whose signature does not match.

### Reproducibility

The writer stores no time stamps and no host details and sorts files by
path. Equal bundles give byte-identical packages.

## Version history

- **2**: this document. File table with a checksum per file, no
  compression. Flag 1 (`SIGNED`) and the signature block were added
  without a version change: a reader that predates them refuses signed
  packages (non-zero flag), so nothing is misread.
- **1**: header followed by a "ZIP payload". Never implemented
  consistently; no version 1 package exists. Readers refuse it.

Compression is not part of version 2; it would be a new version or flag.

## Tools

```bash
make app-check                              # in an app that includes sdk/package.mk
make app-package                            # writes build/Name.nxpkg and verifies it

sdk/tools/nxpkg/nxpkg check  Name.app
sdk/tools/nxpkg/nxpkg pack   Name.app -o Name.nxpkg
sdk/tools/nxpkg/nxpkg verify Name.nxpkg
sdk/tools/nxpkg/nxpkg info   Name.nxpkg
sdk/tools/nxpkg/nxpkg list   Name.nxpkg
sdk/tools/nxpkg/nxpkg unpack Name.nxpkg -d DIR    # writes DIR/Name.app/
sdk/tools/nxpkg/nxpkg keygen NAME                 # NAME.key (mode 600) and NAME.pub
sdk/tools/nxpkg/nxpkg sign   Name.nxpkg -k NAME.key -o Signed.nxpkg
sdk/tools/nxpkg/nxpkg verify Signed.nxpkg --keys DIR   # also require a signer in DIR/*.pub
scripts/make_test_packages.sh DIR                 # test packages with throwaway keys
```

## Installing on NeolyxOS

Only the desktop installs: `/Applications` is writable by system
processes only (`SIP_PROT_ADMIN`), and no app is a system process.

1. An app (the Installer, `/apps/Installer`) sends NXBus INVOKE `install`
   with the package path (`docs/desktop/proposals/nxbus.md`). The verb is
   reserved for the system; App Permissions gate the request like any
   other INVOKE.
2. The desktop reads the file once (at most 32 MB) and checks that copy
   with `nxapp_check_package` and `nxsign_verify` against
   `/System/Library/Keys/packages`. A version lower than the installed one is
   refused too, wherever the package came from and also when the newer one is
   installed under another name; there is no override. The same version may
   be installed again. Versions compare as three numbers
   (`nxmanifest_version_compare`). The store's key list and catalogue apply
   to every package as well: a revoked key or a version the store withdrew is
   refused (`nxstore.md`, "What the desktop keeps"). A refusal is shown and
   logged.
3. It shows a dialog with the app, version (for an update both, "Update from
   1.2.0 to 1.3.0"), signer, the declared permissions (for an update the added
   ones first), the app that asked and the bundle id. Only a click on Install continues;
   Cancel, Esc and Enter cancel. Apps cannot send input to the desktop.
4. `nxinstall_package` (`sdk/nxpkg/nxinstall.h`) checks everything again,
   writes the files into `/Applications/.staging-Name.app`, moves an older
   copy with the same `bundle_id` to `/Applications/.previous-Name.app`,
   renames the staging folder to `/Applications/Name.app` and removes the
   old copy. The disk is flushed after each of these steps. Another app
   with the same name is refused; a failure puts the old copy back.
5. Every request, refusal, cancel and install is logged to the serial log
   and `/Library/Logs/install.log`. The app drawer rescans and lists the
   bundle (with its icon) next to the `/apps` programs.

### Removing an app

Only the user can remove an app, in the app drawer: right-click an installed
app, or select it and press Delete, then click Remove in the dialog. Esc and
Enter cancel. There is no NXBus verb for it, so an app can neither remove
another one nor ask for it.

- An app that is open has to be closed first.
- `nxinstall_remove` renames the folder to `/Applications/.removing-Name.app`,
  flushes the disk and deletes it. Files the user saved elsewhere stay.
- Then its App Permissions are forgotten (`desktop/shell/app_remove.c`), in
  this order, so that a removal that fails or is cut leaves the app with
  every rule the user set. A power cut or a disk that cannot save may leave
  rules of an app that is gone: they are forgotten at the next start and
  before every install. A new app is not installed while that cannot be
  saved, so it never gets the permissions of an earlier one. A full disk does
  not stop a removal.
- Programs in `/apps` are part of the system and cannot be removed.
- When the store withdraws an installed version, the desktop shows a
  notification, at start and when a new catalogue arrives. It never blocks
  or removes the app by itself.

### Power cuts and disk errors

`/Applications/Name.app` only ever names a whole bundle that is already on
the disk. After a power cut or a crash at any point of an install the app is
the old version, the new version or, for a first install, not there.

- The desktop calls `nxinstall_recover` as the first thing at every start,
  and an install does the same for its own app: with `Name.app` there, the
  `.staging-` and `.previous-` folders are removed; without it, the previous
  copy gets its name back. A `.removing-` folder is always deleted: a power
  cut during a removal leaves the whole app or none of it.
- A flush that fails before the new copy is in place and saved fails the
  install ("the disk could not save ..."), and the old copy is put back. If
  the disk refuses that too, the dialog asks for a restart, which repairs
  the app. A failure while the old copy is being removed is only a warning.
- This relies on rename leaving the old name, the new name or both, never
  neither. The kernel's FAT driver flushes the drive inside a rename for
  that, and deletes only the name when two names share one folder.
- Limit: FAT has no journal. On a drive that reorders its cached writes, a
  file being written at the cut can use clusters the disk still lists as
  free. That is why the leftovers are removed before the desktop writes
  anything. Files that other programs were writing are not covered.

Tests: `tests/host/install_powercut_test.c` (the real engine and FAT driver
on a simulated disk, cut at every write) and
`scripts/qemu_install_powercut_test.py` (QEMU killed during an update, then
started again); for removing, the same host test and
`scripts/qemu_uninstall_test.py`.


## Not done yet

- Permissions are declared but not enforced.
- Keys can be rotated and revoked with the store's key list, but no image has
  a store root key yet; until then only the image's keys count
  (`config/package-keys/neolyx-release.pub`).
- The dock does not show installed bundles.
- Double-clicking a package in Files does not start an install yet.

The store's signed key list and catalogue: `nxstore.md`.

---

Copyright (c) 2025-2026 KetiveeAI
