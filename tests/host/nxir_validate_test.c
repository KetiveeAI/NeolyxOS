/*
 * Host unit test for the NXIR validator (sdk/nxgpu/nxir_validate.c).
 *
 * Covers: two valid reference modules (cost bound checked by hand), every
 * error code with a targeted module, every truncation of a valid module,
 * and a deterministic fuzz run. The fuzz run checks that no mutant crashes
 * the validator (each mutant is a separate heap block so AddressSanitizer
 * sees an out-of-bounds read) and, for every mutant that the validator
 * ACCEPTS, runs it on an independent reference interpreter to test the
 * safety claims by execution:
 *   - it stops within the validator's worst-case instruction count,
 *   - it never reads a register that was not written,
 *   - it writes every output before RET,
 *   - every uniform read is inside its block.
 *
 * Build and run on the development machine (add -fsanitize=address,undefined
 * for the strongest check):
 *   gcc -std=c11 -O1 -Wall -Wextra -Isdk/nxgpu -o /tmp/nxir_validate_test \
 *       tests/host/nxir_validate_test.c sdk/nxgpu/nxir_validate.c -lm
 *   /tmp/nxir_validate_test
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nxgpu.h"   /* also proves the API header compiles next to nxir.h */

static int g_fail, g_checks;

static void check(int ok, const char *what) {
    g_checks++;
    if (!ok) {
        printf("FAIL %s\n", what);
        g_fail = 1;
    }
}

/* ======================================================================
 * Module builder
 * ====================================================================== */

typedef struct { uint16_t op, dst, a, b, c, aux; uint32_t imm; } inst_t;
typedef struct { uint8_t kind; uint16_t num; uint32_t size; } bind_t;

typedef struct {
    uint16_t stage;
    uint8_t  regs[300];  uint32_t n_regs;
    uint8_t  io[40][4];  uint32_t n_io;
    bind_t   bind[20];   uint32_t n_bind;
    inst_t   insts[4200]; uint32_t n_inst;
} mod_t;

static void w16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { w16(p, v); w16(p + 2, v >> 16); }

static void m_reg(mod_t *m, uint8_t t) { m->regs[m->n_regs++] = t; }
static void m_io(mod_t *m, uint8_t dir, uint8_t sem, uint8_t slot, uint8_t t) {
    m->io[m->n_io][0] = dir; m->io[m->n_io][1] = sem; m->io[m->n_io][2] = slot; m->io[m->n_io][3] = t;
    m->n_io++;
}
static void m_bind(mod_t *m, uint8_t kind, uint16_t num, uint32_t size) {
    m->bind[m->n_bind].kind = kind; m->bind[m->n_bind].num = num; m->bind[m->n_bind].size = size;
    m->n_bind++;
}
static void m_i(mod_t *m, uint16_t op, uint16_t dst, uint16_t a, uint16_t b, uint16_t c,
                uint16_t aux, uint32_t imm) {
    inst_t *i = &m->insts[m->n_inst++];
    i->op = op; i->dst = dst; i->a = a; i->b = b; i->c = c; i->aux = aux; i->imm = imm;
}

#define F1_0 0x3F800000u   /* 1.0f */
#define V4F NXIR_TYPE(NXIR_F32, 4)
#define V2F NXIR_TYPE(NXIR_F32, 2)
#define S_F NXIR_TYPE(NXIR_F32, 1)
#define S_I NXIR_TYPE(NXIR_I32, 1)
#define S_U NXIR_TYPE(NXIR_U32, 1)
#define S_B NXIR_TYPE(NXIR_BOOL, 1)
#define V4I NXIR_TYPE(NXIR_I32, 4)

/* Serialize. Returns the length, or 0 when cap is too small. */
static size_t m_build(const mod_t *m, uint8_t *out, size_t cap) {
    size_t reg_bytes = (m->n_regs + 3u) & ~3u;
    size_t total = NXIR_HEADER_SIZE + reg_bytes + m->n_io * 4u + m->n_bind * 8u + m->n_inst * 16u;
    if (total > cap) return 0;
    memset(out, 0, total);
    w32(out, NXIR_MAGIC);
    w16(out + 4, NXIR_VERSION_MAJOR);
    w16(out + 6, NXIR_VERSION_MINOR);
    w16(out + 8, m->stage);
    w16(out + 12, m->n_regs);
    w16(out + 14, m->n_io);
    w16(out + 16, m->n_bind);
    w32(out + 20, m->n_inst);
    w32(out + 24, (uint32_t)total);
    size_t o = NXIR_HEADER_SIZE;
    memcpy(out + o, m->regs, m->n_regs);
    o += reg_bytes;
    for (uint32_t i = 0; i < m->n_io; i++, o += 4) memcpy(out + o, m->io[i], 4);
    for (uint32_t i = 0; i < m->n_bind; i++, o += 8) {
        out[o] = m->bind[i].kind;
        w16(out + o + 2, m->bind[i].num);
        w32(out + o + 4, m->bind[i].size);
    }
    for (uint32_t i = 0; i < m->n_inst; i++, o += 16) {
        w16(out + o, m->insts[i].op);   w16(out + o + 2, m->insts[i].dst);
        w16(out + o + 4, m->insts[i].a); w16(out + o + 6, m->insts[i].b);
        w16(out + o + 8, m->insts[i].c); w16(out + o + 10, m->insts[i].aux);
        w32(out + o + 12, m->insts[i].imm);
    }
    return total;
}

static uint8_t g_buf[1u << 17];

/* Validate a built module; returns the error code. */
static int validate_mod(const mod_t *m, nxir_info_t *info) {
    size_t n = m_build(m, g_buf, sizeof g_buf);
    if (!n) { printf("test bug: module too large\n"); g_fail = 1; return -1; }
    return nxir_validate(g_buf, n, info);
}

static void expect(const mod_t *m, int err, const char *what) {
    nxir_info_t info;
    int got = validate_mod(m, &info);
    if (got != err) {
        printf("FAIL %s: expected \"%s\", got \"%s\"\n", what, nxir_strerror(err), nxir_strerror(got));
        g_fail = 1;
    }
    g_checks++;
}

/* Register layout of the small custom modules:
 *   r0 vec4f   r1 vec4f   r2 f32   r3 i32   r4 bool   r5 vec2f   r6 u32   r7 f32 (undefined)
 *   r8 vec4i
 * io 0: in user0 vec4f   io 1: out position (vertex) or color0 (fragment) vec4f
 * bind 0: uniform 16 bytes (number 0)   bind 1: texture (1)   bind 2: sampler (2)
 * start() writes r0, r2, r3, r4, r5, r6; finish() stores r0 and returns. */
static void start(mod_t *m, uint16_t stage) {
    memset(m, 0, sizeof *m);
    m->stage = stage;
    m_reg(m, V4F); m_reg(m, V4F); m_reg(m, S_F); m_reg(m, S_I); m_reg(m, S_B);
    m_reg(m, V2F); m_reg(m, S_U); m_reg(m, S_F); m_reg(m, V4I);
    m_io(m, NXIR_IO_IN, NXIR_SEM_USER, 0, V4F);
    m_io(m, NXIR_IO_OUT, stage == NXIR_STAGE_VERTEX ? NXIR_SEM_POSITION : NXIR_SEM_COLOR, 0, V4F);
    m_bind(m, NXIR_BIND_UNIFORM, 0, 16);
    m_bind(m, NXIR_BIND_TEXTURE2D, 1, 0);
    m_bind(m, NXIR_BIND_SAMPLER, 2, 0);
    m_i(m, NXIR_OP_LOAD_IN, 0, 0, 0, 0, 0, 0);
    m_i(m, NXIR_OP_CONST, 2, 0, 0, 0, 0, F1_0);
    m_i(m, NXIR_OP_CONST, 3, 0, 0, 0, 0, 7);
    m_i(m, NXIR_OP_CONST, 4, 0, 0, 0, 0, 1);
    m_i(m, NXIR_OP_COMPOSE, 5, 2, 2, 0, 0, 0);
    m_i(m, NXIR_OP_CONST, 6, 0, 0, 0, 0, 3);
}
static void finish(mod_t *m) {
    m_i(m, NXIR_OP_STORE_OUT, 0, 0, 0, 0, 1, 0);
    m_i(m, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
}

/* The reference modules ------------------------------------------------ */

static void make_vertex(mod_t *m) {
    memset(m, 0, sizeof *m);
    m->stage = NXIR_STAGE_VERTEX;
    m_reg(m, V4F); m_reg(m, V4F); m_reg(m, V4F);
    m_io(m, NXIR_IO_IN, NXIR_SEM_USER, 0, V4F);
    m_io(m, NXIR_IO_OUT, NXIR_SEM_POSITION, 0, V4F);
    m_io(m, NXIR_IO_OUT, NXIR_SEM_USER, 0, V4F);
    m_bind(m, NXIR_BIND_UNIFORM, 0, 16);
    m_i(m, NXIR_OP_LOAD_IN, 1, 0, 0, 0, 0, 0);
    m_i(m, NXIR_OP_LOAD_UNI, 2, 0, 0, 0, 0, 0);
    m_i(m, NXIR_OP_ADD, 0, 1, 2, 0, 0, 0);
    m_i(m, NXIR_OP_STORE_OUT, 0, 0, 0, 0, 1, 0);
    m_i(m, NXIR_OP_STORE_OUT, 0, 1, 0, 0, 2, 0);
    m_i(m, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
}

static void make_fragment(mod_t *m) {
    memset(m, 0, sizeof *m);
    m->stage = NXIR_STAGE_FRAGMENT;
    m_reg(m, V4F); m_reg(m, V2F); m_reg(m, V4F); m_reg(m, S_F);
    m_reg(m, S_F); m_reg(m, S_B); m_reg(m, S_F); m_reg(m, V4F);
    m_io(m, NXIR_IO_IN, NXIR_SEM_USER, 0, V4F);
    m_io(m, NXIR_IO_OUT, NXIR_SEM_COLOR, 0, V4F);
    m_io(m, NXIR_IO_IN, NXIR_SEM_USER, 1, V2F);
    m_bind(m, NXIR_BIND_TEXTURE2D, 0, 0);
    m_bind(m, NXIR_BIND_SAMPLER, 1, 0);
    m_bind(m, NXIR_BIND_UNIFORM, 2, 8);
    m_i(m, NXIR_OP_LOAD_IN, 0, 0, 0, 0, 0, 0);
    m_i(m, NXIR_OP_LOAD_IN, 1, 0, 0, 0, 2, 0);
    m_i(m, NXIR_OP_SAMPLE, 2, 1, 0, 0, 0, 1);
    m_i(m, NXIR_OP_CONST, 3, 0, 0, 0, 0, 0);
    m_i(m, NXIR_OP_CONST, 4, 0, 0, 0, 0, F1_0);
    m_i(m, NXIR_OP_LOAD_UNI, 6, 0, 0, 0, 2, 0);
    m_i(m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 8);
    m_i(m, NXIR_OP_ADD, 3, 3, 4, 0, 0, 0);
    m_i(m, NXIR_OP_LT, 5, 6, 3, 0, 0, 0);
    m_i(m, NXIR_OP_BREAK_IF, 0, 5, 0, 0, 0, 0);
    m_i(m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0);
    m_i(m, NXIR_OP_LT, 5, 3, 6, 0, 0, 0);
    m_i(m, NXIR_OP_IF, 0, 5, 0, 0, 0, 0);
    m_i(m, NXIR_OP_MUL, 7, 0, 2, 0, 0, 0);
    m_i(m, NXIR_OP_ELSE, 0, 0, 0, 0, 0, 0);
    m_i(m, NXIR_OP_MOV, 7, 2, 0, 0, 0, 0);
    m_i(m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0);
    m_i(m, NXIR_OP_STORE_OUT, 0, 7, 0, 0, 1, 0);
    m_i(m, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
}

/* ======================================================================
 * Reference interpreter (independent of the validator's logic)
 * ====================================================================== */

typedef struct { uint32_t v[4]; int def; } rv_t;

static float as_f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t as_u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void) {
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 16);
}

/* Mostly small values so that comparisons and loops go both ways. */
static uint32_t rnd_scalar(uint32_t base) {
    uint32_t r = rnd();
    if (base == NXIR_F32) return as_u((float)((int)(r % 21u) - 10) * 0.5f);
    if (base == NXIR_BOOL) return r & 1u;
    return (r & 0x100u) ? rnd() : r % 11u;
}

static uint32_t f2i_sat(float f) {
    if (f != f) return 0u;
    if (f >= 2147483648.0f) return 0x7FFFFFFFu;
    if (f <= -2147483648.0f) return 0x80000000u;
    return (uint32_t)(int32_t)f;
}
static uint32_t f2u_sat(float f) {
    if (f != f || f <= 0.0f) return 0u;
    if (f >= 4294967296.0f) return 0xFFFFFFFFu;
    return (uint32_t)f;
}

static uint32_t bin_op(uint32_t op, uint32_t base, uint32_t x, uint32_t y) {
    if (base == NXIR_F32) {
        float a = as_f(x), b = as_f(y);
        switch (op) {
        case NXIR_OP_ADD: return as_u(a + b);
        case NXIR_OP_SUB: return as_u(a - b);
        case NXIR_OP_MUL: return as_u(a * b);
        case NXIR_OP_DIV: return as_u(a / b);
        case NXIR_OP_MIN: return as_u(a < b ? a : b);
        default:          return as_u(a > b ? a : b);
        }
    }
    int sgn = base == NXIR_I32;
    switch (op) {
    case NXIR_OP_ADD: return x + y;
    case NXIR_OP_SUB: return x - y;
    case NXIR_OP_MUL: return x * y;
    case NXIR_OP_DIV:
        if (y == 0u) return 0u;
        if (sgn) {
            if ((int32_t)x == INT32_MIN && (int32_t)y == -1) return x;
            return (uint32_t)((int32_t)x / (int32_t)y);
        }
        return x / y;
    case NXIR_OP_MIN: return sgn ? ((int32_t)x < (int32_t)y ? x : y) : (x < y ? x : y);
    default:          return sgn ? ((int32_t)x > (int32_t)y ? x : y) : (x > y ? x : y);
    }
}

static uint32_t cmp_op(uint32_t op, uint32_t base, uint32_t x, uint32_t y) {
    if (base == NXIR_F32) {
        float a = as_f(x), b = as_f(y);
        switch (op) {
        case NXIR_OP_EQ: return a == b;
        case NXIR_OP_NE: return a != b;
        case NXIR_OP_LT: return a < b;
        default:         return a <= b;
        }
    }
    if (base == NXIR_I32) {
        int32_t a = (int32_t)x, b = (int32_t)y;
        switch (op) {
        case NXIR_OP_EQ: return a == b;
        case NXIR_OP_NE: return a != b;
        case NXIR_OP_LT: return a < b;
        default:         return a <= b;
        }
    }
    switch (op) {
    case NXIR_OP_EQ: return x == y;
    case NXIR_OP_NE: return x != y;
    case NXIR_OP_LT: return x < y;
    default:         return x <= y;
    }
}

/* Runs a validated module once on random inputs. Returns NULL when it behaved
 * as the validator promised, else a short description of the violation. */
static const char *run_ref(const uint8_t *d, const nxir_info_t *inf) {
    rv_t R[NXIR_MAX_REGS];
    const uint8_t *regty = d + inf->reg_off, *io = d + inf->io_off;
    const uint8_t *bind = d + inf->bind_off, *ins = d + inf->inst_off;
    uint32_t n = inf->n_inst, out_mask = 0, written = 0;
    int32_t else_of[NXIR_MAX_INSTS], end_of[NXIR_MAX_INSTS];
    int32_t st[NXIR_MAX_NEST + 2];
    int sp = 0;
    memset(R, 0, sizeof R);

    for (uint32_t i = 0; i < inf->n_io; i++)
        if (io[i * 4] == NXIR_IO_OUT) out_mask |= 1u << i;

    /* Match structured control flow (the validator promised it is well formed). */
    for (uint32_t i = 0; i < n; i++) { else_of[i] = -1; end_of[i] = -1; }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t op = nxir_rd16(ins + i * 16);
        if (op == NXIR_OP_IF || op == NXIR_OP_LOOP) {
            if (sp >= (int)NXIR_MAX_NEST) return "nesting too deep for the interpreter";
            st[sp++] = (int32_t)i;
        } else if (op == NXIR_OP_ELSE) {
            if (sp == 0) return "ELSE without IF";
            else_of[st[sp - 1]] = (int32_t)i;
        } else if (op == NXIR_OP_ENDIF || op == NXIR_OP_ENDLOOP) {
            if (sp == 0) return "end without start";
            int32_t s = st[--sp];
            end_of[s] = (int32_t)i;
            if (else_of[s] >= 0) end_of[else_of[s]] = (int32_t)i;
        }
    }
    if (sp != 0) return "unterminated structure";

    int32_t ls[NXIR_MAX_NEST + 2]; uint32_t lc[NXIR_MAX_NEST + 2], lb[NXIR_MAX_NEST + 2];
    int lsp = 0;
    uint32_t pc = 0;
    uint64_t steps = 0;

#define RD(var, x) rv_t *var = &R[x]; if (!var->def) return "read of an undefined register"
    for (;;) {
        if (pc >= n) return "ran past the last instruction";
        if (++steps > inf->cost) return "exceeded the validator's cost bound";
        const uint8_t *ip = ins + pc * 16;
        uint32_t op = nxir_rd16(ip), dst = nxir_rd16(ip + 2), a = nxir_rd16(ip + 4);
        uint32_t b = nxir_rd16(ip + 6), c = nxir_rd16(ip + 8), aux = nxir_rd16(ip + 10);
        uint32_t imm = nxir_rd32(ip + 12);
        uint32_t td = dst < inf->n_regs ? regty[dst] : 0u;
        uint32_t base = NXIR_TYPE_BASE(td), lanes = NXIR_TYPE_LANES(td);
        rv_t o;
        memset(&o, 0, sizeof o);
        o.def = 1;

        switch (op) {
        case NXIR_OP_CONST: o.v[0] = imm; break;
        case NXIR_OP_MOV: { RD(x, a); o = *x; break; }
        case NXIR_OP_ADD: case NXIR_OP_SUB: case NXIR_OP_MUL: case NXIR_OP_DIV:
        case NXIR_OP_MIN: case NXIR_OP_MAX: {
            RD(x, a); RD(y, b);
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = bin_op(op, base, x->v[k], y->v[k]);
            break;
        }
        case NXIR_OP_NEG: {
            RD(x, a);
            for (uint32_t k = 0; k < lanes; k++)
                o.v[k] = base == NXIR_F32 ? as_u(-as_f(x->v[k])) : 0u - x->v[k];
            break;
        }
        case NXIR_OP_ABS: {
            RD(x, a);
            for (uint32_t k = 0; k < lanes; k++)
                o.v[k] = base == NXIR_F32 ? as_u(fabsf(as_f(x->v[k])))
                                          : ((int32_t)x->v[k] < 0 ? 0u - x->v[k] : x->v[k]);
            break;
        }
        case NXIR_OP_SQRT: case NXIR_OP_FLOOR: {
            RD(x, a);
            for (uint32_t k = 0; k < lanes; k++)
                o.v[k] = as_u(op == NXIR_OP_SQRT ? sqrtf(as_f(x->v[k])) : floorf(as_f(x->v[k])));
            break;
        }
        case NXIR_OP_FMA: {
            RD(x, a); RD(y, b); RD(z, c);
            for (uint32_t k = 0; k < lanes; k++)
                o.v[k] = as_u(as_f(x->v[k]) * as_f(y->v[k]) + as_f(z->v[k]));
            break;
        }
        case NXIR_OP_DOT: {
            RD(x, a); RD(y, b);
            float s = 0.0f;
            for (uint32_t k = 0; k < NXIR_TYPE_LANES(regty[a]); k++) s += as_f(x->v[k]) * as_f(y->v[k]);
            o.v[0] = as_u(s);
            break;
        }
        case NXIR_OP_EQ: case NXIR_OP_NE: case NXIR_OP_LT: case NXIR_OP_LE: {
            RD(x, a); RD(y, b);
            for (uint32_t k = 0; k < lanes; k++)
                o.v[k] = cmp_op(op, NXIR_TYPE_BASE(regty[a]), x->v[k], y->v[k]);
            break;
        }
        case NXIR_OP_AND: case NXIR_OP_OR: {
            RD(x, a); RD(y, b);
            for (uint32_t k = 0; k < lanes; k++)
                o.v[k] = op == NXIR_OP_AND ? (x->v[k] & y->v[k]) : (x->v[k] | y->v[k]);
            break;
        }
        case NXIR_OP_NOT: {
            RD(x, a);
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = !x->v[k];
            break;
        }
        case NXIR_OP_SELECT: {
            RD(x, a); RD(y, b); RD(z, c);
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = x->v[k] ? y->v[k] : z->v[k];
            break;
        }
        case NXIR_OP_CAST: {
            RD(x, a);
            uint32_t sb = NXIR_TYPE_BASE(regty[a]);
            for (uint32_t k = 0; k < lanes; k++) {
                uint32_t v = x->v[k];
                if (sb == NXIR_F32) o.v[k] = base == NXIR_I32 ? f2i_sat(as_f(v)) : f2u_sat(as_f(v));
                else if (base == NXIR_F32) o.v[k] = as_u(sb == NXIR_I32 ? (float)(int32_t)v : (float)v);
                else o.v[k] = v;
            }
            break;
        }
        case NXIR_OP_EXTRACT: { RD(x, a); o.v[0] = x->v[aux]; break; }
        case NXIR_OP_COMPOSE: {
            uint32_t srcs[4] = { a, b, c, aux };
            for (uint32_t k = 0; k < lanes; k++) { RD(x, srcs[k]); o.v[k] = x->v[0]; }
            break;
        }
        case NXIR_OP_LOAD_IN:
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = rnd_scalar(base);
            break;
        case NXIR_OP_STORE_OUT: { RD(x, a); (void)x; written |= 1u << aux; break; }
        case NXIR_OP_LOAD_UNI: {
            const uint8_t *e = bind + aux * 8;
            if (e[0] != NXIR_BIND_UNIFORM) return "uniform load from a non-uniform binding";
            if ((uint64_t)imm + lanes * 4u > nxir_rd32(e + 4)) return "uniform read outside its block";
            for (uint32_t k = 0; k < lanes; k++) o.v[k] = rnd_scalar(base);
            break;
        }
        case NXIR_OP_SAMPLE: {
            RD(x, a); (void)x;
            for (uint32_t k = 0; k < 4; k++) o.v[k] = rnd_scalar(NXIR_F32);
            break;
        }
        case NXIR_OP_IF: {
            RD(x, a);
            if (!x->v[0]) pc = else_of[pc] >= 0 ? (uint32_t)else_of[pc] + 1u : (uint32_t)end_of[pc];
            else pc++;
            continue;
        }
        case NXIR_OP_ELSE: pc = (uint32_t)end_of[pc]; continue;  /* THEN branch done: to the matching ENDIF */
        case NXIR_OP_ENDIF: pc++; continue;
        case NXIR_OP_LOOP:
            ls[lsp] = (int32_t)pc; lc[lsp] = 0; lb[lsp] = imm; lsp++;
            pc++;
            continue;
        case NXIR_OP_ENDLOOP:
            if (++lc[lsp - 1] < lb[lsp - 1]) { pc = (uint32_t)ls[lsp - 1] + 1u; }
            else { lsp--; pc++; }
            continue;
        case NXIR_OP_BREAK_IF: {
            RD(x, a);
            if (x->v[0]) { pc = (uint32_t)end_of[ls[lsp - 1]] + 1u; lsp--; }
            else pc++;
            continue;
        }
        case NXIR_OP_RET:
            if ((written & out_mask) != out_mask) return "returned with an unwritten output";
            return NULL;
        default:
            return "unknown opcode in a validated module";
        }
        R[dst] = o;
        pc++;
    }
#undef RD
}

/* ======================================================================
 * Targeted tests
 * ====================================================================== */

#define VS NXIR_STAGE_VERTEX
#define FS NXIR_STAGE_FRAGMENT
/* One custom case: start(), the body statements, finish(), expect err. */
#define CASE(stage, err, name, ...) do { mod_t m; start(&m, stage); __VA_ARGS__; finish(&m); expect(&m, err, name); } while (0)

static void test_valid_modules(void) {
    mod_t m;
    nxir_info_t info;
    make_vertex(&m);
    check(validate_mod(&m, &info) == NXIR_OK, "reference vertex module is accepted");
    check(info.stage == NXIR_STAGE_VERTEX && info.n_inst == 6 && info.n_regs == 3 &&
          info.n_io == 3 && info.n_bind == 1, "vertex info fields");
    check(info.cost == 6, "vertex cost is 6");
    check(info.reg_off == 32 && info.io_off == 36 && info.bind_off == 48 && info.inst_off == 56,
          "vertex section offsets");
    check(info.inst == NXIR_NO_INST && info.error == 0, "info error and inst on success");

    make_fragment(&m);
    check(validate_mod(&m, &info) == NXIR_OK, "reference fragment module is accepted");
    /* 6 before the loop + LOOP + 8 x (ADD, LT, BREAK_IF, ENDLOOP) + 8 after the loop */
    check(info.cost == 6 + 1 + 8 * 4 + 8, "fragment cost bound (loop bodies count x8)");
}

static void test_header(void) {
    mod_t m;
    uint8_t b[512], t[512];
    nxir_info_t info;
    make_vertex(&m);
    size_t n = m_build(&m, b, sizeof b);
    check(n == 152, "vertex module is 152 bytes");

    check(nxir_validate(NULL, 0, NULL) == NXIR_E_TRUNCATED, "NULL data");
    check(nxir_validate(b, 0, NULL) == NXIR_E_TRUNCATED, "size 0");
    check(nxir_validate(b, 31, &info) == NXIR_E_TRUNCATED, "size 31 is truncated");

#define PATCH(name, err, stmt) do { memcpy(t, b, n); stmt; \
        check(nxir_validate(t, n, &info) == (err), name); \
        check(info.error == (err), name " (info.error)"); } while (0)
    PATCH("bad magic", NXIR_E_MAGIC, t[0] ^= 1);
    PATCH("major 2", NXIR_E_VERSION, w16(t + 4, 2));
    PATCH("minor 1", NXIR_E_VERSION, w16(t + 6, 1));
    PATCH("stage 0", NXIR_E_STAGE, w16(t + 8, 0));
    PATCH("stage 3 (compute is reserved)", NXIR_E_STAGE, w16(t + 8, 3));
    PATCH("flags", NXIR_E_FLAGS, w16(t + 10, 1));
    PATCH("reserved at 18", NXIR_E_FLAGS, w16(t + 18, 1));
    PATCH("reserved at 28", NXIR_E_FLAGS, w32(t + 28, 1));
    PATCH("n_regs 257", NXIR_E_LIMIT, w16(t + 12, 257));
    PATCH("n_io 33", NXIR_E_LIMIT, w16(t + 14, 33));
    PATCH("n_bind 17", NXIR_E_LIMIT, w16(t + 16, 17));
    PATCH("n_inst 0", NXIR_E_EMPTY, w32(t + 20, 0));
    PATCH("n_inst 4097", NXIR_E_LIMIT, w32(t + 20, 4097));
    PATCH("total_size too big", NXIR_E_SIZE, w32(t + 24, (uint32_t)n + 1));
    PATCH("total_size 0xFFFFFFFF", NXIR_E_SIZE, w32(t + 24, 0xFFFFFFFFu));
    PATCH("one more instruction than the bytes hold", NXIR_E_TRUNCATED, w32(t + 20, 7));
    PATCH("reg padding not zero", NXIR_E_PADDING, t[32 + 3] = 1);
    PATCH("reg type 0", NXIR_E_REG_TYPE, t[32] = 0);
    PATCH("reg type 5", NXIR_E_REG_TYPE, t[32] = 5);
    PATCH("reg type with 5 lanes", NXIR_E_REG_TYPE, t[32] = 0x44);
    PATCH("reg type 0x40", NXIR_E_REG_TYPE, t[32] = 0x40);

    memcpy(t, b, n); t[n] = 0; w32(t + 24, (uint32_t)n + 1);
    check(nxir_validate(t, n + 1, &info) == NXIR_E_SIZE, "trailing byte with a matching total");

    /* Every proper prefix is rejected, none crashes. Each prefix is a heap
     * block of exactly that size so a sanitizer sees any over-read. */
    int all_rejected = 1;
    for (size_t len = 0; len < n; len++) {
        uint8_t *h = (uint8_t *)malloc(len ? len : 1);
        if (!h) { printf("out of memory\n"); g_fail = 1; return; }
        memcpy(h, b, len);
        if (nxir_validate(h, len, NULL) == NXIR_OK) all_rejected = 0;
        free(h);
    }
    check(all_rejected, "every prefix of a valid module is rejected");
}

static void test_tables(void) {
    mod_t m;
    start(&m, VS); m.io[1][1] = NXIR_SEM_USER;           finish(&m); expect(&m, NXIR_E_IO, "vertex without position");
    start(&m, VS); m_io(&m, NXIR_IO_OUT, NXIR_SEM_POSITION, 0, V4F); finish(&m); expect(&m, NXIR_E_IO, "two positions");
    start(&m, VS); m.io[1][2] = 1;                       finish(&m); expect(&m, NXIR_E_IO, "position in slot 1");
    start(&m, VS); m.io[1][3] = V2F;                     finish(&m); expect(&m, NXIR_E_IO, "position that is not vec4 f32");
    start(&m, FS); m.io[1][1] = NXIR_SEM_USER;           finish(&m); expect(&m, NXIR_E_IO, "fragment without a color output");
    start(&m, FS); m_io(&m, NXIR_IO_OUT, NXIR_SEM_POSITION, 0, V4F); finish(&m); expect(&m, NXIR_E_IO, "position output in a fragment shader");
    start(&m, VS); m_io(&m, NXIR_IO_OUT, NXIR_SEM_COLOR, 0, V4F); finish(&m); expect(&m, NXIR_E_IO, "color output in a vertex shader");
    start(&m, FS); m_io(&m, NXIR_IO_OUT, NXIR_SEM_COLOR, 4, V4F); finish(&m); expect(&m, NXIR_E_IO, "color slot 4");
    start(&m, VS); m_io(&m, NXIR_IO_IN, NXIR_SEM_USER, 0, V4F); finish(&m); expect(&m, NXIR_E_IO, "duplicate input");
    start(&m, VS); m.io[0][0] = 2;                       finish(&m); expect(&m, NXIR_E_IO, "io direction 2");
    start(&m, VS); m.io[0][1] = 3;                       finish(&m); expect(&m, NXIR_E_IO, "io semantic 3");
    start(&m, VS); m.io[0][2] = 16;                      finish(&m); expect(&m, NXIR_E_IO, "user slot 16");
    start(&m, VS); m.io[0][3] = S_B;                     finish(&m); expect(&m, NXIR_E_IO, "bool input");
    start(&m, VS); m_io(&m, NXIR_IO_OUT, NXIR_SEM_USER, 0, V4I); finish(&m); expect(&m, NXIR_E_IO, "vertex varying that is not f32");
    start(&m, VS); m_io(&m, NXIR_IO_IN, NXIR_SEM_USER, 1, V4I); finish(&m); expect(&m, NXIR_OK, "vertex integer input is allowed");
    start(&m, FS); m_io(&m, NXIR_IO_IN, NXIR_SEM_USER, 1, V4I); finish(&m); expect(&m, NXIR_E_IO, "fragment integer input");
    start(&m, FS); m_io(&m, NXIR_IO_OUT, NXIR_SEM_USER, 0, V4F); finish(&m); expect(&m, NXIR_E_IO, "fragment user output");

    start(&m, VS); m.bind[0].kind = 0;                   finish(&m); expect(&m, NXIR_E_BIND, "binding kind 0");
    start(&m, VS); m.bind[0].kind = 4;                   finish(&m); expect(&m, NXIR_E_BIND, "binding kind 4");
    start(&m, VS); m.bind[0].num = 32;                   finish(&m); expect(&m, NXIR_E_BIND, "binding number 32");
    start(&m, VS); m.bind[1].num = 0;                    finish(&m); expect(&m, NXIR_E_BIND, "duplicate binding number");
    start(&m, VS); m.bind[0].size = 0;                   finish(&m); expect(&m, NXIR_E_BIND, "uniform of size 0");
    start(&m, VS); m.bind[0].size = 6;                   finish(&m); expect(&m, NXIR_E_BIND, "uniform size not a multiple of 4");
    start(&m, VS); m.bind[0].size = 65540;               finish(&m); expect(&m, NXIR_E_BIND, "uniform above 64 KiB");
    start(&m, VS); m.bind[1].size = 4;                   finish(&m); expect(&m, NXIR_E_BIND, "texture with a size");
}

static void test_instructions(void) {
    CASE(VS, NXIR_OK, "start and finish alone are a valid module", (void)0);
    {
        mod_t m; nxir_info_t info;
        start(&m, VS); finish(&m);
        validate_mod(&m, &info);
        check(info.cost == 8, "a straight line of 8 instructions costs 8");
    }

    /* opcodes and operands */
    CASE(VS, NXIR_E_OPCODE, "opcode 0", m_i(&m, 0, 0, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_OPCODE, "opcode 37", m_i(&m, 37, 0, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_OPCODE, "opcode 0xFFFF", m_i(&m, 0xFFFF, 0, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_OPERAND, "source register out of range", m_i(&m, NXIR_OP_MOV, 2, 300, 0, 0, 0, 0));
    CASE(VS, NXIR_E_OPERAND, "destination register out of range", m_i(&m, NXIR_OP_CONST, 999, 0, 0, 0, 0, 1));
    CASE(VS, NXIR_E_OPERAND, "unused immediate is not zero", m_i(&m, NXIR_OP_MOV, 2, 2, 0, 0, 0, 1));
    CASE(VS, NXIR_E_OPERAND, "unused dst on STORE_OUT is not zero", m_i(&m, NXIR_OP_STORE_OUT, 1, 0, 0, 0, 1, 0));
    CASE(VS, NXIR_E_OPERAND, "unused b on MOV is not zero", m_i(&m, NXIR_OP_MOV, 2, 2, 1, 0, 0, 0));

    /* arithmetic typing */
    CASE(VS, NXIR_OK, "f32 add", m_i(&m, NXIR_OP_ADD, 2, 2, 2, 0, 0, 0));
    CASE(VS, NXIR_OK, "i32 divide", m_i(&m, NXIR_OP_DIV, 3, 3, 3, 0, 0, 0));
    CASE(VS, NXIR_OK, "u32 min", m_i(&m, NXIR_OP_MIN, 6, 6, 6, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "add of f32 and i32", m_i(&m, NXIR_OP_ADD, 2, 2, 3, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "add of bools", m_i(&m, NXIR_OP_ADD, 4, 4, 4, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "negate u32", m_i(&m, NXIR_OP_NEG, 6, 6, 0, 0, 0, 0));
    CASE(VS, NXIR_OK, "abs f32", m_i(&m, NXIR_OP_ABS, 2, 2, 0, 0, 0, 0));
    CASE(VS, NXIR_OK, "fma vec4", m_i(&m, NXIR_OP_FMA, 0, 0, 0, 0, 0, 0)); /* a*b+c with c in field c */
    CASE(VS, NXIR_E_TYPE, "fma with an i32 addend", m_i(&m, NXIR_OP_FMA, 2, 2, 2, 3, 0, 0));
    CASE(VS, NXIR_E_TYPE, "sqrt of i32", m_i(&m, NXIR_OP_SQRT, 3, 3, 0, 0, 0, 0));
    CASE(VS, NXIR_OK, "dot of vec4", m_i(&m, NXIR_OP_DOT, 2, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "dot of scalars", m_i(&m, NXIR_OP_DOT, 2, 2, 2, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "dot into i32", m_i(&m, NXIR_OP_DOT, 3, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_OK, "compare f32", m_i(&m, NXIR_OP_LT, 4, 2, 2, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "compare vec4 into a scalar bool", m_i(&m, NXIR_OP_EQ, 4, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "LT on bools", m_i(&m, NXIR_OP_LT, 4, 4, 4, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "compare f32 with i32", m_i(&m, NXIR_OP_EQ, 4, 2, 3, 0, 0, 0));
    CASE(VS, NXIR_OK, "and, or, not on bools",
         (m_i(&m, NXIR_OP_AND, 4, 4, 4, 0, 0, 0), m_i(&m, NXIR_OP_OR, 4, 4, 4, 0, 0, 0), m_i(&m, NXIR_OP_NOT, 4, 4, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_TYPE, "and on f32", m_i(&m, NXIR_OP_AND, 2, 2, 2, 0, 0, 0));
    CASE(VS, NXIR_OK, "select", m_i(&m, NXIR_OP_SELECT, 2, 4, 2, 2, 0, 0));
    CASE(VS, NXIR_E_TYPE, "select with an i32 condition", m_i(&m, NXIR_OP_SELECT, 2, 3, 2, 2, 0, 0));
    CASE(VS, NXIR_E_TYPE, "select a vector with a scalar condition", m_i(&m, NXIR_OP_SELECT, 0, 4, 0, 0, 0, 0));
    CASE(VS, NXIR_OK, "cast f32 to i32", m_i(&m, NXIR_OP_CAST, 3, 2, 0, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "cast to the same type", m_i(&m, NXIR_OP_CAST, 2, 2, 0, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "cast changing the lane count", m_i(&m, NXIR_OP_CAST, 8, 2, 0, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "cast a bool", m_i(&m, NXIR_OP_CAST, 3, 4, 0, 0, 0, 0));
    CASE(VS, NXIR_OK, "extract lane 3", m_i(&m, NXIR_OP_EXTRACT, 2, 0, 0, 0, 3, 0));
    CASE(VS, NXIR_E_OPERAND, "extract lane 4", m_i(&m, NXIR_OP_EXTRACT, 2, 0, 0, 0, 4, 0));
    CASE(VS, NXIR_E_OPERAND, "extract from a scalar", m_i(&m, NXIR_OP_EXTRACT, 2, 2, 0, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "extract into the wrong type", m_i(&m, NXIR_OP_EXTRACT, 3, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_OK, "compose vec4 from scalars", m_i(&m, NXIR_OP_COMPOSE, 1, 2, 2, 2, 2, 0));
    CASE(VS, NXIR_E_TYPE, "compose from i32", m_i(&m, NXIR_OP_COMPOSE, 5, 3, 3, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "compose into a scalar", m_i(&m, NXIR_OP_COMPOSE, 2, 2, 2, 0, 0, 0));
    CASE(VS, NXIR_E_OPERAND, "compose of 2 lanes with c set", m_i(&m, NXIR_OP_COMPOSE, 5, 2, 2, 1, 0, 0));

    /* constants */
    CASE(VS, NXIR_OK, "const 1 into a bool", m_i(&m, NXIR_OP_CONST, 4, 0, 0, 0, 0, 1));
    CASE(VS, NXIR_E_IMM, "const 2 into a bool", m_i(&m, NXIR_OP_CONST, 4, 0, 0, 0, 0, 2));
    CASE(VS, NXIR_E_IMM, "NaN constant", m_i(&m, NXIR_OP_CONST, 2, 0, 0, 0, 0, 0x7FC00000u));
    CASE(VS, NXIR_E_IMM, "infinity constant", m_i(&m, NXIR_OP_CONST, 2, 0, 0, 0, 0, 0x7F800000u));
    CASE(VS, NXIR_OK, "negative zero and denormal constants",
         (m_i(&m, NXIR_OP_CONST, 2, 0, 0, 0, 0, 0x80000000u), m_i(&m, NXIR_OP_CONST, 2, 0, 0, 0, 0, 1)));
    CASE(VS, NXIR_E_TYPE, "const into a vector", m_i(&m, NXIR_OP_CONST, 0, 0, 0, 0, 0, 1));

    /* definite assignment */
    CASE(VS, NXIR_E_UNDEF, "read of a register that is never written", m_i(&m, NXIR_OP_MOV, 2, 7, 0, 0, 0, 0));
    CASE(VS, NXIR_E_UNDEF, "vector read of an unwritten register", m_i(&m, NXIR_OP_ADD, 0, 0, 1, 0, 0, 0));
    CASE(VS, NXIR_E_UNDEF, "register written in a THEN branch only",
         (m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0), m_i(&m, NXIR_OP_CONST, 7, 0, 0, 0, 0, F1_0),
          m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_MOV, 2, 7, 0, 0, 0, 0)));
    CASE(VS, NXIR_OK, "register written in both branches",
         (m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0), m_i(&m, NXIR_OP_CONST, 7, 0, 0, 0, 0, F1_0),
          m_i(&m, NXIR_OP_ELSE, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_CONST, 7, 0, 0, 0, 0, 0),
          m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_MOV, 2, 7, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_UNDEF, "ELSE branch cannot see the THEN branch's writes",
         (m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0), m_i(&m, NXIR_OP_CONST, 7, 0, 0, 0, 0, F1_0),
          m_i(&m, NXIR_OP_ELSE, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_MOV, 2, 7, 0, 0, 0, 0),
          m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_UNDEF, "register written in a loop is undefined after it",
         (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 2), m_i(&m, NXIR_OP_CONST, 7, 0, 0, 0, 0, F1_0),
          m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_MOV, 2, 7, 0, 0, 0, 0)));
    CASE(VS, NXIR_OK, "register written then read inside the loop",
         (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 2), m_i(&m, NXIR_OP_CONST, 7, 0, 0, 0, 0, F1_0),
          m_i(&m, NXIR_OP_MOV, 2, 7, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0)));

    /* control flow */
    CASE(VS, NXIR_OK, "IF without ELSE",
         (m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0), m_i(&m, NXIR_OP_MOV, 2, 2, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_TYPE, "IF on an f32", (m_i(&m, NXIR_OP_IF, 0, 2, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_CONTROL, "ELSE without IF", m_i(&m, NXIR_OP_ELSE, 0, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_CONTROL, "ENDIF without IF", m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_CONTROL, "ENDLOOP without LOOP", m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_CONTROL, "IF closed by ENDLOOP", (m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_CONTROL, "LOOP closed by ENDIF", (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 2), m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_CONTROL, "two ELSE",
         (m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0), m_i(&m, NXIR_OP_ELSE, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_ELSE, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_CONTROL, "ELSE inside a LOOP", (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 2), m_i(&m, NXIR_OP_ELSE, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_CONTROL, "IF left open at RET", m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0));
    CASE(VS, NXIR_E_CONTROL, "RET in the middle", (m_i(&m, NXIR_OP_STORE_OUT, 0, 0, 0, 0, 1, 0), m_i(&m, NXIR_OP_RET, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_CONTROL, "BREAK_IF outside a loop", m_i(&m, NXIR_OP_BREAK_IF, 0, 4, 0, 0, 0, 0));
    CASE(VS, NXIR_OK, "BREAK_IF inside an IF inside a loop",
         (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 3), m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0), m_i(&m, NXIR_OP_BREAK_IF, 0, 4, 0, 0, 0, 0),
          m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_TYPE, "BREAK_IF on an i32", (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 3), m_i(&m, NXIR_OP_BREAK_IF, 0, 3, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0)));
    {   /* last instruction is not RET */
        mod_t m; start(&m, VS); m_i(&m, NXIR_OP_STORE_OUT, 0, 0, 0, 0, 1, 0);
        expect(&m, NXIR_E_CONTROL, "module that does not end with RET");
    }

    /* loop bounds, cost and nesting */
    CASE(VS, NXIR_E_LOOP_BOUND, "loop bound 0", (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_LOOP_BOUND, "loop bound 65537", (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65537), m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_OK, "loop bound 65536", (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536), m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_COST, "two nested 65536 loops",
         (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536), m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536),
          m_i(&m, NXIR_OP_MOV, 2, 2, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0), m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0)));
    CASE(VS, NXIR_E_COST, "twelve nested 65536 loops (bound would overflow 64 bits)",
         (m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536), m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536), m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536),
          m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536), m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536), m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536),
          m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536), m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536), m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536),
          m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536), m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536), m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 65536)));
    {   /* the cost boundary: 1000 x 1000 iterations of a body of k instructions */
        for (int k = 3; k <= 4; k++) {
            mod_t m; start(&m, VS);
            m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 1000); m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 1000);
            for (int j = 0; j < k; j++) m_i(&m, NXIR_OP_MOV, 2, 2, 0, 0, 0, 0);
            m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0); m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0);
            finish(&m);
            expect(&m, k == 3 ? NXIR_OK : NXIR_E_COST, k == 3 ? "1e6 iterations x 3 is under the cost limit" : "1e6 iterations x 4 is over the cost limit");
        }
    }
    {   /* nesting depth 16 is fine, 17 is not */
        for (int depth = 16; depth <= 17; depth++) {
            mod_t m; start(&m, VS);
            for (int j = 0; j < depth; j++) m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0);
            for (int j = 0; j < depth; j++) m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0);
            finish(&m);
            expect(&m, depth == 16 ? NXIR_OK : NXIR_E_NEST, depth == 16 ? "16 nested IFs" : "17 nested IFs");
        }
    }
    {   /* instruction count limit */
        mod_t *m = (mod_t *)calloc(1, sizeof *m);
        if (!m) { g_fail = 1; return; }
        start(m, VS);
        while (m->n_inst < NXIR_MAX_INSTS - 2) m_i(m, NXIR_OP_MOV, 2, 2, 0, 0, 0, 0);
        finish(m);
        expect(m, NXIR_OK, "4096 instructions");
        m_i(m, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);   /* 4097th */
        expect(m, NXIR_E_LIMIT, "4097 instructions");
        free(m);
    }

    /* outputs */
    {
        mod_t m; start(&m, VS); m_i(&m, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
        expect(&m, NXIR_E_OUTPUT_UNWRITTEN, "no output written");
        start(&m, VS);
        m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0); m_i(&m, NXIR_OP_STORE_OUT, 0, 0, 0, 0, 1, 0);
        m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0); m_i(&m, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
        expect(&m, NXIR_E_OUTPUT_UNWRITTEN, "output written in one branch only");
        start(&m, VS);
        m_i(&m, NXIR_OP_IF, 0, 4, 0, 0, 0, 0); m_i(&m, NXIR_OP_STORE_OUT, 0, 0, 0, 0, 1, 0);
        m_i(&m, NXIR_OP_ELSE, 0, 0, 0, 0, 0, 0); m_i(&m, NXIR_OP_STORE_OUT, 0, 0, 0, 0, 1, 0);
        m_i(&m, NXIR_OP_ENDIF, 0, 0, 0, 0, 0, 0); m_i(&m, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
        expect(&m, NXIR_OK, "output written in both branches");
        start(&m, VS);
        m_i(&m, NXIR_OP_LOOP, 0, 0, 0, 0, 0, 2); m_i(&m, NXIR_OP_STORE_OUT, 0, 0, 0, 0, 1, 0);
        m_i(&m, NXIR_OP_ENDLOOP, 0, 0, 0, 0, 0, 0); m_i(&m, NXIR_OP_RET, 0, 0, 0, 0, 0, 0);
        expect(&m, NXIR_E_OUTPUT_UNWRITTEN, "output written only inside a loop (may run zero times)");
    }

    /* io and binding references */
    CASE(VS, NXIR_E_IO_REF, "LOAD_IN of an output entry", m_i(&m, NXIR_OP_LOAD_IN, 1, 0, 0, 0, 1, 0));
    CASE(VS, NXIR_E_IO_REF, "LOAD_IN of entry 5 (does not exist)", m_i(&m, NXIR_OP_LOAD_IN, 1, 0, 0, 0, 5, 0));
    CASE(VS, NXIR_E_TYPE, "LOAD_IN into the wrong type", m_i(&m, NXIR_OP_LOAD_IN, 2, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_IO_REF, "STORE_OUT to an input entry", m_i(&m, NXIR_OP_STORE_OUT, 0, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_TYPE, "STORE_OUT of the wrong type", m_i(&m, NXIR_OP_STORE_OUT, 0, 2, 0, 0, 1, 0));
    CASE(VS, NXIR_OK, "uniform read at offset 0", m_i(&m, NXIR_OP_LOAD_UNI, 1, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_OK, "uniform read of one scalar at the end", m_i(&m, NXIR_OP_LOAD_UNI, 2, 0, 0, 0, 0, 12));
    CASE(VS, NXIR_E_OFFSET, "uniform read past the end", m_i(&m, NXIR_OP_LOAD_UNI, 2, 0, 0, 0, 0, 16));
    CASE(VS, NXIR_E_OFFSET, "uniform vec4 read that starts at 4", m_i(&m, NXIR_OP_LOAD_UNI, 1, 0, 0, 0, 0, 4));
    CASE(VS, NXIR_E_OFFSET, "unaligned uniform read", m_i(&m, NXIR_OP_LOAD_UNI, 2, 0, 0, 0, 0, 2));
    CASE(VS, NXIR_E_OFFSET, "uniform read with a huge offset", m_i(&m, NXIR_OP_LOAD_UNI, 2, 0, 0, 0, 0, 0xFFFFFFFCu));
    CASE(VS, NXIR_E_BIND_REF, "uniform read from a texture binding", m_i(&m, NXIR_OP_LOAD_UNI, 2, 0, 0, 0, 1, 0));
    CASE(VS, NXIR_E_BIND_REF, "uniform read from binding 9", m_i(&m, NXIR_OP_LOAD_UNI, 2, 0, 0, 0, 9, 0));
    CASE(VS, NXIR_E_TYPE, "uniform read into a bool", m_i(&m, NXIR_OP_LOAD_UNI, 4, 0, 0, 0, 0, 0));
    CASE(VS, NXIR_E_STAGE_OP, "SAMPLE in a vertex shader", m_i(&m, NXIR_OP_SAMPLE, 1, 5, 0, 0, 1, 2));
    CASE(FS, NXIR_OK, "SAMPLE in a fragment shader", m_i(&m, NXIR_OP_SAMPLE, 1, 5, 0, 0, 1, 2));
    CASE(FS, NXIR_E_BIND_REF, "SAMPLE with a uniform as the texture", m_i(&m, NXIR_OP_SAMPLE, 1, 5, 0, 0, 0, 2));
    CASE(FS, NXIR_E_BIND_REF, "SAMPLE with a texture as the sampler", m_i(&m, NXIR_OP_SAMPLE, 1, 5, 0, 0, 1, 1));
    CASE(FS, NXIR_E_BIND_REF, "SAMPLE with a sampler index out of range", m_i(&m, NXIR_OP_SAMPLE, 1, 5, 0, 0, 1, 0xFFFFFFFFu));
    CASE(FS, NXIR_E_TYPE, "SAMPLE with vec4 coordinates", m_i(&m, NXIR_OP_SAMPLE, 1, 0, 0, 0, 1, 2));
    CASE(FS, NXIR_E_TYPE, "SAMPLE into a scalar", m_i(&m, NXIR_OP_SAMPLE, 2, 5, 0, 0, 1, 2));
}

static void test_misc(void) {
    check(NXGPU_API_MAJOR == 1 && NXGPU_MAX_BINDINGS == 32, "nxgpu.h constants");
    check(NXGPU_ERR_INVALID_ARG < 0 && NXGPU_OK == 0, "nxgpu status values");
    int all_text = 1;
    for (int e = 0; e < NXIR_E__COUNT; e++) {
        const char *s = nxir_strerror(e);
        if (!s || !s[0]) all_text = 0;
        for (int f = 0; f < e; f++)
            if (strcmp(s, nxir_strerror(f)) == 0) all_text = 0;
    }
    check(all_text, "every error code has a distinct non-empty text");
    check(strcmp(nxir_strerror(-1), "unknown error") == 0 && strcmp(nxir_strerror(9999), "unknown error") == 0,
          "out-of-range codes have a text");
    /* unaligned input */
    mod_t m; make_vertex(&m);
    uint8_t tmp[300];
    size_t n = m_build(&m, tmp + 1, sizeof tmp - 1);
    check(nxir_validate(tmp + 1, n, NULL) == NXIR_OK, "module at an odd address");
}

/* ======================================================================
 * Fuzzing
 * ====================================================================== */

static size_t mutate(const uint8_t *seed, size_t n, uint32_t inst_off, uint32_t n_inst,
                     uint8_t *out, size_t cap) {
    size_t len = n;
    memcpy(out, seed, n);
    uint32_t rounds = 1 + rnd() % 3;
    for (uint32_t r = 0; r < rounds; r++) {
        uint32_t kind = rnd() % 11;
        uint8_t *ins = out + inst_off + (rnd() % n_inst) * 16;   /* valid while len == n */
        switch (kind) {
        case 0: for (uint32_t k = 1 + rnd() % 3; k; k--) out[rnd() % len] ^= (uint8_t)(1u << (rnd() % 8)); break;
        case 1: out[rnd() % len] = (uint8_t)rnd(); break;
        case 2: len = rnd() % (len + 1); if (!len) len = 1; break;
        case 3: for (uint32_t k = 1 + rnd() % 32; k && len < cap; k--) out[len++] = (uint8_t)rnd(); break;
        case 4: if (len == n) w16(ins + (rnd() % 6) * 2, rnd() % 40); break;
        case 5: if (len == n) w16(ins, 1 + rnd() % 36); break;
        case 6: if (len == n) w16(ins + 2 + (rnd() % 4) * 2, rnd() % 12); break;
        case 7: if (len == n) { uint8_t *o2 = out + inst_off + (rnd() % n_inst) * 16; uint8_t t[16];
                                memcpy(t, ins, 16); memcpy(ins, o2, 16); memcpy(o2, t, 16); } break;
        case 8: if (len == n) w32(ins + 12, rnd() % 3 == 0 ? rnd() : rnd() % 20); break;
        case 9: w16(out + 12 + (rnd() % 3) * 2, rnd() % 40); break;
        default: if (len == n) w16(ins + 10, rnd() % 6); break;
        }
    }
    if (len >= 28 && rnd() % 2) w32(out + 24, (uint32_t)len);   /* keep total_size honest half the time */
    return len;
}

static void test_fuzz(void) {
    mod_t seeds[2];
    uint8_t sb[2][1024];
    size_t sn[2];
    nxir_info_t si[2];
    make_vertex(&seeds[0]);
    make_fragment(&seeds[1]);
    for (int i = 0; i < 2; i++) {
        sn[i] = m_build(&seeds[i], sb[i], sizeof sb[i]);
        if (nxir_validate(sb[i], sn[i], &si[i]) != NXIR_OK) { check(0, "fuzz seed is valid"); return; }
    }

    uint32_t accepted = 0, executed = 0, iterations = 400000;
    uint32_t by_error[NXIR_E__COUNT];
    memset(by_error, 0, sizeof by_error);
    int bad_code = 0, bad_info = 0, nondet = 0, bad_run = 0;
    const char *first_bad = NULL;

    for (uint32_t it = 0; it < iterations; it++) {
        uint8_t buf[1100];
        int s = (int)(rnd() & 1u);
        size_t len;
        if (it % 50 == 49) {   /* pure noise with a plausible start */
            len = 32 + rnd() % 200;
            for (size_t k = 0; k < len; k++) buf[k] = (uint8_t)rnd();
            w32(buf, NXIR_MAGIC); w16(buf + 4, 1); w16(buf + 6, 0); w16(buf + 8, 1 + rnd() % 2);
            w32(buf + 24, (uint32_t)len);
        } else {
            len = mutate(sb[s], sn[s], si[s].inst_off, si[s].n_inst, buf, sizeof buf);
        }
        uint8_t *h = (uint8_t *)malloc(len);   /* exact-size block: sanitizers see over-reads */
        if (!h) { check(0, "fuzz allocation"); return; }
        memcpy(h, buf, len);
        nxir_info_t a, b;
        int ra = nxir_validate(h, len, &a);
        int rb = nxir_validate(h, len, &b);
        if (ra < 0 || ra >= NXIR_E__COUNT) bad_code = 1; else by_error[ra]++;
        if (ra != rb || a.inst != b.inst || a.cost != b.cost) nondet = 1;
        if (a.error != ra) bad_info = 1;
        if (ra == NXIR_OK) {
            accepted++;
            if (a.cost > NXIR_MAX_COST || a.cost == 0) bad_info = 1;
            for (int run = 0; run < 3; run++) {
                const char *why = run_ref(h, &a);
                executed++;
                if (why) { bad_run = 1; if (!first_bad) first_bad = why; }
            }
        }
        free(h);
    }

    printf("fuzz: %u mutants, %u accepted and executed %u times\n", iterations, accepted, executed);
    for (int e = 0; e < NXIR_E__COUNT; e++)
        if (by_error[e]) printf("  %-24s %u\n", nxir_strerror(e), by_error[e]);
    check(!bad_code, "fuzz: every result is a known error code");
    check(!bad_info, "fuzz: info.error matches the result, accepted cost is in range");
    check(!nondet, "fuzz: validation is deterministic");
    if (bad_run) printf("  reference interpreter: %s\n", first_bad);
    check(!bad_run, "fuzz: every accepted module runs as the validator promised");
    check(accepted >= 500, "fuzz: enough mutants are accepted to exercise the interpreter");
    int deep = 0;   /* the fuzzer reached the instruction checks, not just the header */
    for (int e = NXIR_E_OPCODE; e <= NXIR_E_OUTPUT_UNWRITTEN; e++) if (by_error[e]) deep++;
    check(deep >= 8, "fuzz: reached at least 8 different instruction-level errors");
}

int main(void) {
    test_valid_modules();
    test_header();
    test_tables();
    test_instructions();
    test_misc();
    test_fuzz();
    printf("RESULT: %s (%d checks)\n", g_fail ? "FAIL" : "PASS", g_checks);
    return g_fail ? 1 : 0;
}
