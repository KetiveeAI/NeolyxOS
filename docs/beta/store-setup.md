# Opening the store: keys, server, weekly signing

For the owner. Until these steps are done, the Store on every image says "The
store is not open yet" and contacts nobody. Formats and rules:
`System/Library/Specs/nxstore.md`; decisions: section 11 of
`docs/desktop/proposals/store-client.md`.

## 1. Make the keys (once)

```bash
make -f sdk/package.mk -C sdk nxpkg-tool nxstore-tool
```

`sdk/tools/nxpkg/nxpkg keygen NAME` writes `NAME.key` (secret) and `NAME.pub`.

| Key | How many | Where the secret half lives |
| --- | --- | --- |
| Root | 2 | Offline, on two separate media kept in different places. Make them on a computer without a network connection. Needed only every 90 days and in an emergency |
| Catalogue | 1 | On the build machine, outside the repository, readable by one account. Used every week |
| Package (exists: `config/package-keys/neolyx-release.pub`) | 1 | On the build machine now; move it offline before the public release. It has no backup yet (ops #218) |

- Never put a `.key` file into the repository, a chat, a ticket or the
  server's folder.
- If one root key is lost, the other still works. If both are lost, images in
  use can never get new keys: back both up before the first image ships.

## 2. Tell the image (once, a reviewed pull request)

- `config/store/roots/`: both root keys' `.pub` files.
- `config/store/source`: one line, for example `https://store.example.org`. A
  name under a domain you own, because it is built into every image.
- `config/store/keys.nxk`: the first key list (step 3).
- `config/store/minimums`: `keys-serial N` and `catalogue-serial N`, the
  serials in use when the image is made. Raise them with every image.

## 3. Sign the key list (every 90 days at the latest)

`keys.txt`, next to the public keys:

```
catalogue active neolyx-catalogue catalogue.pub
package   active neolyx-release   neolyx-release.pub
```

```bash
sdk/tools/nxstore/nxstore keys keys.txt -k ROOT.key -o v1/keys.nxk
```

The list is valid for 90 days. Sign the next one after about 60. If a key is
stolen, set its state to `revoked`, sign and upload at once: a revocation is
remembered by every machine that sees it and cannot be undone.

After every new key list, build and upload the catalogue again (step 4) from
the folder that holds the new list. After a stolen catalogue key this is what
opens the store again: machines take a catalogue that names the newer key
list, whatever the thief had signed. To replace a key that was not stolen, set
the old one to `retired` and leave it in the list.

## 4. Sign the catalogue (every week)

`store.txt` has one block per app; its lines are explained at the top of
`sdk/tools/nxstore/main.c`:

```
app Calculator-1.0.0.nxpkg
developer NeolyxOS
summary A calculator
description Adds, subtracts, multiplies and divides.
```

```bash
sdk/tools/nxstore/nxstore build store.txt -k CATALOGUE.key --roots config/store/roots -o v1
sdk/tools/nxstore/nxstore check v1 --roots config/store/roots
```

- A catalogue is valid for 14 days. Without a new one, the Store stops
  offering installs. Apps that are installed keep working.
- Keep the signed files: the tool takes the next serial from the file it
  replaces. A lower serial is refused by every machine.
- To withdraw a bad version, set `min-version`; to withdraw an app, add
  `withdrawn`. Machines warn their users and delete nothing.
- Listing an app is your decision each time, under the content policy (no
  gambling, crypto, adult or age-restricted apps).

## 5. What the server must do

Static files only; no program, database or account.

| Path | File |
| --- | --- |
| `/v1/keys.nxk` | key list |
| `/v1/catalogue.nxc` | catalogue |
| `/v1/icons-<sha256>.bin` | icons |
| `/v1/p/<sha256>.nxpkg` | packages |

- TLS 1.3, HTTP/1.1 and IPv4, with a certificate from an authority in the
  Mozilla list (`config/root-store`). Renew it automatically.
- Byte ranges (`Range: bytes=N-` answered with 206 and `Content-Range`) and a
  `Content-Length` on every answer.
- No compression (`Content-Encoding`), no redirects, no login page.
- `keys.nxk` and `catalogue.nxc` must not be cached for long (minutes). The
  other files never change and may be cached for good.
- Upload in this order: packages, icons, `keys.nxk`, then `catalogue.nxc`.
  Keep replaced packages and icons for 14 days, while old catalogues count.
- Delete logs after 14 days, and use IP addresses only against abuse and
  faults (decision 10). Publish the privacy notice of section 10 first.

## 6. Before the first release

1. Build an image with step 2 done and run `scripts/qemu_store_test.py` and
   `scripts/qemu_store_app_test.py` on an image without it: they bring their
   own keys and server.
2. Open the Store on a real machine, install an app, and update it.
3. Put a reminder in two calendars for the weekly signature, or run it as a
   job on the build machine. Nothing in this repository does it.
