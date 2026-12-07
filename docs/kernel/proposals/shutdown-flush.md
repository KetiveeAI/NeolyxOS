# Proposal: Shut Down and Restart that save files and turn the machine off

Status: **approved by the owner 2026-12-07 (P1, P2 and P3 as written);
implemented.** Tests: `tests/host/acpi_power_test.c`,
`tests/host/power_flow_test.c`, `scripts/qemu_power_test.sh`.
Stream: S9 (platform and boot), beta gap "Shutdown powers off and flushes
files". Audited against `main` at fcacb0b (2026-12-07).

## What happens today

| Piece | Where | What it does today |
| --- | --- | --- |
| Desktop power menu | none | There is no Shut Down or Restart in the desktop. The only caller is Terminal's `sys shutdown` / `sys reboot` (`desktop/shell/views/shell_view.c`), which calls syscall 101 / 100. Settings' "Restart..." and "Shut Down..." buttons (`desktop/apps/Settings.app/panels/about_panel.c`) are legacy and not wired. |
| `shutdown` (101) | `kernel/src/core/syscall.c` `sys_shutdown_impl` | Needs `PRIV_SYSTEM`, then `cli; hlt` forever. Never powers off, flushes nothing. |
| `reboot` (100) | same file, `sys_reboot_impl` | Needs `PRIV_SYSTEM`, then a triple fault (null IDT + `int3`). Flushes nothing. `cmd` is ignored. |
| Privilege check | `syscall_has_priv()` | Compares a single global `current_priv`, which starts at `PRIV_USER` and is only raised by `syscall_elevate()`, which nothing calls. **So 100 and 101 always return `-EPERM`**; the Terminal shows "needs a system capability". |
| `power_shutdown` / `power_reboot` | `kernel/src/core/power.c` | Not called by the syscalls. Shutdown writes 0xFE to the 8042 (a *reset*, not power-off); the ACPI write is commented out. PM1a_CNT is hard-coded to 0x404 and SLP_TYP S5 to 0, both wrong for QEMU (0x604) and most PCs. |
| `graceful_shutdown.c` | `kernel/src/core/` | Phased shutdown skeleton made of weak stubs. **Not in the build** (`kernel/Makefile` has no `graceful_shutdown.o`). |
| ACPI driver | `kernel/src/drivers/acpi/` | Table parser and PM code. **Not in the build.** |
| Terminal (kernel shell) `sys shutdown` | `kernel/src/shell/terminal.c` | Writes 0x2000 to 0xB004 and 0x604. QEMU-only, no flush. Kernel shell, not reachable from the desktop. |
| RSDP | `boot/main.c` -> `NeolyxBootInfo.acpi_rsdp` -> `g_boot_info` | Passed to the kernel and printed; nothing reads the tables. |
| ACPI table memory | `kernel/src/mm/pmm.c` | `UEFI_ACPI_RECLAIM` ranges are handed to the page allocator at `pmm_init`, so the FADT and DSDT can be overwritten after boot. Anything we need from them must be read before `pmm_init`. |
| VFS | `kernel/src/fs/vfs.c` | Fixed `mounts[VFS_MAX_MOUNTS]` table, each with `fs_type->sync`. No `vfs_sync_all`. |
| FAT32 (the boot volume, where `/System/Config` lives) | `kernel/src/fs/fat.c` | Writes through: every sector goes to `ahci_write` at once; no cached FAT or FSInfo. `fat_sync` returns OK. |
| NXFS | `kernel/src/fs/nxfs.c` | Bitmaps, inodes and data write through, but the superblock's `free_blocks` / `free_inodes` change only in memory; `nxfs_sync` is a TODO. |
| `bcache` | `kernel/src/fs/bcache.c` | Write-back cache with `bcache_sync`, but no filesystem uses it. |
| AHCI | `kernel/src/drivers/ahci.c` | `ahci_flush(port)` sends FLUSH CACHE EXT (0xEA). Nothing calls it, so the drive's volatile write cache is never flushed. All mounts today are AHCI (ESP at port 0, NXFS via `ahci_block`). |
| NVMe / ATA PIO | `kernel/src/drivers/storage/` | NVMe flush via `nxstor_kdrv` (weak `nvme_flush`); `nvme_block_flush` is a stub. Nothing mounts on them today. |
| `fsync` (36) | `docs/kernel/proposals/beta-process-abi.md` 6.7 | Approved 2026-11-01, not implemented. |
| Settings save | `desktop/lib/nxsec_platform.c` | `<path>.new`, read back, remove old, rename. No flush, so a power cut after "saved" can lose it (`docs/STATUS.md`). |

Scheduling: one CPU, kernel code is not preemptible (`docs/STATUS.md`).
So once the shutdown syscall is running, no other process can write until
it returns; the flush cannot race a writer.

## Design

### 1. Flush (no ABI change)

New `kernel/src/fs/vfs_sync.c` (or inside `vfs.c`):

```c
/* Sync every mounted filesystem, then flush the cache of every disk under
 * them. Returns 0, or -EIO when any step failed; every failure is logged
 * with the mount path. Never stops early: a failure on one volume does
 * not skip the others. */
int vfs_sync_all(nx_sync_report_t *out);
```

- For each mount: `fs_type->sync(mount)` if present.
- `nxfs_sync`: write the superblock (`nxfs_update_superblock`), so free
  counts match the bitmaps.
- Then flush every disk cache: `ahci_flush(port)` for each AHCI port with a
  drive (new `ahci_flush_all()`), NVMe Flush where a controller is up. A
  device with no flush command is logged once, not treated as an error (the
  `fsync` spec says the same).
- The report says how many volumes and disks were flushed and which failed,
  so the caller can show it.

`ahci_flush` also gets the error bits checked (`TFD.ERR`, `IS.TFES`) and the
timeout made explicit; today a timeout after the loop ends is reported, but
an error status on completion is not.

### 2. ACPI power-off and reset (no ABI change, one boot-flow step: P3)

New `kernel/src/core/acpi_power.c`, split into pure parsing (host-tested)
and port I/O:

- `acpi_power_capture(rsdp)` runs **once, before `pmm_init`** (see P3). It
  validates the RSDP (signature, checksum, revision), follows XSDT (or RSDT),
  finds `FACP`, checks every table's signature, length and checksum and that
  it lies below 4 GB, then copies what shutdown needs into a small static
  struct: PM1a/PM1b control ports, SMI_CMD and ACPI_ENABLE, the reset
  register (FADT 2.0+, `RESET_REG_SUP` flag) and value, and `SLP_TYPa/b` for
  S5 from the DSDT's `\_S5_` package. Each field is logged; anything missing
  or invalid is logged and left unset. It never writes to hardware.
- `\_S5_` is found by scanning the DSDT AML for `NameOp "_S5_" PackageOp`
  and decoding the first two elements (BytePrefix, ZeroOp, OneOp or a raw
  byte). This is the standard approach without an AML interpreter; it is
  bounds-checked against the table length.

Power-off order:

1. ACPI S5: enable ACPI first if `SCI_EN` is clear and SMI_CMD/ACPI_ENABLE
   are set (wait up to 1 s for SCI_EN), then write
   `SLP_TYPa << 10 | SLP_EN` to PM1a_CNT (and SLP_TYPb to PM1b_CNT if
   present). Wait 100 ms.
2. Emulator ports, only if still running: QEMU PIIX/ICH9 (`0x604 <- 0x2000`),
   Bochs/old QEMU (`0xB004 <- 0x2000`), VirtualBox (`0x4004 <- 0x3400`).
3. Halt: log `[POWER] could not power off: it is now safe to turn off the
   computer`, draw the same text on the framebuffer, `cli; hlt` forever.

Reset order:

1. ACPI reset register, if the FADT has one and `RESET_REG_SUP` is set
   (system I/O space only; memory-space reset registers are logged and
   skipped).
2. PCI reset control `0xCF9`: write `0x02`, then `0x06`.
3. 8042 keyboard controller pulse (`0x64 <- 0xFE`), after waiting for its
   input buffer to empty.
4. Triple fault (null IDT, `int3`), as today.

Each step is logged before it runs, so a machine that stops at a step says
which one.

### 3. Syscalls 100 and 101 (P1, P2)

```c
#define NX_POWER_FORCE  0x1u   /* power off / restart even if the flush failed */

int64_t shutdown(uint32_t flags);   /* 101: was shutdown(void) */
int64_t reboot(uint32_t flags);     /* 100: "cmd" was ignored; now flags */
```

- Unknown flag bits: `-EINVAL`. Caller not allowed: `-EPERM` (P1).
- Runs `vfs_sync_all`. If it failed and `NX_POWER_FORCE` is not set, returns
  `-EIO` and **nothing is turned off**, so the desktop can tell the user
  which volume failed and ask "Shut down anyway?". With the flag, or after a
  clean flush, it does not return.
- Both are already `NX_FLAG_AUDIT`, so every call is in the audit log.

The only callers are the Terminal (`shell_view.c`) and `sdk/libc`
(`nxsys_shutdown(void)`, `nxsys_reboot(int)`); both are updated in the
same PR. A new header `kernel/include/core/nx_power.h` (fixed-width types,
no kernel includes, like `nx_file.h`) holds the flag.

### 4. `fsync` (36), as already approved

Implemented exactly as `beta-process-abi.md` 6.7 says: sync the fd's mount
and flush its disk; pipes, PTYs, log and null return 0; `-EBADF`, `-EIO`.
Wrappers `nx_fsync` in `desktop/include/nxsyscall.h` and `sdk/libc`.
No new sign-off needed; this note is only so S3 knows it landed here.

`nxsec_file_write` (Settings, app policy) then calls `fsync` on
`<path>.new` before the remove and on `<path>` after the rename. A failed
flush makes the save fail and is logged and shown like any other failed
save.

### 5. Desktop power menu (userspace, no ABI change)

- A NeolyxOS menu at the left of the menu bar with "About This System",
  "Restart..." and "Shut Down...".
- Each asks for confirmation with `nxglass_dialog`, then calls the syscall.
- On `-EIO`: a dialog "Some files could not be saved to disk. Shut down
  anyway?" (Cancel is the default). On `-EPERM` or any other error: a
  dialog with the reason; nothing else happens.
- The Terminal's `sys shutdown` / `sys reboot` use the same path.

Out of scope here (follow-ups): asking running apps to save first (NXBus
`sys.power` topic), Settings' scheduled shutdown, sleep (S3).

## Decisions for the owner

**P1. Who may shut down and restart?** Proposal: any process the kernel
started with `PROC_FLAG_SYSTEM`, which today is only the desktop. This is
the same gate `fb.present` uses (`kernel/src/core/nx_fb.c`). Programs the
desktop launches do not get the flag. The table entry changes from
`PRIV_SYSTEM` (which nothing can reach) to `PRIV_USER`, with the
`PROC_FLAG_SYSTEM` check inside the handler. Alternative: wait for
capability tokens (`docs/desktop/proposals/sys-capabilities.md`), and the
beta ships without Shut Down.

**P2. Syscall changes.** `shutdown` gains a `flags` argument and `reboot`'s
ignored `cmd` becomes `flags`; both return `-EIO` instead of powering off
when the flush failed and `NX_POWER_FORCE` is not set.

**P3. Boot flow.** One call, `acpi_power_capture(g_boot_info->acpi_rsdp)`,
in `kernel_main` (`kernel/boot_firmware.c`) just before `pmm_init`. It only
reads firmware tables and logs; a failure never stops the boot (power-off
then uses the emulator ports and the halt message). The alternative,
keeping ACPI Reclaim memory out of the allocator, changes the memory layout
and is larger.

## Tests

- Host (`tests/host/acpi_power_test.c`): RSDP/XSDT/RSDT/FADT validation
  (good tables, bad checksum, bad length, truncated, above 4 GB), `\_S5_`
  decoding (byte prefix, ZeroOp/OneOp, missing, truncated package),
  reset-register rules, and the `vfs_sync_all` report logic with fake
  mounts and disks (one failing volume does not skip the rest).
- QEMU: write a file from the desktop, Shut Down from the menu, QEMU exits
  by itself; boot the same image again and check the file. Same for Restart
  (QEMU runs with `-no-reboot`, so a reset ends it too).
