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

## What the desktop keeps

Only the desktop decides (`sdk/nxpkg/nxstore.h`; `desktop/shell/store_state.c`
connects it). Apps can read these files, not write them.

| Path | What | Written by |
| --- | --- | --- |
| `/System/Library/Keys/store/*.pub` | root keys, at most 4 | the image |
| `/System/Library/Store/source` | the server's address, one `https://` line | the image |
| `/System/Library/Store/keys.nxk` | optional first key list | the image |
| `/System/Library/Store/minimums` | lines `built <unix time>`, `keys-serial <n>`, `catalogue-serial <n>` | the image |
| `/Library/Store/keys.nxk`, `catalogue.nxc` | the newest accepted files | the desktop |
| `/Library/Store/state` | what may never go back | the desktop |

An app hands over a downloaded file with NXBus INVOKE `store-keys` or
`store-catalogue` and its path under `/Users`. The answer is
`NXB_INVOKED_SYSTEM` when the file is in use now (or was already), or:

| Code | Meaning |
| --- | --- |
| `-NXB_EPERM` | not signed as it must be, older than the accepted one, or it needs a newer key list |
| `-NXB_EAGAIN` | the same program used this verb less than 10 seconds ago |
| `-NXB_ENOENT`, `-NXB_EINVAL`, `-NXB_EMSGSIZE` | no such file, a path outside `/Users`, or empty or too large |
| `-NXB_ENOMEM` | out of memory, or the disk could not save it |
| `-NXB_ENOEXEC` | this system has no store root key |

The reason is in `/Library/Logs/install.log`.

**State file.** Little-endian: `NXSS`, u16 version 2, u16 0, u64 key list
serial, SHA-256 of that file, u64 catalogue serial, SHA-256 of that file, u64
key list serial which that catalogue names, u64 newest `issued` of a key list,
u64 newest `issued` of a catalogue and the id of the key that signed it, u32
number of revoked keys (at most 256), 12 bytes 0, then 32 bytes per revoked key id, then the SHA-256 of everything before. A
damaged state is dropped, logged and made again from the saved lists and the
image's minimums. A key list that would revoke more than 256 keys in all is
refused, so that none is forgotten.

**Saving.** `X.new` is written and flushed, `X` becomes `X.old`, `X.new`
becomes `X`, flushed, `X.old` is removed. The list is saved before the state.
At start the desktop ends whatever a power cut interrupted, before anything
else writes.

**Order.** A key list is newer when its serial is higher. A catalogue is newer
when the key list it names (`keys_serial`) is newer, or that is the same and
its own serial is higher. Something older is refused, and so are other bytes
with the same serials.

**Time** is the latest of the hardware clock, the image's build time and the
newest `issued` accepted. A newer key list that has already expired is still
accepted, because its revocations count, but nothing is offered from it. A new
catalogue is refused when the key list has expired, or would have on the
catalogue's `issued`; so a catalogue never moves the time past that day.

**A stolen catalogue key** ends with a key list that revokes it: its catalogue
and its part of the time are dropped, and a catalogue that names the new key
list is accepted whatever serial the thief used. That catalogue has to be made
after the new key list; `nxstore build` names the key list in its folder.

**A replaced catalogue key** (retired, or past its not_after): nothing is
offered from its last catalogue, which goes on refusing packages and warning
about withdrawn apps until a newer one is there. Keep the key in the list as
retired until then: a catalogue whose key is not listed cannot be checked and
is dropped.

**Packages.** The keys of `/System/Library/Keys/packages` and the list's
package keys are trusted, except revoked ones and any key the list names for
the catalogue. A package of a retired key, or of one past its not_after, is
accepted only when the current catalogue lists exactly that file. If the
catalogue lists the app, the package must be signed by the key it names and
must not be below min_version. These rules hold for every caller and every
file, also after the lists have expired or the catalogue's key was replaced.

## Downloading

`/bin/store-fetch` (`desktop/apps/Store.app/fetch`) downloads one file for the
Store. It takes the server's address from the image, never from its caller,
and trusts only the image's web roots:

```
store-fetch keys
store-fetch catalogue
store-fetch icons   SHA256 SIZE
store-fetch package SHA256 SIZE NAME-VERSION.nxpkg
```

Files go to `/Users/Shared/Downloads`: `.store-keys.nxk`,
`.store-catalogue.nxc`, `.store-icons-<16 hash digits>.bin`, or the package's name (`NAME-2`
and so on when another file has it). Its output is one line per event:
`progress DONE TOTAL`, `retry SECONDS`, `done PATH`, `failed WORD`, with WORD
one of `argument`, `offline`, `certificate`, `server`, `damaged`, `full`,
`disk`, `stopped`.

- A file with a hash is written to `.store-<16 hash digits>.part`, with a
  `.note` that holds its start time and final name. It is flushed every 4 MiB,
  goes on where it was after a cut, a stop or a power cut, and gets its name
  only after its size and SHA-256 are right as read back from the disk.
- An answer is refused unless its status, range, length and encoding are
  exactly what was asked for. Redirects are refused. A server that ignores the
  range makes it start again. After a wrong answer or wrong bytes it starts
  again once.
- Lost connections are tried again after 2, 8 and 30 seconds.
- A package needs free space for itself, its installed copy and 8 MiB.
- Its own downloads that nobody touched for 7 days are deleted at the next
  start; a file that has changed since is left alone.

`fetch_client.h` starts the program and reads its lines.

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

How the owner opens the real store: `docs/beta/store-setup.md`.

Tests: `tests/host/nxcatalogue_test.c` (every byte changed, every field set to
bad values and signed again, random damage) and
`tests/host/nxstore_tool_test.sh`.

---

Copyright (c) 2025-2026 KetiveeAI
