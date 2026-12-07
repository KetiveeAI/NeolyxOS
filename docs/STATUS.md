# NeolyxOS Status

**Last audited:** 2026-11-01, against `main` at 4406591 (PR #17).

This file is the single source of truth for what is finished. Every row was
checked against the code, not against older notes. When a feature lands,
update its row in the same pull request. Older status pages
(`docs/project_status.html`, `gui/nxrender_c/TODO.md`) are kept for history
only.

Legend:

- **Real**: works end to end in QEMU/OVMF.
- **Partial**: works, with the limits listed.
- **Mock**: the API exists but does nothing real underneath.
- **Missing**: not implemented.

None of the rows below has been verified on real hardware yet.

## Kernel

| Area | State | What the code shows |
| --- | --- | --- |
| UEFI loader, boot | Real | Boots to the desktop in QEMU/OVMF. The desktop is loaded from `\EFI\BOOT\desktop.elf` (`kernel/src/core/boot_image.c`). |
| Processes | Partial | Per-process address spaces; `spawn`, `exec`, `fork`, `wait`, `exit`. No threads. |
| Scheduler | Partial | Round-robin; the timer preempts ring 3 only, kernel code is not preemptible. One CPU, no SMP. |
| Memory syscalls | Partial | Only `brk` is registered. `mmap`/`munmap` are declared in `syscall.h` but are not in `syscall_table.def`, so they return `ENOSYS`. |
| Shared memory | Partial | Handles (`handle.close` 140, `handle.dup` 149) and `shm.create`/`shm.map`/`shm.unmap` (141 to 143) per `docs/desktop/proposals/kernel-shm-ipc.md`, mapped in a per-process shared region at `0x4000_0000_0000`. Pages are zeroed, returned to the PMM when the last handle and mapping go, and released on exit, kill, fault and `exec`. Verified by `tests/userland/shmtest`. Handles cross processes over channels (see IPC). |
| IPC | Working | Channels (`chan.create`/`chan.send`/`chan.recv` 144 to 146), `obj.wait` (147) and named ports (`port.listen`/`port.connect`/`port.accept` 150 to 152) per `docs/desktop/proposals/kernel-shm-ipc.md`; ABI 1.1 with `NX_ABI_FLAG_IPC`. Messages of up to 1 KiB carry up to 4 handles; sends never block; `nx.*` port names are reserved for system processes. Verified by `tests/userland/ipc_test` (two processes share a 4 MiB buffer, the client crashes, all memory returns). No pipes; PTY syscalls 60 to 67 are declared in `syscall.h` but not registered. |
| File descriptors | Partial | Per process: 16 descriptors in each PCB (`fd_table`), kept across `exec`, closed when the process exits, is killed or faults. Socket numbers are still one global table in the network stack, shared by every process. Verified by `tests/userland/fdtest`. |
| Framebuffer syscalls | Partial | `fb.map` gives any user process the raw framebuffer. `fb.flip` copies the full frame. `fb.flip_rects` (148, ABI 1.2) copies only given rectangles and is limited to system processes; the desktop does not use it yet (week 3, step 3). Verified by `tests/userland/fbtest` and `tests/host/nx_fb_clip_test.c`. No vsync. |
| Input syscalls | Partial | One global event queue: the first process to poll takes each event. `input.register` is a no-op. |
| Syscall dispatch, ABI query, filter, audit | Real | `nx_syscall.c`, `syscall_table.def`. |
| Boot log and diagnostics | Real | All kernel log output is kept in a 64 KiB ring (`kernel/src/video/bootlog.c`). A kernel exception or panic draws the last lines on screen. With `\EFI\BOOT\diagnose.flg` on the boot volume the loader shows firmware facts, the kernel shows its log and a boot summary on screen, and every disk driver refuses writes (`write_guard.c`). Hardware test procedure: `docs/hardware/smoke-test.md`. Host test `tests/host/bootlog_test.c`. |

## Drivers

| Area | State | What the code shows |
| --- | --- | --- |
| PS/2 keyboard and mouse | Real | IRQ1 and IRQ12, press/release event queue. The controller is detected first (`ps2_controller_present`); without one the kernel logs that the machine has no input. |
| USB | Partial | xHCI controllers are found. The driver leaves a controller alone when the firmware still owns it, its registers are above 4 GB, or it needs scratchpad buffers (the QEMU q35 xHCI is above 4 GB, so it is left alone). No USB HID and no USB storage, so USB-only machines have no input and a USB boot stick is not readable by the kernel. |
| Storage | Partial | AHCI, ATA and NVMe driver files present. The desktop reads and writes the FAT boot volume, including delete and rename. |
| Network | Partial | e1000, kernel TCP/IP, socket syscalls. Socket timeouts, `sock.poll`, non-blocking connect, `net.resolve` and `random.get` are written and pass `nettest`/`tlstest` in QEMU (HTTPS to real sites with `lib/nxtls`), but wait for the Beta ABI batch sign-off. No root store on the image (D5), TLS 1.3 only, no IPv6. See `docs/network/sockets-and-tls.md`. |
| GPU (`nxgfx_kdrv`) | Mock | Detects Intel, AMD, NVIDIA and Bochs by PCI ID. `nxgfx_kdrv_flip` and `nxgfx_kdrv_wait_vblank` return 0 and do nothing. No modesetting driver. Display is the UEFI GOP framebuffer only. |
| virtio-gpu (`virtio_gpu.c`, `virtio_pci.c`) | Partial | NXGPU phases G3.1 and G3.2 of `docs/desktop/proposals/virtio-gpu-display.md`, **off unless `\EFI\BOOT\virtiogpu.flg` exists** (boot flag bit 2). Probe at driver init: finds 1AF4:1050, negotiates `VIRTIO_F_VERSION_1` only, sets up the control and cursor queues (polled, INTx off), sends `GET_DISPLAY_INFO`. On the first `fb.flip`/`fb.flip_rects` it creates a 2D resource the size of the GOP framebuffer, attaches a contiguous backing store, copies the current screen in and sets scanout 0; frames then go there and the changed area is flushed (`TRANSFER_TO_HOST_2D` + `RESOURCE_FLUSH`, each command bounded at 100 ms by the TSC calibrated at probe time; without a calibrated clock the device is not used). Any error or timeout makes the driver copy the last frame to the GOP framebuffer and reset the device; GOP is used for the rest of the boot. `fb.map` returns `-ENODEV` while virtio is active. Measured in QEMU with KVM on 2026-11-30 with the switch forced on in a test build: flush average 0.6 ms, max about 2.5 ms; a forced timeout fell back after 100 ms with the desktop still working. The loader half (flag file to bit 2) was not booted locally: the loader does not build correctly on Ubuntu 26.04 (ops #30). Cursor queue (G3.3) not done: the cursor is still drawn into the frame. Test: `virtio_proto_test` (ring, capabilities, features, 2D encoding, hostile responses). |
| `nxrender_kdrv` | Mock | Initialised at boot, never called. |
| NXGame syscalls 110 to 119 | Mock | Registered, but `gpu_present` calls the no-op flip. Sessions live in one global table of 4, not per process. |
| Wi-Fi, Bluetooth, camera, sensors, biometrics | Not verified | Driver files exist; not exercised by any test or app. |

## Graphics and desktop

| Area | State | What the code shows |
| --- | --- | --- |
| Desktop shell | Real | One userspace process (`desktop/`) draws everything with NXCanvas on the CPU: menu bar, dock, windows, overlays. Frames are damage-driven: an idle desktop draws only the clock and menu bar once a second (about 5 of every 300 ticks), a client window's commit redraws only its damaged rectangles, and the screen is updated with `fb.flip_rects`; any shell activity still redraws the whole screen. A debug build (`make EXTRA_CFLAGS=-DDESKTOP_DAMAGE_VERIFY`) checks every frame against a full redraw. Its heap (`desktop/lib/nx_malloc.c`) reuses and merges freed blocks and the panel cache is capped at 16 MiB, so memory stays flat across app launches (host test `tests/host/nx_malloc_test.c`). |
| Shell-hosted apps | Real | Settings, Path, Shell, Task Manager, Fonts and Setup are views inside the desktop process (`desktop/shell/views/`). |
| System Settings | Partial | Shell-hosted view (`desktop/shell/views/settings_*.c`). Preferences persist: `lib/nxconfig.c` reads and writes `/System/Config/*.nlc` with a verified copy-then-rename save, one shared handle per file (host test `nxconfig_test`; QEMU 2026-12-07: files on disk are read, a malformed line is skipped and logged). App Permissions edits a per-app policy store (`lib/nxpolicy.c`, `/System/Config/app_policy.nlc`); three are enforced ("open other apps and files" by the window server, "talk to other apps" and "offer a service" by the NXBus broker), the other seven are stored until the kernel can check them. A process's app id is the program path the desktop started, trusted only while it holds a connection (PIDs are reused). Passwords sets the rules Setup applies (minimum length; the mix and common-password rules are always on) and generates passwords from `random.get`. A config or policy file that exists but cannot be read is left alone (saving is refused) instead of being replaced by defaults. Devices shows display, processor, memory and network adapters only; no kernel call lists other devices yet. Host test `nxsec_test`. Kernel needs: `docs/desktop/proposals/devices-policy-passwords.md`. No `fsync` yet, so a power cut can lose the last save. |
| App to app messaging (NXBus) | Partial | Broker in the desktop on port `nx.bus` (`desktop/shell/nxbus/`), client library `sdk/nxbus/libnxbus.a`. Service registry, introductions (a private channel between two apps), publish/subscribe, "open with" intents. Identity from the PID the desktop started; built-in rules plus App Permissions on every request. Host test `nxbus_check_test`; QEMU 2026-12-07 `bustest`: 27 checks with default permissions, 34 with service registration allowed. Not done: shared memory on links, "Ask" prompts, system events from the desktop. Spec: `docs/desktop/proposals/nxbus.md`. |
| Window manager | Real, single process | Windows, z-order, snap, Overview, Stage, switcher, all inside the desktop process. App windows from other processes are ordinary shell windows (same decorations, tiling, minimize, Overview). |
| nxrender (`gui/nxrender_c`) | Not used | About 12k lines. `desktop/shell/nxrender_bridge.c` has empty draw functions. `nxserver_compositor.c` is a sketch and is not used: the window server was built inside the desktop instead (`desktop/shell/nxserver`). `gpu_driver.c` reports a fake GPU and needs hosted libc. |
| Out-of-process GUI apps | Partial | The desktop's window server (`desktop/shell/nxserver`) listens on port `nx.display` and speaks window protocol 1.1 (`sdk/nxwindow/nxwin_proto.h`, spec `docs/desktop/proposals/nxserver-window-protocol.md`): a separate process opens a window, draws into shared memory that the server maps read-only and draws without a copy, and gets keys, pointer, `CONFIGURE` and `CLOSE_REQUEST`. Verified by `tests/userland/wintest` (hostile cases, crash cleanup, a live window) and `tests/host/nxw_check_test.c`. Commits redraw only their damaged rectangles (host test `tests/host/nxs_damage_test.c`). Apps use `libnxwindow` (`sdk/nxwindow/nxwindow.h`, spec `docs/desktop/proposals/libnxwindow.md`) instead of the raw protocol: connect, windows, one buffer per window with the FRAME_DONE rule enforced, events; verified by `tests/host/nxwindow_test.c` and `tests/userland/nxwtest`. NxUI (REOX) apps run in their own window through libnxwindow (`nxui_run`; verified by `tests/userland/nxuitest`: clicks, keys, resize and close). Calculator is the first built-in app that runs as its own process: the dock, app drawer and search start `/apps/Calculator` (REOX, `desktop/apps/Calculator.app`), a second launch focuses its window, and closing it ends the process and frees its buffer (QEMU check 2026-11-10; `scripts/qemu_run.sh --run "Calculator:60:[NXSERVER] PID"`). Files (Path) runs as its own process too: `/apps/Path` (`desktop/viewhost/files`) hosts the same Path view in its own window through the view host (`desktop/viewhost`), and window protocol 1.1 lets it hand a text file to Notes (`SHELL_OPEN`) and lets the desktop show a folder in the running Path (`OPEN_PATH`); verified in QEMU 2026-11-10 (open from the dock, browse, a `.txt` opens in Notes, a folder opens in the running window, close ends the process and frees its buffer, reopen at a folder) and by `tests/host/nxw_check_test.c` and `tests/host/nxwindow_test.c`. The other built-in apps still run inside the desktop or open an empty window (stream S2). |
| GPU acceleration | Missing | `gpu.c` and `nxgfx_accel.c` are CPU loops. |
| NXGPU API, NXIR and software backend (`sdk/nxgpu`) | Partial | Phases G0, G1 and the G2 demo of `docs/desktop/proposals/nxgpu-architecture.md`. The API header, the NXIR shader format with a freestanding validator, and a software backend that renders through the whole API (triangles, depth, blending, textures, 9 formats, offscreen swapchains). `/apps/nxgpudemo` (`tests/userland/nxgpudemo`) runs it inside a NeolyxOS process: a lit, textured cube in a window, about 31 fps at 320x240 in QEMU with KVM (2026-11-29). Tests: `nxir_validate_test` (199 checks, 400,000 fuzz mutants), `nxgpu_soft_test` (8,245 checks, pinned image hash), `nxgpu_vs_nxcanvas_test` (opaque rectangles identical to NXCanvas, blended within 1 level). The desktop does not use it (NXGFX still draws through NXCanvas); no hardware backend, no shader compiler, no anti-aliasing, offscreen swapchains only; not run on real hardware. Spec: `docs/desktop/proposals/nxgpu-api-and-nxir.md`. |
| Vulkan (`lib/vulkan`) | Missing | Future work. |

## Apps and SDK

| Area | State | What the code shows |
| --- | --- | --- |
| `desktop/apps/*.app` | Partial | 14 app folders with Makefiles. Calculator and Files are installed on the boot image (`config/image-apps.list`, `/apps/Calculator`, `/apps/Path`); `build_all.sh` builds it with reoxc from the REOX checkout (`REOX_ROOT`) and stops when that toolchain is missing (`NX_SKIP_REOX_APPS=1` leaves REOX apps out on purpose). |
| REOX SDK (`sdk/`) | Partial | `reoxc --target neolyx` builds freestanding ELFs (Calculator). The NxUI host opens a window through the window server (`libnxwindow`), so a REOX app no longer touches the screen or global input. `REOX_ROOT` from the environment now overrides `sdk/toolchain.env`, and `reoxc-neolyx` also looks for reoxc in the REOX workspace's `target/release`. |
| C++ SDK (`sdk/cxx`) | Partial | C++20 on nxlibc: libstdc++ 15 headers with a NeolyxOS target configuration and libnxcxx (new/delete, guards, thread, condition_variable, call_once, clocks, hashing, the map/set tree). `std::thread` and the mutexes run on `nx/thread.h`: user-level, cooperative threads, because the kernel has none. No exceptions, RTTI, `thread_local` or compiled iostreams yet. `/apps/cxxhello` (`sdk/cxx/examples/hello_window`) opens a window, renders with a `std::thread` pool and takes keys and clicks; verified in QEMU 2026-11-30 and by host tests `libc_thread_test`, `cxx_runtime_test`, `cxx_rbtree_test`. Needs g++ 15 (CI's Ubuntu 24.04 builds the image with `NX_SKIP_CXX_APPS=1`). Contract and gaps: `docs/ZEPRA_SUPPORT.md`. |
| Zepra browser | Not in this repository | Separate project; `kernel/browser_session.c` and `nxrt` reference it. No native NeolyxOS build yet; `docs/ZEPRA_SUPPORT.md` is what it can target. |

## Next

The plan to make nxrender the real window server (shared memory, IPC,
client surfaces, `libnxwindow`, apps out of process, games, virtio-gpu) is
under review with the project owner. Kernel ABI changes in that plan need
the owner's sign-off before any code lands.
