# NXGPU API 1.0 and NXIR 1.0 (phase G0)

Status: **G0 delivered, 2026-11-29. Phase G0 approved by the project owner
the same day.** No kernel change. Parent plan:
[nxgpu-architecture.md](nxgpu-architecture.md).

What exists after G0:

| Piece | Where | State |
| --- | --- | --- |
| API header, all declarations | `sdk/nxgpu/nxgpu.h` | Real: compiles as C11 and C++11 (`make -C sdk/nxgpu`). No implementation yet |
| NXIR format and validator | `sdk/nxgpu/nxir.h`, `nxir_validate.c` | Real, freestanding (no libc, no heap) |
| Validator test | `tests/host/nxir_validate_test.c` | 199 checks, in `scripts/run_host_tests.sh` |
| A backend that draws | none | G1 (software backend) |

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

## What is not done

- **No implementation of the API.** Every `nxgpu_*` function in the header is
  a declaration. G1 adds the software backend.
- **No shader compiler.** NXIR is the target; the source language (NXSL) and
  its compiler are separate work. Until then modules are written by hand or
  by a builder, as in the test.
- **No kernel interface.** Nothing here needs one. G3 onward does and needs
  the owner's sign-off.
- **No binding model beyond numbered slots.** There are no bind groups or
  descriptor sets yet; per-draw binding is simple and enough for G1. If real
  apps show the cost, a bind-group object can be added without breaking 1.0.

## Questions for the owner

1. Start G1 (software backend) next?
2. Keep "destroy is always safe" (the library holds references), accepting a
   small bookkeeping cost per submit?
3. Is the 2^22 per-invocation instruction cap acceptable as the 1.0 limit?
   It is a validator constant and can be raised without changing the format.
