# Proposal: virtio-gpu 2D driver as the display backend (NXGPU phase G3)

Status: **approved by the project owner (PR #72, 2026-11-29). G3.1 (probe)
and G3.2 (2D display with GOP fallback) are implemented; see "G3.1 as built"
and "G3.2 as built" at the end. G3.3 (hardware cursor) was amended on
2026-12-22, when the owner chose to add one syscall, `cursor.image` (168),
and is implemented; see "G3.3 amendment" and "G3.3 as built". G3.4 (on
by default when the device is present, `novirtiogpu.flg` turns it off) was
chosen by the owner on 2026-12-23 and is implemented; it passed a
60-minute soak; see "G3.4 as built".**
It touches the kernel, the display path
and the boot sequence, which `CLAUDE.md` lists as "ask before acting".
G3.1 and G3.2 add no syscall and change no syscall number or signature;
G3.3 adds `cursor.image` and gives `cursor.set` a return value of 1 in one
new case (both described in "G3.3 amendment").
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
command.

*Amended 2026-12-22:* the desktop hides the kernel arrow and draws its own
anti-aliased cursor into every frame, so the plan above alone would never
be used by the desktop. G3.3 also adds `cursor.image` (syscall 168), which
lets the window server hand the kernel its own cursor picture. See
"G3.3 amendment".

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

### 7. Rollout: default off (until G3.4)

Because this changes the display path, it ships **disabled**. It turns on only
when the boot volume has `\EFI\BOOT\virtiogpu.flg` (the same mechanism as
`diagnose.flg`; the loader tells the kernel). Only after the QEMU gates below
pass and the owner agrees does a later change make it the default when a device
is present. A machine without the file, or without the device, runs exactly as
today.

G3.4 (2026-12-23) is that later change: the kernel uses the device by
default, and `\EFI\BOOT\novirtiogpu.flg` turns it off. `virtiogpu.flg` no
longer does anything (the loader says so). A machine without the device runs
as before. The off switch needs the G3.4 loader: a loader built before it
does not read `novirtiogpu.flg`, so with an old `BOOTX64.EFI` and a new
kernel virtio-gpu is on whatever files exist.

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
| **G3.3** | Cursor queue, and `cursor.image` (amended 2026-12-22) | Pointer moves with no frame copy (counted in the log); cursor image matches the fallback arrow; the desktop's own cursor is the hardware cursor, and after a forced fallback the desktop draws it again |
| **G3.4** | Make it the default when the device is present (needs owner agreement after soak; agreed 2026-12-23: on by default, `novirtiogpu.flg` off switch, 60-minute scripted soak) | The CI image boots both ways (CI boots it three ways: no device, device, device with `novirtiogpu.flg`) |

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
An old loader leaves the bit at 0, and an old kernel ignores it. (Superseded
by G3.4: the kernel ignores bit 2 and uses bit 3, `novirtiogpu.flg`, as the
off switch.)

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
  loader flag, for local runs, because of ops #30; since G3.4 it means "on
  even with `novirtiogpu.flg`") and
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

## G3.3 amendment (2026-12-22, owner decision)

Asked in chat on 2026-12-22 whether the desktop's own cursor should use
the hardware cursor, the owner chose a new syscall over "the desktop
switches to the kernel arrow" and over "kernel only, as first planned".
This section is the spec for it. The registry's doc-only `[ABI]` batch
step was skipped: the decision was made in that chat and this pull request
carries the spec, the registry row and the code together. Not using an ABI
flag (registry rules 5 and 6) is part of the same decision and is for the
owner and S10 to confirm when reviewing.

### `cursor.image` (syscall 168, S9 block, system processes only)

```c
int cursor.image(const uint32_t *pixels, uint32_t size, uint32_t hot);
/* size = width | height << 16, each 1..64; hot = hot_x | hot_y << 16,
 * hot_x < width, hot_y < height. pixels: width * height words, row by row,
 * no padding, premultiplied 0xAARRGGBB (the desktop's surface format). */
```

- Returns 0: the hardware cursor now shows this picture at the
  `cursor.set` position, hot spot on the pointer, shown only while
  `cursor.set`'s `visible` is 1. The caller must stop drawing its own
  cursor into frames.
- `-ENODEV`: no hardware cursor (virtio display off, never started or
  already fallen back). The caller keeps drawing its own cursor. An older
  kernel answers `-ENOSYS`, which the caller treats the same way. No ABI
  flag is used: the answer itself tells the caller everything, and only
  five flags are left.
- `-EPERM` (not a system process; checked first; the first 8 per boot are
  logged, then one notice),
  `-EINVAL` (size or hot spot out of range, or high bits set), `-EFAULT`
  (pixels not the caller's readable memory), `-EIO` (the device failed
  while the picture was sent; the display has fallen back to GOP). A
  fallback that happens earlier in the call, while the display is being
  started, gives `-ENODEV`. Refusals other than `-EPERM` are logged too
  (the first 8 per boot).
- `pixels == 0`: stop using the caller's picture; the kernel arrow is the
  hardware cursor again. Returns 0.

The kernel copies the picture (at most 16 KiB) and converts it to
straight alpha, which the host's cursor plane takes. One picture at a
time, for the whole system: the window server owns the pointer.

### `cursor.set` (128): one new return value

Unchanged for every existing caller: it stores the position and
visibility and returns 0. New: once a `cursor.image` picture was
accepted, if the virtio display later falls back to GOP, `cursor.set`
returns 1 (`NX_CURSOR_SOFTWARE` in `nx_fb.h`) to the process that gave the
picture, from then on, until it calls `cursor.image` again (a new picture
or `pixels == 0`). That tells the window server to draw its own cursor
again. Every other process gets 0, so nothing learns of the fallback from
`cursor.set` unless it owned the picture.

### Kernel behaviour

- While the virtio display is active, the kernel arrow is uploaded as a
  64x64 cursor resource the first time `cursor.set` or `fb.flip` runs, and
  `fb.flip` stops drawing the arrow into the frame. `fb.flip` with no frame
  (pointer moved only) then sends nothing but the cursor command.
- `cursor.set` sends `MOVE_CURSOR` only when the position changed, and
  `UPDATE_CURSOR` when visibility changed. The position is clamped to the
  screen. Each command waits for the device (bounded, 100 ms) on the cursor
  queue; a timeout falls back to GOP exactly as a failed flush does.
- Moves, their round trips and the number of frame flushes are logged at
  moves 1, 10, 100, 1000 and every 10000, so "the pointer moved with no frame
  copy" can be read from the log.
- After a fallback the kernel draws its arrow into frames again (for
  `fb.flip` users) and `cursor.set` answers 1 to the window server.

### Desktop behaviour

`nxui` tries `cursor.image` once with its pre-rendered 32x32 cursor (hot
spot 4,3). On 0 it stops drawing the cursor and calls `cursor.set` every
tick (the kernel ignores repeats), so pointer moves damage nothing. On 1
from `cursor.set` it hides the kernel cursor, draws its own again and
damages the cursor box.

### Not covered

QEMU's `screendump` captures the scanout without the cursor plane, so the
cursor picture is checked by a host test (the uploaded arrow equals the
arrow the kernel draws in software, pixel for pixel; the premultiplied to
straight conversion) and by QEMU's own trace of the cursor commands, not by
a screen capture.

## G3.3 as built (2026-12-22)

Files: `kernel/src/core/nx_cursor.c` (new; `cursor.set`, `cursor.image`, the
software arrow and the hardware cursor state, moved out of `syscall.c`),
`kernel/include/core/nx_cursor.h` (kernel-internal), `kernel/include/core/cursor_image.h`
(the arrow bitmap and the picture conversions, no kernel dependencies),
cursor functions in `virtio_gpu.c` and encoders in `virtio_proto.c`,
`cursor.image` constants in `nx_fb.h`, syscall 168 in `syscall_table.def`
and `syscall.h`, wrappers in nxlibc (`nxsys_cursor_image`) and
`desktop/include/nxsyscall.h` (`nx_cursor_image`), and the desktop's switch
in `nxui.c` and `desktop_shell.c`.

- **Cursor resource.** Resource 2, 64x64 `B8G8R8A8`, four pages below
  4 GB, created on the first cursor use. A picture is copied into it, sent
  with `TRANSFER_TO_HOST_2D` on the control queue, then `UPDATE_CURSOR` on
  the cursor queue. The cursor queue has its own request and response slots
  in the command page. QEMU returns cursor buffers with 0 bytes written, so
  only the completion and its length are checked.
- **`MOVE_CURSOR` carries the resource id.** QEMU takes visibility from it
  on every cursor command (the spec says MOVE only uses the position), so
  sending 0 there would hide the pointer.
- **Failures.** A cursor command that times out or completes wrongly falls
  back to GOP exactly as a failed flush does. Running out of memory for the
  cursor's pages keeps the virtio display and the software cursor, and is
  never retried (resource 2 already exists then).
- **Premultiplied in, straight out.** `cursor.image` takes the desktop's
  own surface format; the kernel converts it, since QEMU's cursor plane
  takes straight alpha.

Measured in QEMU 10.2 with KVM on 2026-12-22, test kernels as in G3.2
(`VIRTIO_GPU_TEST`), with 24 pointer moves sent through the QEMU monitor
while `ticker` ran:

```
[VIRTIO-GPU] cursor resource 2: 64x64 B8G8R8A8, backing at 0000000012756000
[CURSOR] hardware cursor: kernel arrow; pointer moves copy no frame
[CURSOR] cursor.image 32x32 hot 4,3 from PID 1: hardware cursor
[NXUI] cursor: hardware cursor
[VIRTIO-GPU] cursor move 1: average 32 us, max 32 us; frame flushes so far 1088
[VIRTIO-GPU] cursor move 10: average 36 us, max 76 us; frame flushes so far 1315
```

QEMU's own trace (`-d trace:virtio_gpu_update_cursor`) showed the hidden
definitions, one `update` with resource 2 when the desktop showed the
pointer at 640,400, then one `move` per pointer move.

| Gate | Result |
| --- | --- |
| Pointer moves with no frame copy, counted in the log | **Met in the kernel:** a move is one `MOVE_CURSOR` (31 to 93 us round trip over two runs), the cursor is never drawn into a frame, and `fb.flip` with no frame flushes nothing. **Not met by the desktop as a whole:** see below |
| Cursor image matches the fallback arrow | Host test: the uploaded picture composited over a background equals the software arrow pixel for pixel. Not checked on screen: `screendump` leaves the cursor plane out (the virtio-head capture has no arrow, as expected) |
| The desktop's cursor is the hardware cursor | Yes (`[NXUI] cursor: hardware cursor`, hot spot 4,3, QEMU trace) |
| After a forced fallback the desktop draws it again | Yes: flush 300 timed out, then `[CURSOR] hardware cursor gone` and `[NXUI] cursor: hardware cursor gone; drawing it into frames again`; the GOP capture shows the desktop's own arrow at the pointer, identical to the normal image; ticker, fbtest, nxgpudemo, fdtest and wintest passed afterwards |
| Normal image, device present (probe off) | ticker, fbtest, nxgpudemo, fdtest, wintest pass; `[NXUI] cursor: drawn into frames`; no cursor commands in the QEMU trace |
| Forced image, device present | the same five pass |
| Both kernels without the device | fbtest, fdtest pass; desktop draws its own cursor |
| Host tests (`--werror`) | 39 pass; `cursor_image_test` 134 checks (nx_cursor.c against a fake driver: privilege, arguments, fallback, "lost" told only to the picture's owner, no retry), `virtio_proto_test` 560296 checks, libc ABI check 95 syscalls |

**Why the desktop still copies frames when the pointer moves.** The
window-protocol spec (Decision 3, approved 2026-11-01) has the desktop
redraw the whole screen for one second (`SETTLE_MS`) after any input,
pointer motion included, so hover effects are drawn. That rule, not the
cursor, makes the frames: during the moves both the hardware-cursor image
and the normal image drew 185 to 217 full frames per 300 ticks. The
hardware cursor removes the cursor's own drawing and damage; making a bare
pointer move draw nothing needs hover-aware damage in the desktop, which
changes that approved spec, so it is left for the owner.

Follow-up (2026-12-23, owner's go-ahead in chat): Decision 3 now has a
"quiet pointer moves" amendment. A move that stays in one app window's
content, with nothing the shell draws reacting to the pointer there, is
no longer shell activity. Measured in QEMU with wintest's window and 41
pointer moves (one into the window, 40 inside it): 39 to 40 moves were
quiet on each image, and while they ran the desktop drew no full frames,
only wintest's own damage (about 5500 px per frame) plus, without the
hardware cursor, the cursor's two rectangles. The damage self-check build
(`DESKTOP_DAMAGE_VERIFY`) found 0 differing shell pixels in every frame.

Reviewed on 2026-12-22 by five parallel passes (syscall security, virtio
spec and hostile device, cursor state machine, desktop and ABI, docs and
registry). Fixed from that: `fb.flip` lost the arrow for good after a
fallback in an earlier call (it now syncs the cursor on every call, and
draws the arrow onto the GOP framebuffer when its own flush falls back);
`cursor.set`'s `NX_CURSOR_SOFTWARE` went to every caller (now only to the
picture's owner, so no app learns of a fallback that way); refused
`cursor.image` calls are now logged; doc wording; the two 64-pixel
constants are tied by a static assert; more host-test cases. Left as they
are, and why: any app can make the kernel send cursor commands through
`cursor.set`, as it can send flushes through `fb.flip` (both `PRIV_USER`
before this change); a software arrow drawn into the GOP before virtio
starts can stay on screen until the next full frame (as before G3.3); the
pointer is invisible for one tick (16 ms) after a fallback until the
desktop's next `cursor.set`; if the desktop exits, its picture stays the
hardware cursor (the desktop is the session).

Not verified: the kernel arrow shown on screen by the hardware cursor (no
test program uses `fb.flip` with `cursor.set`; it was defined, hidden, on
every forced boot, then replaced by the desktop's picture); a cursor-queue
timeout in QEMU (only host-tested; it uses the same fallback as a flush);
the loader flag path (ops #30, as before; booted in G3.4).

## G3.4 as built (2026-12-23)

Owner decisions of 2026-12-23: the kernel turns virtio-gpu on by default,
with an off flag; the gate is a scripted 60-minute soak.

**Switch.**
- `g_virtio_gpu_enabled` in `virtio_gpu.c` now starts at 1. When a
  1AF4:1050 device is present, the driver probes it and takes over the
  display on the first `fb.flip` / `fb.flip_rects`, as described in
  G3.2.
- With no device it logs `no virtio-gpu device (1AF4:1050); the GOP
  framebuffer is the display` and does nothing else. This is what every
  real PC sees, and the only change there is that log line.
- `\EFI\BOOT\novirtiogpu.flg` turns it off for one boot. The loader
  sets boot flag bit 3 (`NEOLYX_BOOT_FLAG_NO_VIRTIO_GPU`, 0x8) in the
  "FLGS" word. `boot_apply_loader_flags` calls
  `virtio_gpu_set_enabled(0)` before the probe runs, and logs
  `[BOOT] novirtiogpu.flg: virtio-gpu turned off for this boot`. The
  driver then logs `off (\EFI\BOOT\novirtiogpu.flg); not probing` and
  touches no PCI register.
- The old opt-in `virtiogpu.flg` (bit 2) is ignored:
  - the G3.4 loader prints that it is no longer needed and no longer
    sets bit 2;
  - a kernel that receives bit 2 from an older loader logs that it
    ignores it.
- **Old loaders:** a loader built before G3.4 does not read
  `novirtiogpu.flg`. On such a boot the off switch has no effect, and
  the shipped G3.4 loader (`boot/BOOTX64.EFI`, rebuilt) is needed.
- The `VIRTIO_GPU_TEST_FORCE_ON` test build now means "on even with
  `novirtiogpu.flg`". `VIRTIO_GPU_TEST_FAIL_AFTER` is unchanged.
- No syscall, structure layout or memory map changed. `bootlog_test`
  checks bit 3:
  - it is a different bit from bit 2;
  - it decodes on its own;
  - a pixel format never sets it;
  - an old loader's word never sets it.

**Measured in QEMU with KVM, 2026-12-23** (2 CPUs, 4 GB):
- **Real loader flag path.** This was the first time it was booted; it
  had not been booted locally before (ops #30).
  - With the G3.3 loader, `virtiogpu.flg` gave "virtiogpu.flg found",
    then `[BOOT] virtiogpu.flg: virtio-gpu probe enabled`, then
    "display active". `fbtest`, `nxgpudemo`, `fdtest` and `wintest`
    passed.
- **Five boots of the G3.4 image:**
  - **No device:** `fdtest` and `wintest` pass, and the desktop draws
    its own cursor.
  - **`--virtio-gpu`:** `fbtest`, `nxgpudemo`, `fdtest` and `wintest`
    pass, the display is active, and the hardware cursor is defined.
  - **`--virtio-gpu` with `novirtiogpu.flg`:** the loader and kernel
    log the off switch, the driver does not probe, `fbtest` and `fdtest`
    pass, and the cursor is drawn in software.
  - **`--virtio-gpu` with the old `virtiogpu.flg`:** the loader says it
    is not needed, the display is active, and `fdtest` passes.
  - **A `VIRTIO_GPU_TEST_FAIL_AFTER=300` kernel:** after the forced
    timeout it logged "flush 300 failed: timed out after 100000 us;
    falling back". The display went back to GOP and the desktop drew
    its own cursor again. `fbtest`, `nxgpudemo` and `fdtest` passed
    after that.
- **60-minute soak with `--virtio-gpu`:** `memprobe`, then 28 rounds of
  `wintest` (with 32 pointer moves over its window), `fbtest` and
  `nxgpudemo`, with `memprobe` after round 14 and at the end.
  - All 87 runs passed. There were no `[VIRTIO-GPU] ERROR` or
    "falling back" lines.
  - There were 370,000 frame flushes, averaging 189 us; the slowest was
    19.9 ms, against the 100 ms limit. Cursor moves averaged 11 to
    18 us.
  - Free memory was 3,875,612 KB at the start, 3,870,496 KB after round
    14 and 3,870,496 KB at the end. The drop happens once, early, and
    memory stays flat after that.
  - The kernel heap in use rose from 180 KB to 465 KB to 734 KB, about
    10 KB per round. A control run of 6 rounds of the same shape grew
    from 180 KB to 312 KB both with and without virtio-gpu, so this
    growth was already there before G3.4 and is not caused by this
    driver. The driver takes only physical pages, once, when the display
    starts. The heap growth is tracked as its own task.

**CI** (`qemu-smoke`, timeout 60 minutes) boots the image three ways:
- **No device:** expects the "no virtio-gpu device" line and fails on
  "display active".
- **`--virtio-gpu`:** runs `fbtest`, `nxgpudemo`, `fdtest` and
  `wintest`; expects "display active" and fails on "falling back".
- **`--virtio-gpu` with `novirtiogpu.flg`:** runs `fdtest`; expects
  "[VIRTIO-GPU] off (" and fails on "display active".

Not verified:
- real hardware with a virtio-gpu device (other hypervisors);
- a cursor-queue timeout in QEMU (host-tested only, as in G3.3);
- the kernel arrow shown by the hardware cursor (as in G3.3).

Copyright (c) 2025-2026 KetiveeAI
