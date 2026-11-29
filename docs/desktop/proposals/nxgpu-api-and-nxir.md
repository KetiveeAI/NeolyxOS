# NXGPU API 1.0 and NXIR 1.0 (phases G0, G1 and G2)

Status: **G0, G1 and the G2 demo delivered, 2026-11-29.** Phase G0 was approved by the
project owner on 2026-11-29; G1 was started on the owner's "continue" the same
day. No kernel change in either. Parent plan:
[nxgpu-architecture.md](nxgpu-architecture.md).

What exists after G1:

| Piece | Where | State |
| --- | --- | --- |
| API header | `sdk/nxgpu/nxgpu.h` | Real: compiles as C11 and C++11 (`make -C sdk/nxgpu`) |
| NXIR format and validator | `sdk/nxgpu/nxir.h`, `nxir_validate.c` | Real, freestanding (no libc, no heap) |
| NXIR builder | `sdk/nxgpu/nxir_build.h` | Real, header only; assembles modules for tests, tools and the future NXSL compiler |
| Software backend | `sdk/nxgpu/soft/` | Real. Implements the whole API except what the table in "Software backend (G1)" lists. Runs on the host and, since G2, inside a NeolyxOS process (see "Demo on NeolyxOS (G2)") |
| Validator test | `tests/host/nxir_validate_test.c` | 199 checks |
| Backend test | `tests/host/nxgpu_soft_test.c` | 8,245 checks, pinned reference-image hash |
| NXCanvas comparison | `tests/host/nxgpu_vs_nxcanvas_test.c` | 63 checks |
| Demo program | `tests/userland/nxgpudemo/` | Real: `/apps/nxgpudemo`, a lit, textured, spinning cube in a window, on NeolyxOS in QEMU |
| Hardware backends, shader compiler | none | G3 onward, and the NXSL work |

## NXGPU API in one page

Explicit and low-level, in the style of Metal and Direct3D 12.

```
device -> queue -> command buffer -> submit(fence)
buffers, textures, samplers, shaders (NXIR), pipelines
swapchain: acquire -> draw -> present(at time, with damage)
```

Rules (full text in the header):

- Every call returns 0 or a negative `nxgpu_status_t`. Nothing aborts.
- Descriptors start with `struct_size`; a newer library treats missing
  trailing fields as zero. API 1.x only grows by addition.
- Handles are opaque and checked. A handle from another device or an already
  destroyed handle is `INVALID_ARG`.
- **Destroying an object that submitted work still uses is safe**: the
  library keeps it alive until the fence signals. (Metal and D3D12 leave this
  to the app; for a safety-critical OS the library does it.)
- A command buffer is recorded on one thread, submitted once, and consumed
  by the submit.
- **Everything is validated at submit**, in full, before the GPU sees it. A
  bad submit runs nothing.
- Pipeline creation links the stages (see the header: varyings, vertex
  attributes, color targets, binding kinds) and fails with `MISMATCH`.
- Presenting takes a target time (`present_at_ns`) and damage rectangles, and
  `nxgpu_swapchain_get_timing` reports vblank and dropped frames. This is the
  frame-pacing surface games need.
- Surface kinds: `OFFSCREEN` (software, tests), `WINDOW` (window server),
  `DISPLAY` (direct scanout, phase G5).
- Compute queues, HDR and float surfaces are named in the API now
  (`NXGPU_QUEUE_COMPUTE` returns `UNSUPPORTED`; the float formats and color
  spaces exist) so apps can be written against the final shape.

Not in 1.0, on purpose: multisampling, 3D and cube textures, storage buffers,
compute shaders, indirect draws, tessellation. Each is an addition.

## NXIR 1.0

A shader module is a flat little-endian byte string. The format is in
`nxir.h`. Properties that make it safe to accept from an untrusted app:

1. **No jumps.** Only `IF/ELSE/ENDIF` and `LOOP/BREAK_IF/ENDLOOP`.
2. **Bounded work.** Every `LOOP` has a constant bound (1 to 65536). The
   validator computes the worst-case instruction count of one invocation
   (loop bounds multiply, both branches of an `IF` count) and rejects above
   2^22 (4,194,304). The bound is computed with saturating arithmetic, so a
   deeply nested loop cannot overflow it.
3. **Typed registers, up to 256.** Scalars and 2 to 4 lane vectors of `bool`,
   `i32`, `u32`, `f32`. No structs, arrays or pointers.
4. **Definite assignment.** A register may be read only after it was written
   on every path. A write inside a loop does not count after `ENDLOOP`
   (the body may run zero times); a write in one branch does not count after
   `ENDIF`.
5. **Every output is written on every path** before `RET`.
6. **Declared memory only.** Inputs and outputs are in the io table;
   uniform blocks and textures are in the binding table with their sizes.
   Uniform reads must be 4-byte aligned and inside the block.
7. **One encoding.** Fields an opcode does not use must be zero.
8. **Total semantics.** No operation has undefined behaviour:

   | Operation | Result |
   | --- | --- |
   | `i32`/`u32` add, sub, mul, neg | wraps modulo 2^32 |
   | integer `DIV` by zero | 0 |
   | `i32` `INT_MIN / -1` | `INT_MIN` |
   | `ABS`, `NEG` of `INT_MIN` | `INT_MIN` |
   | `CAST` float to `i32`/`u32` | rounds toward zero, saturates, NaN gives 0 |
   | float operations | IEEE 754 single precision; NaN and infinity can appear at run time, but `CONST` may not encode them |

Stages in 1.0: vertex and fragment. Stage value 3 is reserved for compute
(phase G8). A vertex shader has exactly one position output (vec4 f32); a
fragment shader has 1 to 4 color outputs (vec4 f32) and may use `SAMPLE`.
Vertex varyings and fragment inputs are `f32`; vertex inputs may be `f32`,
`i32` or `u32`.

### Opcode summary

`D` is the destination register, `A B C` source registers. "same" means the
same type including lane count.

| Op | Fields | Typing |
| --- | --- | --- |
| CONST | D, imm | D scalar; bool needs 0 or 1; f32 must be finite |
| MOV | D, A | same |
| ADD SUB MUL DIV MIN MAX | D, A, B | same, base not bool |
| NEG ABS | D, A | same, base `i32` or `f32` |
| FMA | D, A, B, C | same, `f32` |
| SQRT FLOOR | D, A | same, `f32` |
| DOT | D, A, B | A and B same `f32` vectors; D scalar `f32` |
| EQ NE | D, A, B | A and B same; D bool with A's lanes |
| LT LE | D, A, B | as EQ, base not bool |
| AND OR | D, A, B | same bool |
| NOT | D, A | same bool |
| SELECT | D, A, B, C | A bool with D's lanes; B, C, D same |
| CAST | D, A | same lanes; bases differ; both in `i32`, `u32`, `f32` |
| EXTRACT | D, A, aux = lane | A a vector, lane in range; D the scalar of A's base |
| COMPOSE | D, A, B, [C], [aux] | D a vector of n lanes; n scalar sources of D's base |
| LOAD_IN | D, aux = io index | io entry is an input; type equals D |
| STORE_OUT | A, aux = io index | io entry is an output; type equals A |
| LOAD_UNI | D, aux = binding index, imm = byte offset | binding is a uniform; D not bool; aligned; in range |
| SAMPLE | D, A, aux = texture binding index, imm = sampler binding index | fragment only; A vec2 `f32`; D vec4 `f32` |
| IF | A | A scalar bool |
| ELSE ENDIF ENDLOOP | none | structure |
| LOOP | imm = bound | 1 to 65536 |
| BREAK_IF | A | scalar bool; inside a loop |
| RET | none | the last instruction, at nesting 0 |

Limits: 4096 instructions, 256 registers, 32 io entries, 16 bindings,
nesting depth 16, uniform block 4 bytes to 64 KiB.

## How the validator is tested

`tests/host/nxir_validate_test.c`:

- two reference modules with hand-computed cost (6 and 47);
- a targeted module for every one of the 26 error codes and for the main
  accept cases (typing of each opcode, definite assignment, outputs, cost
  boundary at 3 versus 4 body instructions of a 10^6 loop, nesting 16 versus
  17, instruction limit 4096 versus 4097);
- every proper prefix of a valid module is rejected;
- 400,000 deterministic mutants and noise buffers. Each is a separate heap
  block, so AddressSanitizer sees any over-read. About 10,000 are accepted,
  and each accepted module is **run on an independent reference interpreter**
  on random inputs, which checks the safety claims by execution: it stops
  within the validator's cost bound, never reads an unwritten register,
  writes every output, and keeps every uniform read in range.

Checked on 2026-11-29: the suite passes with `-O1`, `-O2`, and with
`-fsanitize=address,undefined`. Three deliberately broken copies of the
validator (branch definitions leaking out of an `IF`, no cost limit, loop
definitions surviving `ENDLOOP`) each fail the suite.

Limits of this test: the interpreter shares the author's reading of the
spec, so a misreading would be in both. The fuzzer only mutates two seed
modules. The validator has not been run on shaders from real apps (none
exist yet). Treat the format as 1.0-draft until the G1 backend has executed
real shaders through it.

## Software backend (G1)

`sdk/nxgpu/soft/`: `nxgpu_soft.c` (objects, handle checks, recording, submit
validation, swapchains) and `nxgpu_exec.c` (texel formats, the NXIR
interpreter, the rasterizer). `make -C sdk/nxgpu` builds `libnxgpu_soft.a` and
checks that it needs only these libc functions, all declared by `sdk/libc`:
`malloc calloc realloc free memcpy memmove memset strlen floorf sqrtf powf
fabsf`.

Execution is synchronous: `nxgpu_queue_submit` validates the whole buffer,
runs it, signals the fence and returns. There are no threads yet, so there is
no locking.

### Lifetime and validation as implemented

- Every handle is looked up in a process-wide registry first. A null,
  garbage, wrong-type, foreign-device or destroyed handle returns
  `INVALID_ARG`. (A destroyed object's address that is later reused by a new
  object of the same type is indistinguishable from that new object; that is
  the usual limit of handle checking.)
- Recording a command retains the objects it names. Destroying them before
  the submit is safe, and the submit still works (tested).
- A recording call that fails marks its command buffer as failed; the submit
  then returns `INVALID_STATE`, so a command that was not recorded can never
  silently change what a later submit does.
- A submit is checked in full first. A buffer that fails runs nothing (tested:
  a clear recorded before a bad draw does not happen) and is not consumed.
  A successful submit consumes the buffer.
- Render-pass state (pipeline, bindings, vertex and index buffers) does not
  carry from one pass to the next.
- Vertex fetches outside a buffer read zeros (robust buffer access), because
  index values are only known when the draw runs.

### Rendering rules (they define the reference image)

Screen origin top-left, y down; NDC +y up. Depth 0 to 1. Triangles are clipped
against `z >= 0` and `w >= 1e-6`; other planes are handled by the pixel
bounds. Positions snap to 1/256 pixel. Pixel centres are at +0.5 and edge ties
follow the top-left rule, so triangles that share an edge cover each pixel
exactly once. Varyings are perspective correct; depth is linear in screen
space. Counter-clockwise is judged as seen with NDC +y up. Textures sample mip
level 0 with the sampler's `mag_filter`.

### Not in the software backend

| Not done | Effect | When |
| --- | --- | --- |
| Anti-aliasing / multisampling | Edges are aliased. NXCanvas anti-aliases fractional edges, so the two differ on edge pixels (measured: 114 pixels for one rectangle) | Needs a design decision: MSAA in the API, or analytic coverage for 2D (`NXGFX` keeps using NXCanvas meanwhile) |
| Line and point topologies | `pipeline_create` returns `UNSUPPORTED` | When a user needs them |
| Mip selection | NXIR 1.0 has no derivatives; sampling uses level 0 | With derivatives in NXIR 1.1 |
| Window and display surfaces | `swapchain_create` accepts `OFFSCREEN` only | G2 (window server) and G5 |
| Threads, timing | No locking; `present` records no timestamps; `fence_wait` never blocks | With kernel threads and a clock |
| Performance | Measured once: a 1280x720 full-screen fill with trivial shaders takes about 22 ms (42 Mpixel/s) on one core of an i5-13600K | Not a goal of G1. It is a reference and fallback, not a desktop renderer |

### How the backend is tested

`tests/host/nxgpu_soft_test.c` renders real scenes through the public API and
reads the pixels back:

- exact coverage, winding and culling (six cases), clipping;
- **watertightness**: 373 random parallelograms (half built so the shared
  diagonal passes exactly through pixel centres: 713 such centres) drawn with
  additive blending; no pixel is covered twice, none strictly inside is
  missed, none strictly outside is drawn;
- affine interpolation (worst error 0) and perspective-correct interpolation
  (worst error 5e-8);
- depth in both draw orders, alpha blending, write masks;
- nearest and linear texture sampling, repeat addressing, uniforms, viewport
  and scissor, instancing, indexed draws, `base_vertex`, `first_instance`;
- formats: RGBA8, BGRA8, sRGB, RGB10A2, R8, RGBA16F, RGBA32F;
- every submit-time rejection above, handle checks, destroy-while-in-use,
  fences, swapchains, creation limits, pipeline linking;
- a reference scene (gradient, depth-hidden triangle, repeating checker
  texture, translucent quad) whose FNV-1a hash is pinned. The hash is
  identical at `-O0`, `-O2` and `-O3`. The image was inspected by eye once.

Run under AddressSanitizer, UBSan and the leak checker it passes with no
reports. Four deliberately broken rasterizers (ties never owned, ties always
owned, affine instead of perspective-correct, depth test ignored) each fail
the suite.

`tests/host/nxgpu_vs_nxcanvas_test.c` compares with NXCanvas (premultiplied
ARGB equals `BGRA8_UNORM` bytes on a little-endian host):

| Case | Result |
| --- | --- |
| Opaque pixel-aligned rectangles | identical (0 of 4096 pixels differ) |
| Alpha-blended pixel-aligned rectangles | within 1 level per channel |
| Horizontal gradient | identical |
| Rectangle with fractional edges | interior and outside identical; only the edge pixels differ (114), which is the anti-aliasing gap above |

Limits of this testing: it compares rectangles and a gradient, not text,
rounded corners or shadows; the reference interpreter in the NXIR test and the
backend interpreter share one author. The pinned hash only catches change, not
wrongness, so it depends on the by-eye check and the analytic tests above.

## Demo on NeolyxOS (G2)

`tests/userland/nxgpudemo/` is a separate NeolyxOS process (installed as
`/apps/nxgpudemo`, launched from the app drawer). It links nxlibc,
libnxwindow and the software backend sources, opens a 320x240 window, and
every frame renders a spinning cube with the public NXGPU API only:

- two NXIR shaders built with `nxir_build.h` (the vertex shader multiplies by a
  4x4 matrix with `DOT`, lights with a normal matrix and a light direction;
  the fragment shader samples a texture and scales it by the light);
- a pipeline with depth test, back-face culling, an indexed draw (24 vertices,
  36 16-bit indices), a uniform block rewritten every frame, a 64x64 texture
  uploaded through a staging buffer, linear filtering with repeat addressing;
- a render pass with colour and depth clears, then a texture-to-buffer copy,
  then a copy of the pixels into the window's shared buffer and a commit
  (the BGRA8 byte order of the render target equals the window's XRGB8888).

Checked on 2026-11-29, host: Intel i5-13600K, QEMU with KVM, 2 virtual CPUs,
2 GiB, an image built with `NX_SKIP_REOX_APPS=1 ./build_all.sh --werror` and
`./rebuild_image.sh`, run with
`scripts/qemu_run.sh --run "nxgpudemo:240:RESULT: PASS" --screenshot`:

| | Result |
| --- | --- |
| Boot to desktop | 3 s |
| Demo | `RESULT: PASS`: window opened, centre pixel is the cube and the corner is the background (checked in the program at frame 10), 60 frames presented |
| Frame rate | about 31 fps steady (frames 60 to 450) |
| Render time per frame (320x240, one cube) | 18 to 20 ms average over 30 frames, worst single frame 21 to 33 ms; the first 30 frames averaged 28 ms (worst 166 ms) while memory and caches warmed up |
| Present (copy to the window buffer and commit) | under 1 ms (the clock has 1 ms resolution) |
| Screen capture | the window "NXGPU demo (software backend)" shows the cube on the desktop |

Two things the run found:

- The first QEMU run failed, because of a bug in my demo: it gave the
  vertex uniform and the fragment texture the same binding number, and the
  pipeline was refused with "a binding number has different kinds in the two
  stages". That run also showed the backend working on NeolyxOS up to pipeline
  creation (device, shader validation, buffers, textures, samplers). Binding
  numbers are one namespace across the stages; the demo now uses 0, 1 and 2.
- The same scene rendered on the host (three poses) was checked by eye for
  orientation, culling and lighting before the second run.

The program is added to `config/image-apps.list` and to the list in
`scripts/regression.sh`. It is not in the CI boot smoke test (which runs
`fdtest` and `wintest`), because GitHub runners may have no KVM and this
renderer is CPU-heavy.

Limits of this result: 31 fps at 320x240 with one object says little about
a desktop or a game; one machine and one run were used; frame time is the
program's own clock, not a hardware measurement; the window is a copy path
(render, readback, memcpy), not a swapchain on a window surface, and it does
not use `fb.flip_rects` itself (the window server does).

## What is not done

- **No hardware backend.** Only software. virtio-gpu is G3.
- **No shader compiler.** NXIR is the target; the source language (NXSL) and
  its compiler are separate work. Until then modules are written by hand or
  with `nxir_build.h`.
- **No kernel interface.** Nothing here needs one. G3 onward does and needs
  the owner's sign-off.
- **The desktop does not use NXGPU.** NXGFX still draws through NXCanvas. The
  second half of G2 (moving the NXGFX 2D calls onto NXGPU) is **not done**: it
  waits for the anti-aliasing decision (question 1), because the software
  backend would draw visibly rougher edges than NXCanvas today.
- **No window surface.** `swapchain_create` still accepts offscreen only; the
  demo copies pixels into the window buffer itself.
- **No binding model beyond numbered slots.** There are no bind groups or
  descriptor sets yet; per-draw binding is simple and enough so far. If real
  apps show the cost, a bind-group object can be added without breaking 1.0.

## Questions for the owner

1. Anti-aliasing: add multisampling to the API, or leave 2D to NXCanvas and
   give NXGPU analytic coverage only for its own 2D path? This decides G2's
   shape.
2. Keep "destroy is always safe" (the library holds references), accepting a
   small bookkeeping cost per submit? It is implemented that way.
3. Is the 2^22 per-invocation instruction cap acceptable as the 1.0 limit?
   It is a validator constant and can be raised without changing the format.
4. After the anti-aliasing decision: move the NXGFX 2D calls onto NXGPU and add
   a window surface kind to the swapchain (the rest of G2), or go on to G3
   (virtio-gpu, needs your kernel sign-off)?
