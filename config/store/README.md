# What the image trusts for the store

`rebuild_image.sh` copies this folder onto the image
(System/Library/Specs/nxstore.md, "What the desktop keeps"):

| Here | On the image |
| --- | --- |
| `roots/*.pub` | `/System/Library/Keys/store/` |
| `source` | `/System/Library/Store/source` |
| `keys.nxk` | `/System/Library/Store/keys.nxk` |
| `minimums` | added to `/System/Library/Store/minimums` |

- There is no root key yet, so the store is not set up on any normal image and
  every list is refused. The owner creates the keys.
- Only public keys belong here. Secret keys never enter the repository.
- Adding a root key decides who can name the keys every NeolyxOS machine
  trusts: the owner decides, in its own reviewed change.
- Test images use another folder of the same shape:
  `NEOLYX_TEST_STORE=DIR ./rebuild_image.sh`.
