# Package signing keys trusted by NeolyxOS

`rebuild_image.sh` copies every `*.pub` file here into
`/System/Library/Keys/packages/` on the image. The desktop installs only
packages signed by one of these keys (System/Library/Specs/nxpkg.md,
"Signatures").

- Only public keys (`nxpkg-ed25519-public ...`) belong here. Secret keys
  (`*.key`) never enter the repository or the image.
- Adding or removing a key changes which apps every NeolyxOS machine will
  install: the owner decides, in its own reviewed change.
- `neolyx-release.pub` is the release key (generated 2026-12-07, owner
  approved). Its secret half is kept on the build machine in
  `/me/srv/neolyx-package-keys/neolyx-release.key` (mode 600), outside the
  repository, the image and CI. Sign a release package with:
  `sdk/tools/nxpkg/nxpkg sign App.nxpkg -k /me/srv/neolyx-package-keys/neolyx-release.key -o App-signed.nxpkg`
- Test images can also trust throwaway keys:
  `scripts/make_test_packages.sh DIR`, then
  `NEOLYX_TEST_PACKAGES=DIR ./rebuild_image.sh`.
