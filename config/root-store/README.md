# Root certificates shipped with NeolyxOS

`mozilla-roots.pem` holds the root certificates NeolyxOS trusts for HTTPS.
Shipping the Mozilla/CCADB list is owner decision D5 (2026-12-22).
`rebuild_image.sh` checks the file against `mozilla-roots.pem.sha256` and
copies it to `/System/Library/Keys/roots/mozilla-roots.pem`. Programs can
read it there, but ordinary processes cannot write under `/System`.
Programs load it with `nxh_neolyx_load_roots()` (`lib/nxhttp`).

- **Source.** The Mozilla list as packaged by Ubuntu in `ca-certificates`;
  the version is in the first lines of the file. Ubuntu leaves out a few
  roots by its own choice (its changelog names them).
- **Updating.** Run `scripts/update_root_store.sh` on an updated host and
  review the diff, which names every added and removed root. Each change
  decides which servers every NeolyxOS machine trusts, so it goes in its
  own reviewed pull request.
- **Never add** test, company or locally made CAs here.
- **License.** The certificate list is MPL-2.0 (Mozilla).

## Known limits

- **It ages with the image.** There is no update channel for roots yet, so
  a root Mozilla removes stays trusted until the next image. Refresh the
  file before every release.
- **Partial distrust is lost.** Mozilla distrusts some CAs only for
  certificates issued after a given date. The PEM format cannot carry
  that rule, so nxtls accepts such certificates.
- **No revocation checks** (CRL, OCSP) in nxtls.
- nxtls refuses roots that use algorithms it does not support; the loader
  skips and counts them.
