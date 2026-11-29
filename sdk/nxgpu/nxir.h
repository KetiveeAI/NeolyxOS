/*
 * NXIR - the NeolyxOS shader intermediate representation, version 1.0
 *
 * Spec: docs/desktop/proposals/nxgpu-api-and-nxir.md. A shader module is a
 * small, flat, little-endian byte string. Every backend (software, virtio-gpu,
 * native drivers) consumes only modules that nxir_validate() accepted, so
 * a hostile shader from an app cannot run forever, read outside its inputs or
 * leave an output undefined.
 *
 * Design rules that make a module safe to accept:
 *   - Structured control flow only (IF/ELSE/ENDIF, LOOP/BREAK_IF/ENDLOOP).
 *     There is no jump, so there is no unstructured loop.
 *   - Every LOOP carries a constant iteration bound, and the validator
 *     computes an upper bound on the instructions one invocation can run.
 *     A module whose bound is above NXIR_MAX_COST is rejected.
 *   - Every register has one declared type. Every read must follow a write on
 *     all paths (definite assignment); every output must be written on all
 *     paths.
 *   - Inputs, outputs, uniform ranges and bindings are declared in tables and
 *     every access is checked against them.
 *   - Fields an instruction does not use must be zero, so a module has one
 *     canonical encoding.
 *   - Arithmetic is defined for every input (no undefined behaviour); see
 *     the spec for integer wrap, division by zero and float conversion.
 *
 * The validator is freestanding: it uses no libc, no heap and a bounded stack.
 *
 * API 1.x changes only by addition. A module with a newer minor version than
 * the library is rejected.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXIR_H
#define NEOLYX_NXIR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NXIR_VERSION_MAJOR 1
#define NXIR_VERSION_MINOR 0

/* "NXIR" read as a little-endian u32 */
#define NXIR_MAGIC 0x5249584Eu

/* ---- Limits (the validator rejects anything above these) ---- */
#define NXIR_MAX_REGS        256u
#define NXIR_MAX_IO          32u
#define NXIR_MAX_BINDINGS    16u
#define NXIR_MAX_INSTS       4096u
#define NXIR_MAX_NEST        16u
#define NXIR_MAX_LOOP        65536u        /* largest LOOP iteration bound */
#define NXIR_MAX_COST        (1ull << 22)  /* most instructions per invocation */
#define NXIR_MAX_USER_SLOT   16u           /* user input/output slots 0..15 */
#define NXIR_MAX_COLOR_SLOT  4u            /* color outputs 0..3 */
#define NXIR_MAX_BIND_NUMBER 32u           /* binding numbers 0..31 */
#define NXIR_MAX_UNIFORM     65536u        /* bytes in one uniform block */

/* ---- Binary layout ----
 *
 *   header        32 bytes
 *   register table  n_regs bytes (one type code each), padded with zero to 4
 *   io table        n_io  * 4 bytes
 *   binding table   n_bind * 8 bytes
 *   instructions    n_inst * 16 bytes
 *
 * Header (offsets in bytes, all little-endian):
 *    0 u32 magic        NXIR_MAGIC
 *    4 u16 major        1
 *    6 u16 minor        0
 *    8 u16 stage        NXIR_STAGE_*
 *   10 u16 flags        must be 0
 *   12 u16 n_regs       0..256
 *   14 u16 n_io         0..32
 *   16 u16 n_bind       0..16
 *   18 u16 reserved     must be 0
 *   20 u32 n_inst       1..4096
 *   24 u32 total_size   must equal the byte length of the module
 *   28 u32 reserved     must be 0
 *
 * IO entry (4 bytes): u8 dir (NXIR_IO_IN/OUT), u8 semantic (NXIR_SEM_*),
 *   u8 slot, u8 type code.
 * Binding entry (8 bytes): u8 kind (NXIR_BIND_*), u8 reserved (0),
 *   u16 binding number, u32 size (bytes of a uniform block; 0 for others).
 * Instruction (16 bytes): u16 op, u16 dst, u16 a, u16 b, u16 c, u16 aux,
 *   u32 imm.
 */
#define NXIR_HEADER_SIZE 32u
#define NXIR_IO_SIZE     4u
#define NXIR_BIND_SIZE   8u
#define NXIR_INST_SIZE   16u

typedef enum {
    NXIR_STAGE_VERTEX   = 1,
    NXIR_STAGE_FRAGMENT = 2
    /* 3 is reserved for compute (phase G8) */
} nxir_stage_t;

/* ---- Types ----
 * A type code is base | ((lanes - 1) << 4): a scalar or a vector of 2 to 4
 * lanes of one base type. There are no structs, arrays or pointers in 1.0;
 * memory is reached only through declared uniform blocks and textures.
 */
#define NXIR_BOOL 1u
#define NXIR_I32  2u
#define NXIR_U32  3u
#define NXIR_F32  4u
#define NXIR_TYPE(base, lanes) ((uint8_t)((base) | (((lanes) - 1u) << 4)))
#define NXIR_TYPE_BASE(t)  ((uint32_t)(t) & 15u)
#define NXIR_TYPE_LANES(t) ((((uint32_t)(t) >> 4) & 15u) + 1u)

#define NXIR_VEC4F NXIR_TYPE(NXIR_F32, 4)

typedef enum { NXIR_IO_IN = 0, NXIR_IO_OUT = 1 } nxir_io_dir_t;

typedef enum {
    NXIR_SEM_USER     = 0,  /* a numbered attribute / varying */
    NXIR_SEM_POSITION = 1,  /* vertex output: clip-space position, vec4 f32, slot 0 */
    NXIR_SEM_COLOR    = 2   /* fragment output: color target, vec4 f32, slot 0..3 */
} nxir_semantic_t;

typedef enum {
    NXIR_BIND_UNIFORM   = 1,
    NXIR_BIND_TEXTURE2D = 2,
    NXIR_BIND_SAMPLER   = 3
} nxir_bind_kind_t;

/* ---- Opcodes ----
 * Operand use and typing are listed in the spec. "dst" etc. are register
 * numbers. Unused fields must be zero.
 */
typedef enum {
    NXIR_OP_CONST     = 1,   /* dst = imm (scalar)                              */
    NXIR_OP_MOV       = 2,   /* dst = a                                         */
    NXIR_OP_ADD       = 3,   /* dst = a + b          (i32 u32 f32, per lane)    */
    NXIR_OP_SUB       = 4,
    NXIR_OP_MUL       = 5,
    NXIR_OP_DIV       = 6,   /* integer divide by 0 gives 0                     */
    NXIR_OP_MIN       = 7,
    NXIR_OP_MAX       = 8,
    NXIR_OP_NEG       = 9,   /* i32 f32                                         */
    NXIR_OP_ABS       = 10,  /* i32 f32                                         */
    NXIR_OP_FMA       = 11,  /* dst = a * b + c      (f32)                      */
    NXIR_OP_SQRT      = 12,  /* f32                                             */
    NXIR_OP_FLOOR     = 13,  /* f32                                             */
    NXIR_OP_DOT       = 14,  /* dst(f32 scalar) = dot(a, b), 2..4 lanes         */
    NXIR_OP_EQ        = 15,  /* dst(bool lanes) = a == b                        */
    NXIR_OP_NE        = 16,
    NXIR_OP_LT        = 17,
    NXIR_OP_LE        = 18,
    NXIR_OP_AND       = 19,  /* bool lanes                                      */
    NXIR_OP_OR        = 20,
    NXIR_OP_NOT       = 21,
    NXIR_OP_SELECT    = 22,  /* dst = a ? b : c  (a bool, same lanes as dst)    */
    NXIR_OP_CAST      = 23,  /* convert between i32, u32, f32 (same lanes)      */
    NXIR_OP_EXTRACT   = 24,  /* dst = a[aux]                                    */
    NXIR_OP_COMPOSE   = 25,  /* dst = vector(a, b, [c, [aux]])                  */
    NXIR_OP_LOAD_IN   = 26,  /* dst = input io[aux]                             */
    NXIR_OP_STORE_OUT = 27,  /* output io[aux] = a                              */
    NXIR_OP_LOAD_UNI  = 28,  /* dst = uniform bind[aux] at byte offset imm      */
    NXIR_OP_SAMPLE    = 29,  /* dst(vec4 f32) = sample(texture bind[aux],
                                sampler bind[imm], coords a(vec2 f32)); fragment only */
    NXIR_OP_IF        = 30,  /* a: bool scalar                                  */
    NXIR_OP_ELSE      = 31,
    NXIR_OP_ENDIF     = 32,
    NXIR_OP_LOOP      = 33,  /* imm: iteration bound, 1..NXIR_MAX_LOOP          */
    NXIR_OP_BREAK_IF  = 34,  /* a: bool scalar; only inside a LOOP              */
    NXIR_OP_ENDLOOP   = 35,
    NXIR_OP_RET       = 36   /* must be the last instruction, at nesting 0      */
} nxir_op_t;

/* ---- Validation result ---- */
typedef enum {
    NXIR_OK = 0,
    NXIR_E_TRUNCATED,       /* fewer bytes than the header or its tables need   */
    NXIR_E_MAGIC,
    NXIR_E_VERSION,
    NXIR_E_STAGE,
    NXIR_E_FLAGS,           /* reserved header field is not zero                */
    NXIR_E_SIZE,            /* total_size or section sizes do not match         */
    NXIR_E_LIMIT,           /* a count is above its limit                       */
    NXIR_E_EMPTY,           /* no instructions                                  */
    NXIR_E_REG_TYPE,        /* bad type code in the register table              */
    NXIR_E_PADDING,         /* register table padding is not zero               */
    NXIR_E_IO,              /* bad or duplicate io entry                        */
    NXIR_E_BIND,            /* bad or duplicate binding entry                   */
    NXIR_E_OPCODE,
    NXIR_E_OPERAND,         /* register out of range, or an unused field is not zero */
    NXIR_E_TYPE,            /* operand types do not fit the opcode              */
    NXIR_E_UNDEF,           /* register read before it is written on all paths  */
    NXIR_E_CONTROL,         /* IF/ELSE/LOOP structure is broken                 */
    NXIR_E_NEST,            /* nesting deeper than NXIR_MAX_NEST                */
    NXIR_E_LOOP_BOUND,      /* LOOP bound is 0 or above NXIR_MAX_LOOP           */
    NXIR_E_COST,            /* worst-case instruction count above NXIR_MAX_COST */
    NXIR_E_STAGE_OP,        /* opcode not allowed in this stage                 */
    NXIR_E_IO_REF,          /* LOAD_IN/STORE_OUT names a wrong io entry         */
    NXIR_E_BIND_REF,        /* wrong binding kind or index                      */
    NXIR_E_OFFSET,          /* uniform read outside its block, or unaligned     */
    NXIR_E_IMM,             /* immediate not allowed (bool, NaN or infinity)    */
    NXIR_E_OUTPUT_UNWRITTEN,/* an output is not written on every path           */
    NXIR_E__COUNT
} nxir_error_t;

#define NXIR_NO_INST 0xFFFFFFFFu

/*
 * Filled by nxir_validate whether or not the module is accepted (fields that
 * were not reached stay zero). On success the offsets let a backend read the
 * tables directly.
 */
typedef struct {
    int       error;        /* nxir_error_t */
    uint32_t  inst;         /* index of the offending instruction, or NXIR_NO_INST */
    uint16_t  stage;
    uint16_t  n_regs, n_io, n_bind;
    uint32_t  n_inst;
    uint32_t  reg_off, io_off, bind_off, inst_off;
    uint64_t  cost;         /* worst-case instructions per invocation (valid modules) */
} nxir_info_t;

/* Returns NXIR_OK (0) or an nxir_error_t. info may be NULL. data may be
 * unaligned; it is only read. Never allocates, never writes outside info. */
int nxir_validate(const uint8_t *data, size_t size, nxir_info_t *info);

/* Short static English text for an error code. Never NULL. */
const char *nxir_strerror(int error);

/* Little-endian readers for backends (no alignment needed). */
static inline uint16_t nxir_rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t nxir_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

#ifdef __cplusplus
}
#endif

#endif /* NEOLYX_NXIR_H */
