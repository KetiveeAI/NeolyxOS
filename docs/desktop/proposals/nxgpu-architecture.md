# Proposal: NXGPU, the native GPU and rendering architecture

Status: **phases G0 to G2 approved by the project owner on 2026-11-29; G0, G1
and the demo half of G2 delivered** (see [nxgpu-api-and-nxir.md](nxgpu-api-and-nxir.md)). Everything
from G3 on is still a proposal. Every kernel item in it needs the owner's
sign-off before code lands (see `CLAUDE.md`).

Written 2026-11-29 against `main` at 6abe79d. Facts about the current code
come from `docs/STATUS.md`; nothing below was run or measured.

## Goal

One rendering architecture that serves, in this order of arrival:

1. The desktop and ordinary apps (today, CPU, works).
2. Professional apps (Adobe-class: colour-managed, wide-gamut, 16-bit and
   float surfaces, pen input, large canvases).
3. Games, up to AAA scale (a GTA-class engine in the long run).
4. Workstation and server use (multi-monitor, headless, remote display).

The OS is free for everyone with no licence charge. Developers sell apps
through the NeolyxOS store. The architecture must not depend on any
third-party kernel, driver stack, or framework (`CLAUDE.md`).

## Where we are (from `docs/STATUS.md`)

| Piece | State |
| --- | --- |
| Display | UEFI GOP framebuffer only. No modesetting, no vsync, no hardware cursor |
| `nxgfx_kdrv`, `nxrender_kdrv`, NXGame syscalls 110-119 | Mock: `flip` and `wait_vblank` return 0 and do nothing |
| 2D renderer | NXCanvas, on the CPU, in the desktop process. Real and well tested |
| Window server | Built into the desktop (`desktop/shell/nxserver`), protocol 1.1, shared-memory surfaces |
| Kernel | Shared memory, IPC channels and ports done. No threads, no SMP, no `mmap` |
| `gui/nxrender_c` | Not used by anything. About 12k lines |

The honest read: the 2D and window-server side is far along. Everything
between "a program wants the GPU" and "pixels leave the GPU" does not exist.

## The Metal / Direct3D 12 shape

Metal, D3D12 and Vulkan share one idea: the application records work into
**command buffers**, submits them to a **queue**, and tracks completion with
**fences**. The driver does not guess. That is what scales to AAA games, and
it is also cheap to implement well because the driver stays small. NXGPU
copies the shape, not the names or the code.

```
 App / game / Adobe-class app / desktop shell
        |
        v
 NXGPU API (C, user space, explicit)          <- the one public API
   device, queue, command buffer, pipeline,
   buffer, texture, sampler, fence, swapchain
        |
        +--> NXSL shader compiler  (source -> NXIR -> backend code)
        |
        v
 Backend (one per GPU family, user space "UMD")
   software  |  virtio-gpu  |  intel  |  amd  |  nvidia
        |
        v   (the only kernel surface)
 Kernel GPU device object
   per-process contexts, GPU memory, submit, fences,
   display scanout (modeset, flip, vblank)
```

2D drawing (`NXCanvas`, `NXGFX`) becomes a client of NXGPU, with the current
CPU path kept as a backend for good (see "Software backend").

## Key decisions

### 1. Start with a software backend (needs no kernel change)

The first NXGPU backend is a CPU implementation of the same API: a tiled
software rasterizer plus an NXIR interpreter or compiler. It is:

- the **reference** the hardware backends are tested against (same scene,
  compare images, as `nxc_test` already does);
- the **fallback** on any machine with no supported GPU (VMs, new hardware,
  failed driver), so the OS never has a black screen;
- the way to **design and test the API now**, and to start porting the
  desktop and writing games before any GPU driver exists.

This is the largest step that carries no kernel risk, so it goes first.

### 2. First hardware target is virtio-gpu, not a vendor GPU

Real GPU drivers (Intel, AMD, NVIDIA) are the largest single cost in an OS.
Each is years of work, and NVIDIA publishes the least. A free OS should not
start there.

virtio-gpu is documented, open, and runs in QEMU/KVM, so:

- development and CI work on the existing QEMU flow (`scripts/qemu_run.sh`);
- the same driver covers cloud and server guests, which fits the server goal;
- it already exists in `docs/STATUS.md`'s release list ("virtio-gpu 2D
  driver with hardware cursor"), so it is not new scope.

After 2D, virtio-gpu's 3D mode lets guests use the host GPU. That gives real
GPU speed in a VM before any native driver exists. I have not verified what
QEMU configuration this needs; step G3 below starts by checking it.

### 3. Native GPU drivers in this order

1. **Intel** (open programming documentation, large installed base, laptops).
2. **AMD** (open documentation, workstations and consoles-class GPUs).
3. **NVIDIA** last. Its documentation is the thinnest; this may need a
   different strategy (a thin driver on its published GSP firmware interface)
   and is a decision for later, not now.

Plan on "games on a virtual GPU first, native drivers later". Say so in the
public roadmap so nobody expects GTA on bare metal in version 1.

### 4. Own shader language and IR, not a port

- **NXSL**: the shader language. Small, C-like, explicit.
- **NXIR**: the intermediate form every backend consumes. Validated, with a
  fixed instruction set, so a hostile shader cannot escape (shaders come from
  store apps and are untrusted input).
- Later: a front end for HLSL- or GLSL-like source, so existing engines can
  port. That is an add-on over NXIR, not a prerequisite.

A Vulkan-compatible layer on top of NXGPU is possible later and would be a
store-friendly way to bring existing engines. It is optional and out of scope
here. Doing it in-tree keeps the "no third-party framework" rule.

### 5. Compositor and games share the display, with direct scanout

- Windows are NXGPU textures. The compositor draws them on the GPU once a
  hardware backend exists; damage tracking from `compositor-efficiency.md`
  stays.
- A fullscreen game gets **direct scanout**: its swapchain buffer is flipped
  to the screen with no copy and no compositor in between. That is how
  fullscreen games reach full frame rate.
- **Frame pacing** is a first-class feature: vblank events, present
  timestamps, and a "present at time T" call. Without them games stutter.
- NXGame syscalls 110-119 are replaced by the swapchain, not extended.

### 6. Colour and pro-app needs are part of the design from day one

Adobe-class software needs these in the API, not bolted on later:

- surface formats: 8-bit sRGB, 10-bit, 16-bit float, 32-bit float;
- wide-gamut and HDR display metadata, and a per-display colour profile
  (ICC) the compositor applies;
- large textures (16k and up), tiled, with sparse residency later;
- compute queues (filters, image processing), not just graphics;
- pen pressure, tilt, and raw high-rate input.

### 7. Process and security model

- Each process gets its own GPU context and GPU address space. One app can
  never read another app's textures.
- The kernel validates every submit (sizes, handles, ranges). GPU memory is
  zeroed before reuse, as shared memory already is.
- A **GPU reset and watchdog** path: a hung GPU kills the offending context,
  not the desktop. This is a hospital-and-workstation requirement.
- Shaders are validated and may be bounds-checked by the backend.
- Everything is logged: context create, submit failures, resets.

## Kernel surface (needs owner sign-off)

Everything below is new kernel interface. Numbers come from the owner when
approved. The design keeps it as small as possible: one device object, not a
syscall per drawing call.

| Item | Purpose |
| --- | --- |
| PCI and virtio transport, virtio-gpu driver | Find the device, talk to it |
| `gpu.open` / `gpu.ctx_create` / `gpu.ctx_destroy` | Per-process context |
| `gpu.mem_alloc` / `gpu.mem_map` / `gpu.mem_free` (handles, per `kernel-shm-ipc.md`) | GPU memory that user space can map; shareable between processes |
| `gpu.submit` + `gpu.fence_*` | Send a command buffer, wait on completion; works with `obj.wait` |
| `display.*`: list outputs, modeset, flip with vblank event, hardware cursor | Replaces the GOP-only path; multi-monitor |
| `mmap`/`munmap` (already on the TODO) | Engines allocate heavily |
| Threads and SMP (already on the TODO) | A game engine needs worker threads. Without them there is no AAA path |
| Raw per-process input stream (already on the TODO) | Games need low-latency input that does not go through the desktop queue |

Not in the kernel: shader compilation, command encoding, the API itself.
Those run in user space, so a bug there crashes one app, not the OS.

## Phases

Each phase has a gate that can be checked in QEMU or on the host. A phase is
not done until its gate passes.

| Phase | Work | Needs kernel sign-off | Gate |
| --- | --- | --- | --- |
| **G0** | Write the NXGPU API header and spec (`sdk/nxgpu/`), the NXIR format, and a validator | No | Spec reviewed by the owner; validator rejects a fuzz corpus without crashing |
| **G1** | Software backend: buffers, textures, pipelines, tiled rasterizer, NXIR execution | No | Host test renders a reference scene; image hash is stable; compared with NXCanvas on 2D cases |
| **G2** | Move NXGFX and a demo (spinning lit mesh, textured) onto NXGPU/software; swapchain on the existing `fb.flip_rects` | No | Demo runs in a window in QEMU; frame time logged |
| **G3** | virtio-gpu driver, display `modeset`/`flip`, hardware cursor. Detailed in [virtio-gpu-display.md](virtio-gpu-display.md) (proposal): behind the existing `fb.*` syscalls, no new syscall, GOP kept as fallback, default off at first | **Yes** | Boots in QEMU with virtio-gpu; flush completes with no corruption and its latency is measured; cursor off the CPU path. **Not a vblank:** virtio-gpu has none (see the proposal), so the earlier gate "real vblank; no tearing" is restated |
| **G4** | GPU memory, contexts, submit, fences; virtio-gpu 3D backend | **Yes** | Same demo on the host GPU via virtio-gpu; scene matches the software backend within a set tolerance |
| **G5** | Compositor on the GPU; direct scanout for fullscreen; frame pacing | Partly | Fullscreen demo flips with no copy; present timestamps match vblank |
| **G6** | Threads, SMP, `mmap`, raw input (the engine prerequisites) | **Yes** | A multithreaded benchmark scales with cores; input latency measured |
| **G7** | Intel native driver | **Yes** | Boots and displays on a reference machine; GPU reset test passes |
| **G8** | Compute queues, float and HDR formats, colour management | Partly | Image-processing sample matches a CPU reference |
| **G9** | AMD, then NVIDIA decision; Vulkan-compatible layer for engine ports | **Yes** | Per driver |

G0 to G2 can start now without any kernel change. They give the store and
the SDK something real to target while the kernel work is reviewed.

## Risks and honest limits

- **GTA-class on bare metal needs G6 to G9**, plus audio, a fast filesystem
  with streaming reads, and a lot of engine-side work. That is a multi-year
  road. The architecture does not block it; it does not shorten it either.
- A software backend will not run AAA games at playable speed. Its job is
  correctness, fallback and bring-up.
- Everything here is **unmeasured**. Frame costs and driver effort are
  estimates until G1 and G3 produce real numbers.
- Nothing has run on real hardware yet (`docs/STATUS.md`). Display and GPU
  work is where that gap hurts most, so G3 and G7 need reference machines
  early.
- A paid store means the store itself, signing, sandboxing and payments are
  separate large projects. This document covers only the rendering side.

## Open questions for the owner

1. Approve G0 to G2 as the next work (no kernel change)?
2. Approve virtio-gpu as the first hardware target, and Intel before AMD?
3. Keep `gui/nxrender_c` for its widget and layout code and retire its
   unused GPU sketch (`gpu_driver.c`, `nxserver_compositor.c`), or retire it
   whole? It is not used today.
4. Shader language: your own NXSL only at first, or a GLSL/HLSL-like front
   end from the start?
5. When should threads and SMP (G6) be scheduled? They gate everything for
   games and are the biggest kernel change.

Copyright (c) 2025-2026 KetiveeAI
