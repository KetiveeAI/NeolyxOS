# Proposal: virtio-gpu 2D driver as the display backend (NXGPU phase G3)

Status: **proposal, awaiting the project owner's sign-off. No code and no kernel
change was made with this document.** It touches the kernel, the display path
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

Copyright (c) 2025-2026 KetiveeAI
