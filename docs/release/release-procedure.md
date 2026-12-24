# Making a release

**Owner of this page:** stream S10. For RC1, RC2 and the public beta. Dates:
`docs/beta/workstreams.md`. What must be true first: `docs/beta/rc1-checklist.md`.

`scripts/make_release.sh` builds and checks a candidate. It never tags, signs,
uploads or publishes. Those steps are the project owner's (step 4 onwards).

## 1. Before you start

- Every row in section 1 of the RC1 checklist is Met, or the owner has
  accepted what is left.
- The commit is on `main` and its CI is green.
- The build machine has GCC 15, the REOX checkout (`sdk/toolchain.env`), QEMU,
  OVMF and mtools, 5 GB free in `/var/tmp`, and 10 GB of free memory. The full
  checks start one VM after another, the largest with 4 GiB. Before each step the
  script waits up to 90 minutes for other VMs; then it counts the step as failed.
- Ports 8080 and 8443 on 127.0.0.1 are free.

## 2. Build and check

```bash
git fetch origin
```

```bash
scripts/make_release.sh --label beta-rc1 --commit origin/main
```

The script clones the commit into a new folder, so nothing uncommitted and no
old build file can get in. In `build/release/beta-rc1/` it leaves:

| File | What it is |
| --- | --- |
| `neolyxos-beta-rc1.img` | the image; only there when every check passed |
| `neolyxos-beta-rc1.img.sha256` | its SHA-256 |
| `kernel.elf` | symbols of this kernel. Keep it: `scripts/symbolize.sh` needs it to read a crash report |
| `build-record.md` | commit, tools, checksums, every check with its result |
| `logs/` | the output of each step |

What the full checks are: the loader is built from this commit and has only our
own code; every listed program is on the image; only the keys in `config/` are
trusted; no test account, Setup marker or path of the build machine is on it;
the syscall registry; the regression with the `low` and `normal` machines (host
tests included); Setup and sign-in; Shut Down and Restart; a power cut during an
install; removing an app; the desktop after a crash; the store with a local server.

**If a check fails**, no image is written. Read its log and fix the cause in a
pull request. Don't run it again until it passes by chance: a check that fails
only sometimes is a problem to understand before a release. The next try needs
an empty output folder, so the record of the failed one is kept.

`--checks quick` is for trying the script. Its record says "NOT A CANDIDATE".

## 3. Look at it by hand

The checks never look at the screen as a person does. Start a copy of the image
(the command is in the release notes) and go through: Setup from the first page
to the desktop, Files, Notes (write, close, open again), Terminal, Settings, an
app from the drawer, lock and unlock, Restart, and F2 with NeolyxOS Rescue.

Then update the checklist, add the build record under `report/`, and correct the
release notes (`docs/release/beta-release-notes.md`): commit, date, SHA-256 and
the known limits.

## 4. Owner: decide

Go or no-go, from the build record, the checklist and the known limits. The next
steps make something public. A tag or a download that others have used can't be
taken back.

## 5. Owner: tag

Tag exactly the commit in the build record. Names: `v1.0.0-beta-rc.1`,
`v1.0.0-beta-rc.2`, `v1.0.0-beta.1`. (Proposed; the system itself reports
version 1.0.0 and has no beta marking.)

```bash
git tag -s v1.0.0-beta-rc.1 COMMIT -m "NeolyxOS beta RC1"
```

```bash
git push origin v1.0.0-beta-rc.1
```

`-s` signs with your own Git key. Use `-a` if you have none.

## 6. Owner: sign the checksum

Anyone who can change the download can also change the checksum beside it, so
the checksum needs a signature. No key for this exists yet, and which kind to
use is not decided. Do not use the app signing key: images trust that one to
install software.

## 7. Owner: publish

Create the GitHub release as a **draft** and a **pre-release** first, from the
tag, with the release notes. Attach the image, the `.sha256` and its signature.
Download the image from the draft, check it, and only then publish:

```bash
sha256sum --check neolyxos-beta-rc1.img.sha256
```

Keep the whole output folder, `kernel.elf` included, in a place with a backup.

Before the first public image, also:

- the licence and the fonts in the public repository
  (checklist, item 17);
- a backup of the app signing key (item 18);
- the store, if it should be open on day one: its keys and address are built
  into the image (`docs/beta/store-setup.md`), so this comes **before** step 2.

## 8. When something is wrong afterwards

Mark the GitHub release with the problem at the top of its notes, or take the
download away. Never replace an image under the same name: fix it on `main` and
make a new candidate with a new name and tag. NeolyxOS cannot update itself:
users get a fix by downloading a new image, and their files stay on the old disk.
