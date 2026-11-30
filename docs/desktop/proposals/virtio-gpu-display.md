# Proposal: virtio-gpu 2D driver as the display backend (NXGPU phase G3)

Status: **approved by the project owner (PR #72, 2026-11-29). G3.1 (probe)
and G3.2 (2D display with GOP fallback) are implemented; see "G3.1 as built"
and "G3.2 as built" at the end. G3.3 and G3.4 are not started.**
It touches the kernel, the display path
and the boot sequence, which `CLAUDE.md` lists as "ask before acting". The
design adds **no syscall and changes no syscall number or signature**.
Parent plan: [nxgpu-architecture.md](nxgpu-architecture.md), phase G3.
Audited against `main` at 5824072 (2026-11-29). Everything marked *measured*
was run on 2026-11-29 with the QEMU on this machine; everything marked
*not verified* was not.

## Why

`docs/STATUS.md` records the display as the UEFI GOP framebuffer only: no
modesetting, no vblank, no hardware cursor, and `nxgfx_kdrv` / `nxrender_kdrv`
as mocks. G3 gives NeolyxOS its first real display driver, on the one GPU that
is open, documented, free to run in CI and the same in every cloud VM:
virtio-gpu. It is also the base for G4 (GPU memory, contexts, submit, and the
host's 3D through virtio-gpu 3D).

Honest scope: virtio-gpu exists only in virtual machines. G3 helps developers,
CI and server guests; it does nothing for bare metal. Native GPU drivers are G7
onward.

## What exists today (checked in the code)

| Piece | Today | Where |
| --- | --- | --- |
| Display | The GOP framebuffer the loader hands over (`g_framebuffer_addr/width/height/pitch`) | `kernel/src/core/syscall.c`, `nx_fb.c` |
| Screen syscalls | `fb.map` 120, `fb.flip` 122, `cursor.set` 128, `fb.flip_rects` 148 (system processes only) | `kernel/include/core/syscall_table.def` |
| Cursor | `cursor.set(x, y, visible)` only stores the position; `fb.flip` draws a built-in arrow into the framebuffer. `fb.flip_rects` never draws it (the window server does) | `syscall.c:791` |
| Vblank | none. `nxgfx_kdrv_flip` and `_wait_vblank` do nothing | STATUS |
| Memory map | The kernel identity-maps physical 0 to 4 GB. **BARs above 4 GB are registered during the PCI scan and mapped uncached, kernel-only, up to 1 GB each** (`paging_mmio_register`, `paging.c:555` on). e1000 and xHCI still skip such devices because they were written before this existed | `pci.c:390`, `paging.c` |
| DMA memory | `pmm_alloc_pages(n)` gives contiguous physical pages (not zeroed); the kernel heap is identity mapped, so virtual equals physical | `pmm.h`, `e1000.c` |
| PCI helpers | `pci_find_device`, `pci_get_bar`, `pci_find_cap`, `pci_enable_bus_master`, `pci_enable_memory`, config read/write | `pci.h` |
| Driver init | `main.c` `init_hardware_drivers()` and the table in `boot.c` | |
| Opt-in switches | The loader reads flag files on the boot volume (`\EFI\BOOT\diagnose.flg`) | `boot/main.c:1003` |

## Measured: what QEMU gives the kernel

`qemu-system-x86_64 -enable-kvm -bios OVMF.fd ... -device virtio-gpu-pci`, the
existing image, kernel PCI log:

```
[00:05.0] 1AF4:1050 Display
    BAR1 MEM32 0x810A0000 size 0x1000                 (MSI-X table)
    BAR4 MEM64 0x0000000800000000 size 0x4000 prefetchable   (virtio registers)
[PAGING] MMIO 0000000800000000 size 0000000000004000: registered
[PAGING] Mapping MMIO above 4 GB ... (uncached, kernel only)
```

So the virtio registers are above 4 GB and the kernel **already** maps them. No
memory-layout change is needed.

## Design

### 1. Driver and files

- `kernel/src/drivers/graphics/virtio_pci.c` + `.h`: the virtio 1.x PCI
  transport. Finds the vendor capabilities (common, notify, ISR, device config),
  resets the device, negotiates `VIRTIO_F_VERSION_1` and nothing else, sets up
  split virtqueues from `pmm_alloc_pages`, notifies, and **polls** the used ring
  with a timeout.
- `kernel/src/drivers/graphics/virtio_gpu.c` + `.h`: the 2D commands
  (`GET_DISPLAY_INFO`, `RESOURCE_CREATE_2D`, `RESOURCE_ATTACH_BACKING`,
  `SET_SCANOUT`, `TRANSFER_TO_HOST_2D`, `RESOURCE_FLUSH`) and the cursor queue
  (`UPDATE_CURSOR`, `MOVE_CURSOR`).
- Pure logic (ring arithmetic, command encoding, response validation) lives in
  a separate file with no hardware access, so it runs in a host test.

### 2. Display path

At boot, after the PCI scan, if a virtio-gpu device is found **and the
mechanism is switched on** (see rollout):

1. Init the transport and queues. Any failure: log, reset the device, keep the
   GOP path. Nothing else changes.
2. `GET_DISPLAY_INFO`. Create one 2D resource, `B8G8R8X8_UNORM`, **the same size
   as the GOP framebuffer**, so the desktop and every app see no change. (With
   no GOP, the device's preferred mode is used; that case is not needed by the
   current loader, which requires a GOP.)
3. Allocate the backing store with `pmm_alloc_pages` (1280x800x4 is about 4 MiB,
   one contiguous run; larger modes use a scatter list), attach it, and
   `SET_SCANOUT` scanout 0.
4. `fb.flip` and `fb.flip_rects` copy into the backing store instead of the GOP
   framebuffer, then issue `TRANSFER_TO_HOST_2D` + `RESOURCE_FLUSH` for the
   changed rectangles and wait for the response. Pixel format and pitch are
   already what the copy code produces (`width * 4`).
5. **Runtime fallback:** on a timeout or an error response, log it, mark the
   virtio path dead and copy the whole frame once to the GOP framebuffer (the
   caller passes its full linear back buffer on every call, so the kernel has
   it). From then on the GOP path runs as today.

### 3. Cursor

`cursor.set` keeps its meaning. With virtio active, the first call uploads the
built-in arrow as a 64x64 cursor resource (`UPDATE_CURSOR`, with the hot spot),
and each later call sends `MOVE_CURSOR`. `fb.flip` then no longer draws the
cursor into the frame. The CPU cost of moving the pointer drops to one tiny
command. No ABI change.

### 4. Timing, honestly

virtio-gpu has **no vblank** and no scanout-timing signal. What it has is a
completion response for each flush. So the architecture doc's G3 gate ("real
vblank; no tearing") cannot be met as written. The gate for this proposal is:
flush completes, no corruption, flush latency measured, and tearing is not
possible because the host presents whole resources. `nxgfx_kdrv_wait_vblank`
stays "not supported". Real frame pacing waits for G5 and for hardware that has
a vblank.

### 5. No interrupts yet

Completion is polled with a bounded timeout (proposed: 100 ms, then the
fallback). INTx routing and MSI-X are not in the kernel. A bounded poll cannot
hang the display forever, and it keeps this phase small. MSI-X is a separate,
later step.

### 6. Hostile-input rules (the host or a cloud hypervisor is not trusted)

- Every length, index and status the device writes is validated before use; a
  used-ring entry that does not match a request is an error.
- The device is only ever given kernel-allocated pages; no address comes back
  from it.
- A resource is limited to 64 MiB; rectangle arguments are clamped to the
  resource before they go into a command; all arithmetic is in 64 bits.
- Every state change is logged with a `[VIRTIO-GPU]` prefix: probe, features,
  mode, scanout, each error, the fallback.
- A failed or timed-out command resets the device. No path leaves it half set up.

### 7. Rollout: default off

Because this changes the display path, it ships **disabled**. It turns on only
when the boot volume has `\EFI\BOOT\virtiogpu.flg` (the same mechanism as
`diagnose.flg`; the loader tells the kernel). Only after the QEMU gates below
pass and the owner agrees does a later change make it the default when a device
is present. A machine without the file, or without the device, runs exactly as
today.

## Open questions and unknowns

1. **`fb.map` (120).** It returns the framebuffer's identity address. The kernel
   tables are supervisor-only, and I did not trace how a user process reaches
   that memory end to end. With virtio the address would be the backing store.
   `tests/userland/fbtest` covers this on the GOP path today. Either G3.2 keeps
   `fb.map` working by mapping the backing pages into the caller, or it returns
   an error under virtio and `fbtest` accepts that. **Owner decision.** The
   desktop itself draws into its own back buffer and uses `fb.flip_rects`.
   **Decided 2026-11-30:** the owner chose the option that suits later
   hardware drivers: under virtio `fb.map` returns `-ENODEV` (the first
   four refusals are logged), and on the GOP path it is unchanged. A GPU
   driver, virtio or real hardware, need not have a CPU-visible scanout to
   hand out. Checked before deciding: nothing that is built calls `fb.map`
   (only the unbuilt `desktop/test/test_userspace.c` and the SDK wrapper
   `nxsys_fb_map` reference it), and `fbtest` does not use it either (it
   tests `fb.flip_rects` privilege), so the paragraph above was wrong on
   that point.
2. **Boot display with only `virtio-gpu-pci`.** It is a display-class device, not
   VGA-class, so OVMF very likely offers no GOP from it, and the loader needs
   one. The tests therefore keep QEMU's default VGA as the boot display and add
   virtio-gpu next to it. *Not verified.* A virtio-gpu-only boot needs loader
   work and is out of scope.
3. **Two heads.** With two display devices, which one the QEMU window and
   `screendump` show must be pinned for the tests (`screendump` takes a device
   argument in current QEMU). *Not verified.*
4. **Cost.** Whether `TRANSFER_TO_HOST_2D` of a changed rectangle is cheaper or
   dearer than today's CPU copy into the GOP framebuffer is unknown; the plan
   measures it.
5. **Stability.** CI showed a ring-0 General Protection Fault during boot on a
   GitHub runner (ops tracker #21; unrelated to this work and not investigated).
   The new code must not make boot less stable: it runs only when the device
   and the flag file are both present, and it is the first thing to check if the
   crash turns out to be display-related.
6. **Host 3D** (G4) needs QEMU built with virglrenderer/Venus. *Not verified*
   here; G4 starts by checking it.

## Plan and gates

Each step ends in a pull request and is merged before the next.

| Step | Work | Gate (QEMU with KVM, `-device virtio-gpu-pci` beside the default VGA) |
| --- | --- | --- |
| **G3.1** | Transport and probe only: find the device, negotiate features, set up both queues, send `GET_DISPLAY_INFO`, log it, reset. No change to the display, off unless the flag file is present | Boots to the desktop as before; log shows the device, its features and the display size; without the device or the flag nothing changes; `scripts/qemu_run.sh` fdtest and wintest pass |
| **G3.2** | 2D resource, scanout and the flip path, with the fallback | The desktop appears on the virtio head, the screen capture matches the GOP capture; `fbtest` and `nxgpudemo` pass; a forced timeout falls back to GOP and the desktop keeps working; flush latency logged |
| **G3.3** | Cursor queue | Pointer moves with no frame copy (counted in the log); cursor image matches the fallback arrow |
| **G3.4** | Make it the default when the device is present (needs owner agreement after soak) | The CI image boots both ways |

Host tests (`tests/host/`): the virtqueue ring logic and command encoding against
a fake device, including hostile responses (wrong length, wrong type, stale
index, never-completes).

## Out of scope

3D and contexts (G4), several outputs, resolution changes after boot, MSI-X,
a `gpu.*` syscall family, and any real hardware GPU.

## Decisions needed from the owner

1. Approve the approach: virtio-gpu 2D behind the existing `fb.*` and `cursor.set`
   syscalls, **no new syscalls**, GOP always kept as the fallback?
2. Approve the default-off rollout with `virtiogpu.flg`, and the G3.1 to G3.4 steps?
3. `fb.map` under virtio (open question 1): map the backing pages into the caller,
   or return an error?
4. Polling with a 100 ms bound for now, MSI-X later?
5. Accept that G3's gate is "flush completes, no corruption, latency measured"
   and not a vblank (which virtio-gpu does not have)?

Separately, and not blocking G3: the anti-aliasing question at the end of
`nxgpu-api-and-nxir.md` still decides the rest of G2.

## G3.1 as built (2026-11-29)

Files: `kernel/src/drivers/graphics/virtio_proto.c` (no hardware access:
capability parsing and bounds, feature choice, ring layout and arithmetic,
`GET_DISPLAY_INFO` encoding and response checks), `virtio_pci.c` (the
transport) and `virtio_gpu.c` (the probe). Headers in `kernel/include/drivers/`.
Host test: `tests/host/virtio_proto_test.c` against a fake device, including
wrong descriptor id, too-long used length, used index jumping or moving
backwards, error and short responses, out-of-range sizes and a device that
never completes. Removing any one of those checks makes the test fail
(checked by deleting them one at a time).

Switch: the loader sets bit 2 (`NEOLYX_BOOT_FLAG_VIRTIO_GPU`) of the boot flags
word when `\EFI\BOOT\virtiogpu.flg` exists; the kernel passes it to
`virtio_gpu_set_enabled`. Without it the probe does nothing at all (not even a
PCI lookup) and logs one line. The owner approved the new bit on 2026-11-29.
An old loader leaves the bit at 0, and an old kernel ignores it.

Behaviour: INTx is disabled in the PCI command register, MSI-X stays off, and
both queues set `VIRTQ_AVAIL_F_NO_INTERRUPT`. Queues hold 16 entries, one page
each. The wait is 100 ms on the PIT, with a spin cap in case the timer
is not running. Every failure resets the device. If a reset does not
complete, bus mastering is turned off and the pages are deliberately not freed.
On success the PCI command register is restored and the three pages are freed.

`scripts/qemu_run.sh` gained `--virtio-gpu` (adds `-device virtio-gpu-pci`
next to the default VGA, which stays the boot display) and `--flag NAME`
(writes `\EFI\BOOT\NAME` into the image copy).

Measured (QEMU with KVM, this machine, 2026-11-29):

```
[VIRTIO-GPU] found 1AF4:1050 at 00:05.0 rev 1, subsystem 1AF4:1100
[VIRTIO-GPU] common BAR4+0x0000, notify BAR4+0x3000 (multiplier 4), device config 4096 bytes
[VIRTIO-GPU] device features 0x0000010130000002
[VIRTIO-GPU] driver features 0x0000000100000000 (VERSION_1 only), FEATURES_OK
[VIRTIO-GPU] scanouts 1, capsets 0
[VIRTIO-GPU] queue 0: size 16 (device max 64), rings at 0x0000000000430000
[VIRTIO-GPU] queue 1: size 16 (device max 16), rings at 0x0000000000431000
[VIRTIO-GPU] DRIVER_OK
[VIRTIO-GPU] GET_DISPLAY_INFO answered in 0 ms, 408 bytes, OK_DISPLAY_INFO
[VIRTIO-GPU] scanout 0: 1280x800 at 0,0
[VIRTIO-GPU] device reset, pages freed
[VIRTIO-GPU] probe complete; display unchanged (GOP framebuffer)
```

What was and was not verified:

- With the probe off (the normal image, with and without `--virtio-gpu`) the
  system boots to the desktop and fdtest passes. wintest passes, apart from
  one check that fails intermittently on unmodified `main` as well (ops #29).
- The probe itself (log above) ran on a local build with the switch forced
  on in the kernel, with and without the device. That build was never committed.
- **Not booted end-to-end: the loader half (flag file to bit 2).** A loader
  built on this machine (Ubuntu 26.04: gnu-efi 4.0 or 3.0.18 with binutils
  2.46) faults in `Print` right after loading the kernel, with or without
  this change, so local runs always use the committed `BOOTX64.EFI` (ops #30).
  The bit's decoding is covered by `bootlog_test`. CI builds the loader with
  Ubuntu 24.04's toolchain.

## G3.2 as built (2026-11-30)

What changed against the design above:

- **The scanout is set up on the first frame, not at probe time.** The probe
  still runs at driver init (it calibrates the wait clock there, with
  interrupts on) and leaves the device at DRIVER_OK after
  `GET_DISPLAY_INFO`. The GOP framebuffer globals and the kernel's own page
  tables only exist later, when the kernel is about to start the desktop.
  So the first `fb.flip` or `fb.flip_rects` creates the resource, allocates
  the backing store and copies the current GOP screen into it, attaches it,
  transfers it, sets scanout 0 and flushes. This needs no change to the boot sequence.
  The virtio BAR (above 4 GB) is in the kernel tables because `pci_init`
  registers it before `paging_init`. Process tables copy those entries. The
  backing store is PMM memory outside the reserved user window.
- **Wait clock.** Syscalls run with interrupts off, so the PIT does not
  advance inside `fb.flip`. Waits use the TSC, calibrated against the PIT at
  probe time. Under KVM the TSC is not reported invariant unless QEMU is
  given `+invtsc`, so the TSC is used either way: on a CPU whose TSC changes
  rate it is still a bound, only a looser or tighter one. The spin cap stays
  behind it. If calibration fails (PIT not running, or a rate outside
  100 MHz to 10 GHz) the driver does not use the device at all: in syscall
  context only the spin cap would be left, and for the reset loop (an MMIO
  read per spin) that could mean tens of seconds with interrupts off. The
  100 ms bound is per command: a failing frame can wait up to 100 ms for
  the transfer, 100 for the flush and 100 for the reset, and the first-frame
  setup sends five commands.
- **Damage.** `fb.flip_rects` copies each clipped rectangle into the backing
  store and sends one `TRANSFER_TO_HOST_2D` and one `RESOURCE_FLUSH` for
  their bounding box. `fb.flip` copies the whole frame, draws the fallback
  cursor into it (G3.3 replaces that with the cursor queue) and flushes
  the whole screen; `fb.flip` with no frame flushes only the cursor box.
- **Fallback.** Any error response, malformed answer, timeout, or damage
  outside the resource makes the driver copy the backing store (the last
  complete frame, cursor included) to the GOP framebuffer, then reset the
  device and free its pages (or, if the reset fails, turn off bus mastering
  and keep the pages). The GOP path runs for the rest of the boot. This
  covers `fb.flip` with no frame too, which has nothing of its own to
  repaint. A failure during the first-frame setup leaves the GOP untouched,
  and that frame goes to the GOP directly.
- **`fb.map`** returns `-ENODEV` while virtio is the display (owner
  decision above). `fb.info` is unchanged: the desktop checks that its
  `base_addr` is not 0.
- **Test-only build switches** in `virtio_gpu.c`, accepted only on the
  make command line (`make -C kernel VIRTIO_GPU_TEST="..."`; the kernel
  Makefile stops with an error if the variable comes from the environment)
  and never in a normal build. A stamp file rebuilds `virtio_gpu.o`
  whenever the value changes, so a test object cannot end up in a later
  normal build. Switches: `-DVIRTIO_GPU_TEST_FORCE_ON` (enable without the
  loader flag, for local runs, because of ops #30) and
  `-DVIRTIO_GPU_TEST_FAIL_AFTER=N` (flush N is queued but never notified,
  so the device really never answers). Each one logs a WARNING at boot.
- `scripts/qemu_run.sh --virtio-gpu --screenshot` also writes
  `screen-virtio.ppm`, the virtio head (`-device virtio-gpu-pci,id=vgpu0`).

Measured (QEMU 10.2 with KVM, this machine, 2026-11-30, switch forced on):

```
[VIRTIO] TSC 3494 MHz (not reported invariant), used to bound waits; spin cap kept
[VIRTIO-GPU] GET_DISPLAY_INFO answered in 52 us, 408 bytes, OK_DISPLAY_INFO
[VIRTIO-GPU] scanout 0: 1280x800 at 0,0
[VIRTIO-GPU] ready; the scanout is set up on the first fb.flip / fb.flip_rects
[VIRTIO-GPU] first frame: setting up the scanout
[VIRTIO-GPU] resource 1: 1280x800 B8G8R8X8, backing 1000 pages at 0000000012478000, full-screen transfer 1474 us
[VIRTIO-GPU] display active: scanout 0 shows the resource; fb.flip and fb.flip_rects present through virtio, GOP is the fallback
[VIRTIO-GPU] flush 1: average 379 us, max 379 us (transfer + flush round trips)
[VIRTIO-GPU] flush 1000: average 600 us, max 2127 us (transfer + flush round trips)
```

Forced timeout (`VIRTIO_GPU_TEST_FAIL_AFTER=300`):

```
[VIRTIO-GPU] TEST: flush not notified, forcing a timeout
[VIRTIO-GPU] ERROR: flush 300 failed: timed out after 100000 us; falling back to the GOP framebuffer for the rest of this boot
[VIRTIO-GPU] device reset, pages freed
```

Gate results:

| Check | Result |
| --- | --- |
| Desktop on the virtio head | Yes. The virtio head's capture matches a normal (GOP) run of the same tests on 98.16% of pixels. The only differences are the clock and the rotating cube of `nxgpudemo` (x 66..1192, y 8..305), checked by eye. The VGA head stays on the boot screen, so frames really go through virtio |
| `fbtest`, `nxgpudemo`, `fdtest` with virtio active | pass |
| Forced timeout falls back | Yes, after 100 ms. The GOP capture afterwards matches the normal run on 98.18% (same two regions), and `fbtest`, `nxgpudemo`, `fdtest` and `wintest` pass after the fallback |
| Flush latency logged | Yes: average about 0.6 ms, max 2.1 to 2.5 ms (two round trips per frame) |
| Switch off (normal image), with and without the device | One `off` line, no PCI lookup; `fdtest`, `fbtest`, `nxgpudemo`, `wintest` pass |
| Switch forced on, no device | "no virtio-gpu device found"; desktop and tests as normal |
| Host tests (`--werror`) | pass |

`wintest` and ops #29: run three times in a row on each image with the
device present, the forced-on image passed 2 of 3 and the normal image
(probe off) passed 2 of 3. Both failures were the same check, "all memory
back after the crash", with exactly 593920 bytes missing. The driver
allocates nothing after the first frame. This is the existing flake
(ops #29), not this change.

Concurrency: only one CPU runs the kernel today (the other CPUs are never
started), and fb.flip runs with interrupts off, so the driver state has no
lock. It will need one when SMP arrives.

Reviewed on 2026-11-30 by eight parallel review passes (hostile device
input, memory and DMA, syscall security, concurrency and timing, failure
paths, CLAUDE.md compliance, test mutations, documentation). Fixed from
that: the fallback for `fb.flip` with no frame, the unbounded reset wait
without a calibrated clock, the test switch leaking into a normal build,
the unused tail of the backing page, an upper bound on the calibrated
rate, the dropped last pixel per row of odd-width modes in the old
`fb.flip` copy, 22 new host-test checks (every surviving mutation
killed), and these docs.

Not verified: the loader half (flag file to bit 2) end to end, as in G3.1
(ops #30). A device that answers with errors (instead of timing out) was
checked only in the host test. Kernel text drawn on the GOP after the
switch, such as a panic screen, does not appear on the virtio head; the VGA
head still shows it.

Copyright (c) 2025-2026 KetiveeAI
