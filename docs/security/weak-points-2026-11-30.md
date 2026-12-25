# NeolyxOS weak points

**Date:** 2026-11-30, against `main` at a47632b. Items 11 and 20 and the last
section were updated on 2026-12-07 against e37d240; the other rows were not
re-checked since. The top items are tracked as ops task #184.
**Method:** code reading only. Nothing was run on hardware. Each item says
whether it was confirmed in the code (**V**) or inferred from a confirmed code
path (**I**), and whether `docs/STATUS.md` or `todo.md` already lists it.

This is a list of problems, not a plan. Kernel changes need the project
owner's sign-off before code lands (`docs/kernel/syscall-registry.md`, rule 8).

## What is in good shape

The newer syscall code checks its input: user pointers are walked through the
page tables with a write check (`syscall.c:81-151`, `addrspace.c:535-551`),
strings are copied page by page, paths are normalised and `..` is clamped at
the root (`nx_path.c`), the ELF loader checks segments, entry point and overlap
with the stack (`elf.c:288-370`), shared memory sizes are capped, and
`fb.flip_rects` is limited to system processes. The TCP, IP, ARP, DNS and e1000
receive paths check lengths and checksums. User code runs with IOPL 0 and no
I/O bitmap, so no syscall gives an app raw ports, PCI, raw disk or the power to
kill another process. AHCI and e1000 driver loops have timeouts.

## Critical and high

| # | Problem | Evidence | Tracked | Direction |
| --- | --- | --- | --- | --- |
| 1 | **No CPU or memory hardening.** No NX (bit 63 is defined and never set, `EFER.NXE` is never enabled), no SMEP or SMAP, no ASLR (fixed user window, stack at the top), no stack canaries, no guard page under kernel stacks. The kernel identity-maps 0 to 4 GB writable and executable, so kernel text can be overwritten; user stack, heap and shared memory can run code. | V. `paging.c:33`, `paging.c:731-738`, `addrspace.c:427,580`, `addrspace.h:26-31`, `kernel/Makefile:11`, `process.c:403-416` | No | Enable NXE, SMEP, SMAP (with `stac`/`clac` in the copy helpers), NX on data and stack pages, read-only kernel text, guard pages, `-fstack-protector-strong`. |
| 2 | **No user identity and no read protection.** The process structure has no uid. System Integrity Protection allows every read (`sip.c:298-301`), so any app can read every file. The kernel `user_auth.c` is unreachable and unsafe if revived: toy unsalted hash, root with an empty password that accepts anything, compare that is not constant time. Account creation in the desktop returns "unsupported". | V. `process.h`, `sip.c:298-301`, `user_auth.c:23-47,84-100,229-238`, `setup_store.c:402-414` | No | Credentials in the PCB, ownership checks on reads, a salted KDF behind a syscall (`docs/desktop/proposals/setup.md`). |
| 3 | **Every process can write the screen.** The framebuffer is mapped user-writable in the shared kernel tables at boot and copied into each new address space. Restricting `fb.map` (on the todo list) does not close this. **Fixed 2026-12-22:** the framebuffer is mapped for the kernel only and the display and input calls are for system processes only. | V. `paging.c:756-775`, `main.c:404-418`, `addrspace.c:356-363` | Partly | Map the framebuffer only into the display server. |
| 4 | **The desktop is a single point of failure.** When the desktop faults, recovery only sets a flag that nothing reads; `session_restart_desktop` and `watchdog_check` have no callers. The screen is gone until reset. Any kernel exception halts the machine. **Fixed for a crash, 2026-12-24 to 25:** the kernel notices the end of the desktop, clears the screen, lets apps save, and starts the desktop again, locked; after 3 restarts in 5 minutes it offers R to restart the computer and S for NeolyxOS Rescue. A hang is only logged, and an exception in the kernel still halts the machine. Plan: `docs/kernel/proposals/desktop-crash-recovery.md`, approved 2026-12-24. The unused restart code, the flag and the watchdog entry are removed. | V (before the fix). `isr_handler.c:340-360`, `fault_router.c:178-191,317`, `session_manager.c:328`, `watchdog.c:123` | No | Done for a crash. Later: a way out of a hang (options C and D in the plan). |
| 5 | **Privilege is one global variable.** `current_priv` is the same for every process and is never raised, so reboot, shutdown and `rtc.set` fail even for the desktop. If `syscall_elevate` were ever called, every process would become privileged. Shutdown is `cli; hlt` with no disk sync and no ACPI power off. | V. `syscall.c:183-193,440-452`, `graceful_shutdown.c:25-55` | No (the capability proposal covers the model) | Per-process privilege; real sync, flush and ACPI S5. |
| 6 | **The kernel heap has no integrity checks.** The allocator that is built (`heap.c`) has no header magic, so a double or wild `kfree` corrupts it silently; the size round-up wraps for huge sizes; the heap is a fixed 16 MB. The hardened `kheap.c` is not built. | V. `heap.c:31-35,62-84`, `kernel/Makefile:71` | No | Build the checked allocator, add red zones and double-free detection, let the heap grow. |
| 7 | **Syscalls run with interrupts off from entry to exit.** A full-frame flip, polled disk I/O or serial logging drops timer ticks and can lose keyboard bytes. (Since 2026-12-25 the millisecond clock no longer depends on the ticks, ops #783.) This directly limits smooth video and audio timing. | V. `arch.S:480` (SFMASK), `arch.S` entry `cli`, `syscall.c:912-941` | Partly | Re-enable interrupts after the stack switch; mask only critical sections. |
| 8 | **Files are not crash safe.** No journal in NXFS or FAT, the block cache is compiled but unused, `fsync` is not registered, and the disk cache flush is not reached from file writes or shutdown. | V. `fat.c:226-260`, `ahci.c:474`, `syscall_table.def` 36-39 | No | `fsync`, flush on close and shutdown, a journal or copy-on-write metadata for NXFS. |
| 9 | **Fonts that look like Microsoft's are committed.** Files named `msyh.ttc`, `simsun.ttc`, `mingliub.ttc`, `msjh.ttc`, `YuGoth*.ttc` and others sit under `desktop/apps/FontManager.app/resources/fonts/` (14 confirmed by name; the sweep counted 61 with Windows font names). The licence was not checked: this needs the owner to confirm where they came from. | V for the files, I for the licence | No | If they are Windows fonts, remove them, purge history, ship open fonts (Noto CJK). |

## Medium

| # | Problem | Evidence | Tracked | Direction |
| --- | --- | --- | --- | --- |
| 10 | **System Integrity Protection can probably be bypassed with FAT short names.** SIP matches the path text; FAT lookup also accepts the 8.3 alias, so `/APPLIC~1/x` would not match the `/Applications` rule. Not tested on a running system. | I. `fat.c:454-460`, `sip.c:154-165,255-270` | No | Apply SIP to the resolved directory entry, not the string. |
| 11 | **Random numbers only partly fixed.** `random.get` (57) is registered since the network batch (#79, #80) and the password generator in System Settings uses it. When this list was written, TCP sequence numbers, DNS and DHCP ids came from xorshift over the timestamp counter and libc `rand` was an LCG; those were not re-checked on 2026-12-07. | V on 2026-11-30. `network.c:104-114`, `tcpip.c:1164`, `sdk/libc/src/stdlib/misc.c:46-54` | Partly | Move every security-relevant id in the network stack to the kernel generator. |
| 12 | **Security features the docs call implemented are not connected.** Nothing in the network stack calls the firewall; the intrusion detector is disabled in the Makefile; capability checks have no callers; code integrity uses a home-made hash and the loader never calls it; `csr_check` returns false. | V. `kernel/Makefile:116`, `security.c:110`, `code_integrity.c:69-102`, `task_port_protection.c:78` | No | Mark them Mock in `docs/STATUS.md` and `docs/security/*.html`, or wire them in. |
| 13 | **Nothing is signed.** The loader and `spawn` run any well-formed ELF. `build_all.sh` falls back to the committed boot loader without failing (ops #30). | V for spawn, I for boot. `elf.c:288-370`, `build_all.sh:67-95` | Partly (ops #30) | Sign the kernel, desktop and apps; verify in the loader and in `spawn`. |
| 14 | **Memory limits.** 240 MB of RAM is reserved for the user window alias, each process gets at most a 64 MB heap and a 512 KB stack, and RAM above 4 GB is unusable. A 1080p video engine or a browser will hit the 64 MB heap quickly. | V. `addrspace.c:92-98,258-261`, `addrspace.h:29-34` | `mmap` only | Higher-half kernel, `mmap`, map RAM above 4 GB. |
| 15 | **NXGame syscalls are unsafe if they are ever switched on.** They return `-ENOMEM` today because `nxgame_init` is never called. Enabled, `nxgame.audio` with a sample rate of 0 divides by zero in the kernel, an unbounded size reaches `kmalloc`, and `get_buffer` copies 64 bytes from a 40-byte structure (kernel address leak). | V, latent. `nxgame_bridge.c:417-444`, `syscall.c:649` | Table only | Remove these syscalls until NXGame is rebuilt. |
| 16 | **Any app can flood the kernel log.** `debug.print` is open to every process, serial output busy-waits with no timeout and runs with interrupts off (item 7). An app can erase crash evidence from the 64 KiB ring and stall a machine with a real serial port. | V. `syscall.c:1027-1047`, `serial.c:52` | No | Rate limit, asynchronous serial with a timeout. |
| 17 | **Build output and dead blobs are committed.** 192 files under `*/build/` are tracked, including Linux libraries, plus five unused 380 KB embedded-desktop headers and stray logs. This change removes `nxvideo/build` and `nxaudio/build`; the rest is untouched. | V. `git ls-files '*/build/*'` | No | Untrack them; add a CI check that rejects binaries. |
| 18 | **Tests miss the riskiest code.** No host tests for FAT, NXFS, VFS, SIP, the ELF loader, the user-pointer helpers, the kernel heap, or the network parsers; no fuzzing of any of them. | V. `tests/host/` | No | Host builds of `fat.c`, `sip.c`, `elf.c`, `tcpip.c` under ASan with fuzz inputs. |
| 19 | **Build scripts hide failures.** `build_all.sh` filters compiler output through `grep ... || true`, a wrong ELF entry point is only a warning, and `build.sh` discards errors. CI catches some of this; a local build does not. | V. `build_all.sh:48,58-61,106`, `build.sh:153,207,283,305` | Partly | Fail hard unless a flag explicitly allows the prebuilt loader. |
| 20 | **No sound, no threads, no timers for apps.** No syscall carries audio to a device and the HDA driver never starts a stream; userspace has no threads, no timers beyond sleep, no hardware video decode and no GPU acceleration. This is what stops media playback end to end. | V. `nxaudio_kdrv.c:224,465,482,555` | Threads and GPU yes, audio no | A kernel sound-output proposal, then threads. |

## Low

| # | Problem | Evidence |
| --- | --- | --- |
| 21 | The lock screen calls `session_unlock(const char *)` and reads a return value, but the linked function is `void session_unlock(void)`: the result is undefined. Nothing shows the lock screen today. **Fixed 2026-12-22:** the stub is gone; the lock screen and sign-in check the password against the account store (`docs/desktop/lock-screen.md`). | V. `lock_screen.c:14,280`, `userspace_stubs.c:88` |
| 22 | About 70 of 201 kernel `.c` files are not built. Some would be harmful if re-enabled (`main.c:82-93` puts a heap at 0x100000, over the kernel image). | V |
| 23 | System-wide limits let one app starve the others: 64 sockets, 32 named ports, 16 MB kernel heap, 256 processes. No per-process quota. | I. `tcpip.c:45`, `nx_ipc.h:54` |
| 24 | `SECURITY.md` says to email the maintainers and gives no address. | V |

## What the Settings expansion (2026-12-07) does about them

- Item 2, partly: a per-app policy store (`desktop/lib/nxpolicy.c`) that the
  window server checks before opening another app or file for a client, and
  one set of password rules (`desktop/lib/nxpassword.c`) shared by Setup and
  System Settings. Neither replaces kernel-enforced identity; the kernel
  pieces are proposed in `docs/desktop/proposals/devices-policy-passwords.md`.
- Settings now persist: `nxconfig` reads and writes its files with a verified
  copy-then-rename save. This does not fix item 8 (no `fsync` or journal):
  a power cut can still lose the last save.
- Everything else is listed here for the owner to schedule.
