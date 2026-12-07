# Package signing keys trusted by NeolyxOS

`rebuild_image.sh` copies every `*.pub` file here into
`/System/Library/Keys/packages/` on the image. The desktop installs only
packages signed by one of these keys (System/Library/Specs/nxpkg.md,
"Signatures").

- Only public keys (`nxpkg-ed25519-public ...`) belong here. Secret keys
  (`*.key`) never enter the repository or the image.
- Adding or removing a key changes which apps every NeolyxOS machine will
  install: the owner decides, in its own reviewed change.
- No release key is committed yet. Test images trust throwaway keys instead:
  `scripts/make_test_packages.sh DIR`, then
  `NEOLYX_TEST_PACKAGES=DIR ./rebuild_image.sh`.
