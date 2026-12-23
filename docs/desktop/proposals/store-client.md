# Proposal: store client

Stream: S7 (signed packages and app store).
Status: **approved by the owner on 2026-12-23**, with the recommendation on
all 10 decisions in section 11. Being built in the order of section 12;
progress is in the S7 row of `docs/beta/workstreams.md`. No server was set up
or contacted; the public server and the real root and catalogue keys are the
owner's to create.

## 1. Goal

A Store app that lists apps, downloads them and hands them to the install
flow that exists today (`System/Library/Specs/nxpkg.md`). An attacker who
controls the network, or the web server and everything on it, must not be
able to:

- get a package installed that we did not sign,
- hand out an old version with a known hole as if it were current (rollback),
- hide that a newer version or a revocation exists for longer than a set
  time (freeze),
- fill the disk or memory, or stop the desktop.

Not covered: a stolen signing key before we notice (section 5 limits how long
that lasts), a program on the machine that already runs as the system, and
payments, accounts, ratings and third-party developers, which are left out.

### What exists

| Piece | State |
| --- | --- |
| `.nxpkg` with Ed25519 signature, `nxsign_verify` | Works |
| Install through the desktop: NXBus INVOKE `install`, confirm dialog, 32 MB limit | Works |
| Installs survive a power cut | PR #98 |
| `lib/nxhttp`: HTTPS over TLS 1.3, size and time limits, request headers | Works |
| Root certificates on the image (D5) | PR #95 |
| Version check: an older signed package cannot replace a newer one | Step 1 of section 12 |
| Key rotation and revocation | **Missing.** Trust is the `.pub` files on the image |
| Uninstall | **Missing** |

## 2. Files on the server

The server only holds static files. Nothing on it is trusted, HTTPS included:
HTTPS gives privacy on the way and a second barrier, and the signatures decide.

```
/v1/keys.nxk              key list, signed by a root key
/v1/catalogue.nxc         every app in the store, signed by a catalogue key
/v1/icons-<sha256>.bin    all icons in one file
/v1/p/<sha256>.nxpkg      packages, named by the hash of the whole file
```

Icons and packages are named by their hash and never change. One catalogue
holds everything, so files of different ages cannot be mixed: the catalogue
fixes the hash and size of all others.

## 3. Catalogue format (`catalogue.nxc`)

The exact rules, with the details settled while building, are in
`System/Library/Specs/nxstore.md`.

Binary, little-endian, fixed-size records, like `.nxpkg`: there is no text
parser to attack, and every offset can be checked before use.

**Header (96 bytes)**

| Offset | Type | Field | Meaning |
| --- | --- | --- | --- |
| 0 | 4 | magic | `NXCT` |
| 4 | u16 | version | 1 |
| 6 | u16 | flags | 0 |
| 8 | u32 | header_size | 96 |
| 12 | u32 | total_size | Without the signature block |
| 16 | u64 | serial | Goes up by at least 1 with every catalogue |
| 24 | u64 | issued | Unix time |
| 32 | u64 | expires | Unix time, see section 4 |
| 40 | u32 | keys_serial | Oldest key list this catalogue may be used with |
| 44 | u32 | record_count | At most 2048 |
| 48 | u32 | record_off | 96 |
| 52 | u32 | text_off | Right after the records |
| 56 | u32 | text_size | UTF-8 descriptions |
| 60 | u32 | icons_size | At most 8 MiB |
| 64 | 32 | icons_sha256 | |

**App record (640 bytes)**, sorted by `bundle_id`, no duplicates

| Offset | Type | Field | Meaning |
| --- | --- | --- | --- |
| 0 | 128 | bundle_id | The manifest rules of `nxpkg.md` apply to the first four fields |
| 128 | 64 | name | |
| 192 | 32 | version | Current version |
| 224 | 32 | category | |
| 256 | 32 | min_version | Versions below this are withdrawn (section 5) |
| 288 | 64 | developer | |
| 352 | 160 | summary | One line |
| 512 | 32 | package_sha256 | Of the whole signed file |
| 544 | 32 | signer | Key id that must have signed the package |
| 576 | u32 | package_size | Whole signed file, at most 32 MB (the desktop's limit) |
| 580 | u32 | flags | 1 = withdrawn: no longer offered |
| 584 | u32 | min_abi | Kernel ABI needed: major in the high half, minor in the low |
| 588 | 2 × u32 | text_off, text_size | Description, inside the text section |
| 596 | 2 × u32 | icon_off, icon_size | Inside the icon file |
| 604 | 36 | reserved | 0 |

**Signature.** The same 128-byte block and the same Ed25519 scheme as a
package (`sdk/nxpkg/nxsign.h`), appended after `total_size`, with the magic
`NXCS`. The magic is part of the signed message, so a package signature can
never pass for a catalogue signature or the other way round. The key list
uses `NXKS`.

**A reader refuses** a file over 4 MiB, a wrong magic, version, flag or
reserved byte, any gap, overlap or offset outside the file, text that is not
UTF-8 or has control characters, unsorted or duplicate records, and a
signature that is not from a current catalogue key. It is all or nothing: a
bad record refuses the whole file.

## 4. Rollback and freeze

**Rollback of the catalogue.** The desktop keeps the highest `serial` it has
accepted, for the catalogue and for the key list, and refuses a lower one.
The same serial with other bytes is refused and logged. Catalogues are
compared by the key list serial they name first, then by their own serial, so
that a catalogue made after a new key list is always newer than one made with
a key that list revokes. The image ships a key
list and minimum serials, so a new machine is protected back to the image
date.

**Rollback of an app.** At install, for a package from the store or from a
file, the desktop refuses a version that is lower than the installed one or
lower than the catalogue's `min_version`. Versions compare as three numbers,
not as text.

**Freeze.** A catalogue is valid for 14 days and is signed again every week,
changed or not. A key list is valid for 90 days. After that:

- the Store says "The app list is out of date" and offers no installs from it,
- installed apps keep running, and `.nxpkg` files still install with the last
  known revocations. A server that is down must not disable a computer.

**The clock.** Expiry is only as good as the clock, and NeolyxOS has no
network time yet. The client uses the latest of: the hardware clock, the
image's build time, and the newest `issued` it has accepted. A clock set back
therefore cannot revive a list older than one already seen. A catalogue moves
this time at most to the day its key list expires, and what it added is taken
back when its key is revoked; otherwise a stolen catalogue key could make
every list look expired. A clock that is
far ahead makes everything look expired; the message then says to check the
date. A clock that is behind on a machine that has never seen a newer list
weakens freeze protection down to the image date. HTTPS certificates have the
same dependency.

## 5. Keys: rotation and revocation

| Key | Signs | Kept | If it is stolen |
| --- | --- | --- | --- |
| Root (two: one in use, one spare) | The key list, about every 60 days and at every change | Offline, on two separate devices | New image needed |
| Catalogue | The catalogue, weekly | On the build machine | New key list that revokes it, then a catalogue made with that list. The thief can hide updates and offer older, still signed packages, but cannot sign a package |
| Package (today's `neolyx-release`) | Packages | On the build machine, as today | New key list, all packages signed again |

The catalogue and package keys must be different keys, so that the key used
every week cannot sign a program. Both on one machine is a weak point: whoever
takes over that machine has both. Keeping the package key offline as well
closes it, at the cost of a manual step per release (decision 3).

**Key list (`keys.nxk`).** Header of 40 bytes: magic `NXKL`, u16 version, u16
flags, u32 total_size, u32 key_count (at most 16, the limit of `nxsign.h`),
u64 serial, u64 issued, u64 expires. Then one 80-byte record per key: public
key (32), name (32), u8 role (1 catalogue, 2 package), u8 state, 6 reserved
bytes, u64 not_after (0 = none). Then the signature block, by a root key.

| State | Effect |
| --- | --- |
| Active | Trusted for its role |
| Retired | A package it signed is accepted only if the current catalogue lists that exact hash; it signs nothing new |
| Revoked | Nothing it signed is accepted. A key never leaves this state, and the client remembers it even if a later list omits it |

**Rotation.** Publish a list with the new key active next to the old one, sign
with the new key, then retire the old one. Machines that were off for a while
fetch the newest list directly; no step in between is needed. The root public
keys are on the image only (`/System/Library/Keys/store/`), so a new
root key needs a new image.

**The keys on the image** (`/System/Library/Keys/packages/*.pub`) keep working
and are the only trust before the first key list arrives. A revocation in the
list overrides them.

**Withdrawing an app** needs no key change: raise `min_version`, or set the
withdrawn flag. If a withdrawn version is installed, the Store and the desktop
warn the user. Nothing is deleted or blocked from a
distance (decision 6).

**How fast it works.** A machine learns of a revocation when it next fetches
the list. If an attacker blocks that, a stolen catalogue or package key stays
usable on that machine until its key list expires, at most 90 days: from then
on no new catalogue is accepted there until a new key list is.

**The catalogue of a key that was only replaced** (retired, or past its
not_after) offers nothing any more, but its `min_version` and signer rules
hold until the next catalogue, so a rotation never makes a withdrawn version
installable. After a revocation they do not: a thief may have written them.

## 6. Who checks what

The Store is an ordinary app (`/apps/Store`) with network access. It parses
data from the network, so nothing depends on it being honest. The desktop
stays the only installer and makes every decision itself.

| Step | Store app | Desktop |
| --- | --- | --- |
| Fetch files | Yes | Never uses the network |
| Check key list and catalogue | Before showing them | Again, before saving them |
| Keep serials, revoked keys, last good lists | No (cannot write there) | Yes, in `/Library/Store` |
| Check a package's hash and size | After the download | Not needed |
| Check signature, key state, version, program | No | Yes, on the bytes it installs |
| Ask the user | No | Yes, in the dialog apps cannot click |

The desktop saves `/Library/Store/keys.nxk`, `catalogue.nxc` and `state` with
write, flush, rename, flush. `/Library` is writable by system processes only
and readable by apps, so the Store shows the saved copy when offline. A saved
file that is damaged is dropped, and the image's minimums apply again; this is
logged.

**New NXBus verbs** (reserved for the system, like `install`):

- `store-keys` with a path: the desktop reads the file once (at most 64 KiB),
  checks it and saves it.
- `store-catalogue` with a path: the same, at most 4 MiB.

Any app may call them. It gains nothing, because only a newer, correctly
signed file is accepted. They are limited to one call per 10 seconds so they
cannot keep the desktop busy. `install` keeps its form; the version and
revocation checks apply to every caller.

## 7. Download and resume

The Store starts a helper program for each transfer, because
`nxh_request_run()` blocks until the request ends. The helper reports progress
over a pipe, and stopping it cancels the download.

| File | Size limit (`max_body`) | Total time |
| --- | --- | --- |
| Key list | 64 KiB | 60 s |
| Catalogue | 4 MiB | 5 min |
| Icons | `icons_size` | 5 min |
| Package | `package_size` minus what is already there | 1 hour (the library's maximum), then resumed |

Rules for a package:

1. Refuse to start when the disk has too little space: package size, plus the
   unpacked size (about the same, there is no compression), plus a reserve.
   This needs `statfs` (stream S3); until then a full disk is an ordinary
   write error and the partial file is removed.
2. Write to `/Users/Shared/Downloads/.store-<first 16 hash digits>.part`
   through the body callback, flushing every 4 MiB.
3. To resume, send `Range: bytes=<size>-`. Before the first byte is written,
   check in the callback that the status is 206 and `Content-Range` names
   exactly the start and total we expect.
   - 200: the server ignored the range. Start again from zero.
   - 416, a wrong range or a `Content-Encoding`: delete the partial file and
     start again, once.
   - `If-Range` is not needed: a package's address contains its hash, so its
     content cannot change.
4. At the end check the size and the SHA-256 of the whole file as read back
   from disk. This also catches a partial file damaged by a power cut. A
   mismatch deletes the file and allows one new try from zero.
5. Rename to `<Name>-<version>.nxpkg` in the same folder and flush.

Failures are retried after 2, 8 and 30 seconds, then the Store waits for the
user. Redirects are refused (`no_redirects`): the address is ours, and a
redirect would tell another server what is being downloaded. One download runs
at a time. Partial files older than 7 days are removed when the Store starts.

**Blocker.** The kernel's FAT driver searches for each free cluster from the
start of the disk. A write of about 300 KB took minutes on 2026-12-07. That
must be fixed before downloads of real apps are usable.

## 8. Into the existing install flow

1. The download is complete and its hash matches.
2. The Store sends INVOKE `install` with the path. App Permissions gate it as
   "Talk to other apps", as for the Installer.
3. The desktop reads the file once and checks the package and its signature as
   today. New: the key's state, `signer` when the catalogue lists the app, and
   the version rules of section 4.
4. The desktop shows its dialog with app, version, signer, requesting app and
   permissions. New: "Update from 1.2.0 to 1.3.0", and the permissions that
   were added. Only a click on Install continues.
5. The install runs with the power-cut protection of PR #98.
6. The bus reply only says that the dialog is showing. The Store learns the
   result by reading the installed `manifest.npa`, then deletes its download.
   Cancel keeps the download for 7 days.

Updates are never installed silently. A package that is not in the catalogue
but is signed by a trusted package key still installs from a file, as today.

## 9. What the Store shows

- **Apps**: icon, name, developer and one-line summary, by category, with a
  search box. The search runs on the machine, over the saved catalogue.
- **App page**: description, version, size, developer, who signed it, and one
  button: Install, Update, Open, Downloading (percent and Cancel), or "Needs a
  newer NeolyxOS". The permissions are shown in the desktop's dialog, where
  they come from the package itself.
- **Updates**: installed apps with a newer version, and withdrawn ones with
  the warning.
- **States**: offline ("Showing the list from 12 December"), out of date,
  check the date, disk full, damaged download, server not reachable. Each says
  what happened and what to do.
- **Not shown**: ratings, download counts, ads, "recommended for you",
  prices.

All text in the catalogue is plain text; links are not clickable. The
catalogue must follow the owner's content policy (no gambling, crypto, adult or
age-restricted apps). Listing an app is a reviewed change by the owner.

## 10. Hosting and privacy

**Hosting.** Any static web server works if it supports TLS 1.3 (nxtls has
nothing older), HTTP/1.1, IPv4, byte ranges and a certificate from a root in
the Mozilla list.

| Option | For | Against |
| --- | --- | --- |
| Own subdomain on a server the owner runs | Logs under our control; one address for good | We keep it running and pay for traffic |
| Own subdomain on a content delivery network | Handles load, short downtime | The provider sees every request |
| Release files on a code hosting site | No server to run | Their address is built into the image, redirects to other hosts, their logs and rules |

The address is in a read-only file on the image
(`/System/Library/Store/source`), under a domain we own, so the hosting can
move without a new image.

**What the server and others learn**

| Who | Learns |
| --- | --- |
| Server | IP address, time, the files requested, so which app is downloaded or updated, and that the client is NeolyxOS |
| Network, DNS resolver | The host name and the amount of data; the size can hint at which app it is |
| Nobody | Searches, pages viewed, installed apps, account, name, machine details |

This follows from the design: the whole catalogue and all icons are fetched at
once, update checks compare on the machine, and there is no account, cookie,
machine id, query string or report. The User-Agent is `nxhttp/1.0 (NeolyxOS)`
without a version.

IP addresses are personal data under EU law. The Store needs a short privacy
notice before release, and server logs a fixed, short lifetime. The wording for
the EU, India and the USA should be checked by someone qualified.

## 11. Decisions for the owner

All 10 were decided on 2026-12-23 as recommended.

| # | Question | Decision |
| --- | --- | --- |
| 1 | Accept the signed key list and catalogue formats (sections 3 and 5)? | Yes |
| 2 | How long are lists valid? | Catalogue 14 days, signed weekly; key list 90 days. Someone or a job must sign every week, or the Store stops offering installs |
| 3 | Where are the keys kept? | Two root keys offline; catalogue key on the build machine; move the package key offline before the public release |
| 4 | Refuse older versions for packages from files too? | Yes, without an override in the beta |
| 5 | Add the NXBus verbs `store-keys` and `store-catalogue`? | Yes; the desktop must hold this state, since apps cannot be trusted with it |
| 6 | What happens to an installed app that is withdrawn? | Warn and offer removal; never delete or block it remotely. Uninstall has to be built first |
| 7 | Where is it hosted, and under which name? | Own subdomain, static files, on a server the owner runs. Moving to a delivery network later needs no new image |
| 8 | When does the Store contact the server? | Only when it is opened or "Check for updates" is clicked. A daily check would find revocations sooner but tells the server when the machine is in use |
| 9 | Whose apps are listed in the beta? | Only ours, signed with the release key. Third-party developers need their own proposal (identity, review, keys) |
| 10 | How long are server logs kept? | 14 days, IP addresses only for abuse and faults |

## 12. Order of work after approval

Each step is its own pull request with host tests.

1. Version check in `nxinstall_package` and the dialog's update line. Useful
   without a store.
2. Formats: `sdk/nxpkg/nxcatalogue.*`, host tool to build and sign, tests that
   change every byte.
3. Desktop: `/Library/Store`, the two verbs, key states. Tests for rollback,
   expiry, clock and power cuts.
4. Uninstall.
5. Download helper, tested against a local server that cuts, lies about sizes
   and ignores ranges.
6. The Store app, then an end-to-end run in QEMU with test keys and a local
   server.

Needed from other streams: the FAT cluster search and `statfs` (S3), the root
certificates (PR #95). The public server and the real root and catalogue keys
are the owner's to create.
