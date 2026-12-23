# NeolyxOS UEFI loader

`BOOTX64.EFI` is the first NeolyxOS program a PC runs. It shows the logo and
the boot menu, loads `kernel.bin` and `desktop.elf` from the boot volume, and
starts the kernel with a `NeolyxBootInfo` (see `main.c`).

It is built from our own code only: no gnu-efi, EDK2 or other library. The
design is in `docs/kernel/proposals/beta-loader-without-gnu-efi.md`.

## Files

| Path | What it is |
|------|------------|
| `main.c`, `graphics.c`, `boot_menu.c`, `logo.h` | The loader |
| `include/nxefi/` | UEFI types, tables, protocols and GUIDs, from the UEFI specification |
| `lib/` | Print, memory, strings, device path of a file |
| `nxefi.ld`, `nxefi.mk` | Linker script and make rules for UEFI programs |
| `../tools/elf2pe/` | Turns the linked ELF into the PE file the firmware loads |
| `hello/` | Test programs for the parts above |
| `BOOTX64.EFI` | The last committed build, for machines without GCC |

The other files here (`Makefile_simple`, `main_simple.c`, `boot.c`, `test.c`,
`efilib.c`, `config.c`, `nxfs.c`, `elf.h`, `linker.ld`, `inc/`,
`test_compile.bat`) are early prototypes. Nothing builds them.

## Build

GCC and binutils are enough:

```bash
make            # BOOTX64.EFI
make check      # also: no third-party code, and a second build is identical
```

`build_all.sh` runs this and stops if it fails.

## Test

- `scripts/run_host_tests.sh`: `nxefi_headers_test`, `nxefi_lib_test`, `elf2pe_test`
- `scripts/qemu_efi_hello_test.sh`: the test programs on OVMF, also moved to
  another address
- `scripts/qemu_run.sh --machine q35 --flag diagnose.flg`: boot to the desktop
  with the diagnostics page
