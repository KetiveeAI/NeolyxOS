# Store files: key list and catalogue

Format version: 1. Design and reasons: `docs/desktop/proposals/store-client.md`
(approved by the owner on 2026-12-23). Reader and writer:
`sdk/nxpkg/nxcatalogue.h`, used by the desktop, the Store app and the host tool.

## On the server

```
/v1/keys.nxk              key list, signed by a root key
/v1/catalogue.nxc         every app in the store, signed by a catalogue key
/v1/icons-<sha256>.bin    all icons in one file
/v1/p/<sha256>.nxpkg      signed packages
```

Hashes are SHA-256 in lowercase hex over the whole file. The files with a hash
in their name never change. The server is not trusted.

All numbers are little-endian. Text is UTF-8 without control characters
(line breaks included) and without characters that change the text
direction. Text in a fixed field ends with a zero byte and only zeros follow.

## Key list (`keys.nxk`), at most 64 KiB

Header, 40 bytes:

| Offset | Type | Field | Rule |
| --- | --- | --- | --- |
| 0 | 4 | magic | `NXKL` |
| 4 | u16 | version | 1 |
| 6 | u16 | flags | 0 |
| 8 | u32 | total_size | 40 + 80 × key_count |
| 12 | u32 | key_count | 1 to 16 |
| 16 | u64 | serial | Above 0, goes up with every list |
| 24 | u64 | issued | Unix time, above 0 |
| 32 | u64 | expires | After issued, at most 90 days after it |

One record of 80 bytes per key:

| Offset | Type | Field | Rule |
| --- | --- | --- | --- |
| 0 | 32 | public key | Ed25519. No key twice, so no key has two roles; no root key |
| 32 | 32 | name | Letters, digits, space, `.`, `_`, `-` |
| 64 | u8 | role | 1 catalogue, 2 package |
| 65 | u8 | state | 1 active, 2 retired, 3 revoked |
| 66 | 6 | reserved | 0 |
| 72 | u64 | not_after | Unix time of the last second it is used, 0 = none |

Then the signature block of `nxpkg.md` with the magic `NXKS`, by a root key.

## Catalogue (`catalogue.nxc`), at most 4 MiB

Header, 96 bytes:

| Offset | Type | Field | Rule |
| --- | --- | --- | --- |
| 0 | 4 | magic | `NXCT` |
| 4 | u16 | version | 1 |
| 6 | u16 | flags | 0 |
| 8 | u32 | header_size | 96 |
| 12 | u32 | total_size | File size without the signature block |
| 16 | u64 | serial | Above 0, goes up with every catalogue |
| 24 | u64 | issued | Unix time, above 0 |
| 32 | u64 | expires | After issued, at most 14 days after it |
| 40 | u32 | keys_serial | Oldest key list it may be used with |
| 44 | u32 | record_count | At most 2048 |
| 48 | u32 | record_off | 96 |
| 52 | u32 | text_off | 96 + 640 × record_count |
| 56 | u32 | text_size | total_size - text_off |
| 60 | u32 | icons_size | At most 8 MiB |
| 64 | 32 | icons_sha256 | All zero when icons_size is 0 |

One record of 640 bytes per app, sorted by `bundle_id` as bytes, none twice:

| Offset | Type | Field | Rule |
| --- | --- | --- | --- |
| 0 | 128 | bundle_id | As in `manifest.npa` |
| 128 | 64 | name | As in `manifest.npa` |
| 192 | 32 | version | As in `manifest.npa` |
| 224 | 32 | category | As in `manifest.npa` |
| 256 | 32 | min_version | Versions below it are withdrawn. Not above `version`, unless the app is withdrawn |
| 288 | 64 | developer | Not empty |
| 352 | 160 | summary | One line, may be empty |
| 512 | 32 | package_sha256 | Not zero |
| 544 | 32 | signer | Key id (SHA-256 of the public key) that must have signed the package |
| 576 | u32 | package_size | Whole signed file, at most 32 MiB |
| 580 | u32 | flags | 1 = withdrawn, others 0 |
| 584 | u32 | min_abi | Kernel ABI, major × 65536 + minor |
| 588 | 2 × u32 | description | Offset inside the text section, size |
| 596 | 2 × u32 | icon | Offset inside the icon file, size (0 = no icon) |
| 604 | 36 | reserved | 0 |

The descriptions follow each other in the order of the records, from offset 0
to text_size without a gap, and so do the icons. Nothing in the file can
therefore go unnamed or be used twice.

Then the signature block with the magic `NXCS`, by a key that the current key
list names as an active catalogue key.

## Reading

A reader checks the size and the signature first, then the header, then every
record. One bad byte refuses the whole file. `nxkeys_open` and `nxcat_open` do
that; they do not decide whether a file is expired or older than one seen
before. That is the desktop's job, because it needs a state and a clock.

A catalogue that names a newer key list than the reader has is answered with
`NXCAT_ERR_NEEDS_KEYS`: fetch `keys.nxk` first.

## Making the files

```
make -f sdk/package.mk -C sdk nxstore-tool nxpkg-tool
sdk/tools/nxstore/nxstore keys  KEYS.txt  -k ROOT.key      -o DIR/keys.nxk
sdk/tools/nxstore/nxstore build STORE.txt -k CATALOGUE.key --roots ROOTS -o DIR
sdk/tools/nxstore/nxstore check DIR --roots ROOTS
```

The text formats are described at the top of `sdk/tools/nxstore/main.c`. Each
run gives the file a serial one above the one it replaces. `build` writes the
packages and icons first and the catalogue last, so a server can serve the
folder while it is updated.

Tests: `tests/host/nxcatalogue_test.c` (every byte changed, every field set to
bad values and signed again, random damage) and
`tests/host/nxstore_tool_test.sh`.

---

Copyright (c) 2025-2026 KetiveeAI
