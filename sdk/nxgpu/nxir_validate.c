/*
 * NXIR validator (see nxir.h and docs/desktop/proposals/nxgpu-api-and-nxir.md)
 *
 * Treats the module as hostile input. Checks, in order: header, section
 * sizes, the register, io and binding tables, then every instruction with a
 * single forward pass that tracks
 *   - definite assignment of registers and outputs (bitsets, merged at
 *     IF/ELSE/ENDIF and reset at ENDLOOP),
 *   - the structured-control-flow stack,
 *   - the worst-case instruction count (loop bounds multiply).
 *
 * Freestanding: no libc, no heap, a bounded stack. Reads the module only
 * through byte loads, so it works on unaligned data.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxir.h"

/* ---- Small helpers ---- */

typedef struct {
    uint32_t regs[NXIR_MAX_REGS / 32u];  /* registers definitely written */
    uint32_t outs;                        /* io entries (outputs) definitely written */
} defs_t;

static int bit_get(const uint32_t *b, uint32_t i) { return (int)((b[i >> 5] >> (i & 31u)) & 1u); }
static void bit_set(uint32_t *b, uint32_t i) { b[i >> 5] |= 1u << (i & 31u); }

static void defs_copy(defs_t *d, const defs_t *s) {
    for (uint32_t i = 0; i < NXIR_MAX_REGS / 32u; i++) d->regs[i] = s->regs[i];
    d->outs = s->outs;
}

static void defs_and(defs_t *d, const defs_t *s) {
    for (uint32_t i = 0; i < NXIR_MAX_REGS / 32u; i++) d->regs[i] &= s->regs[i];
    d->outs &= s->outs;
}

static int fail(nxir_info_t *info, int err, uint32_t inst) {
    info->error = err;
    info->inst = inst;
    return err;
}

static int type_ok(uint32_t t) {
    uint32_t base = t & 15u;
    return t < 0x40u && base >= NXIR_BOOL && base <= NXIR_F32;
}

#define T_BASE(t)  NXIR_TYPE_BASE(t)
#define T_LANES(t) NXIR_TYPE_LANES(t)
#define T_SCALAR(t) (T_LANES(t) == 1u)
#define T_BOOL1 NXIR_TYPE(NXIR_BOOL, 1)
#define T_NUM(t)  (T_BASE(t) != NXIR_BOOL)

/* ---- Validation context (tables, read-only during the instruction pass) ---- */

typedef struct {
    const uint8_t *d;
    uint16_t stage, n_regs, n_io, n_bind;
    uint8_t  regty[NXIR_MAX_REGS];
    uint8_t  io_dir[NXIR_MAX_IO], io_sem[NXIR_MAX_IO], io_slot[NXIR_MAX_IO], io_type[NXIR_MAX_IO];
    uint8_t  bind_kind[NXIR_MAX_BINDINGS];
    uint16_t bind_num[NXIR_MAX_BINDINGS];
    uint32_t bind_size[NXIR_MAX_BINDINGS];
    uint32_t out_mask;                    /* io entries that are outputs */
} ctx_t;

typedef struct {
    uint8_t  kind;                        /* 1 IF, 2 LOOP */
    uint8_t  had_else;
    uint64_t prev_mult;
    defs_t   snap;                        /* definitions on entry */
    defs_t   then_defs;                   /* definitions at the end of the THEN branch */
} frame_t;

#define F_IF   1u
#define F_LOOP 2u

typedef struct {
    defs_t   defs;
    frame_t  stack[NXIR_MAX_NEST];
    uint32_t depth;
    uint64_t mult;                        /* product of enclosing loop bounds, saturated */
    uint64_t cost;
} state_t;

/* Which instruction fields an opcode uses. The rest must be zero. */
#define U_D 1u
#define U_A 2u
#define U_B 4u
#define U_C 8u
#define U_X 16u
#define U_I 32u

static int rd_reg(const ctx_t *c, const defs_t *df, uint32_t r, uint8_t *ty) {
    if (r >= c->n_regs) return NXIR_E_OPERAND;
    if (!bit_get(df->regs, r)) return NXIR_E_UNDEF;
    *ty = c->regty[r];
    return NXIR_OK;
}

static int wr_reg(const ctx_t *c, uint32_t r, uint8_t *ty) {
    if (r >= c->n_regs) return NXIR_E_OPERAND;
    *ty = c->regty[r];
    return NXIR_OK;
}

static int has_loop(const state_t *st) {
    for (uint32_t i = 0; i < st->depth; i++)
        if (st->stack[i].kind == F_LOOP) return 1;
    return 0;
}

/* Checks instruction `index`, updates the state, returns NXIR_OK or an error. */
static int run_inst(const ctx_t *c, state_t *st, const uint8_t *ip, uint32_t index,
                    uint32_t n_inst) {
    const uint32_t op  = nxir_rd16(ip + 0);
    const uint32_t dst = nxir_rd16(ip + 2);
    const uint32_t a   = nxir_rd16(ip + 4);
    const uint32_t b   = nxir_rd16(ip + 6);
    const uint32_t cc  = nxir_rd16(ip + 8);
    const uint32_t aux = nxir_rd16(ip + 10);
    const uint32_t imm = nxir_rd32(ip + 12);
    uint32_t used = 0;
    int wdst = 0;
    int e;
    uint8_t td = 0, ta = 0, tb = 0, tc = 0;

    /* Cost: this instruction runs at most `mult` times. */
    st->cost += st->mult;
    if (st->cost > NXIR_MAX_COST) return NXIR_E_COST;

    switch (op) {
    case NXIR_OP_CONST:
        used = U_D | U_I;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (!T_SCALAR(td)) return NXIR_E_TYPE;
        if (T_BASE(td) == NXIR_BOOL && imm > 1u) return NXIR_E_IMM;
        if (T_BASE(td) == NXIR_F32 && ((imm >> 23) & 0xFFu) == 0xFFu) return NXIR_E_IMM;
        wdst = 1;
        break;

    case NXIR_OP_MOV:
        used = U_D | U_A;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (td != ta) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_ADD: case NXIR_OP_SUB: case NXIR_OP_MUL: case NXIR_OP_DIV:
    case NXIR_OP_MIN: case NXIR_OP_MAX:
        used = U_D | U_A | U_B;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = rd_reg(c, &st->defs, b, &tb))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (td != ta || td != tb || !T_NUM(td)) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_NEG: case NXIR_OP_ABS:
        used = U_D | U_A;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (td != ta || (T_BASE(td) != NXIR_I32 && T_BASE(td) != NXIR_F32)) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_SQRT: case NXIR_OP_FLOOR:
        used = U_D | U_A;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (td != ta || T_BASE(td) != NXIR_F32) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_FMA:
        used = U_D | U_A | U_B | U_C;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = rd_reg(c, &st->defs, b, &tb))) return e;
        if ((e = rd_reg(c, &st->defs, cc, &tc))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (td != ta || td != tb || td != tc || T_BASE(td) != NXIR_F32) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_DOT:
        used = U_D | U_A | U_B;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = rd_reg(c, &st->defs, b, &tb))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (ta != tb || T_BASE(ta) != NXIR_F32 || T_LANES(ta) < 2u) return NXIR_E_TYPE;
        if (td != NXIR_TYPE(NXIR_F32, 1)) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_EQ: case NXIR_OP_NE: case NXIR_OP_LT: case NXIR_OP_LE:
        used = U_D | U_A | U_B;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = rd_reg(c, &st->defs, b, &tb))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (ta != tb) return NXIR_E_TYPE;
        if ((op == NXIR_OP_LT || op == NXIR_OP_LE) && !T_NUM(ta)) return NXIR_E_TYPE;
        if (td != NXIR_TYPE(NXIR_BOOL, T_LANES(ta))) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_AND: case NXIR_OP_OR:
        used = U_D | U_A | U_B;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = rd_reg(c, &st->defs, b, &tb))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (td != ta || td != tb || T_BASE(td) != NXIR_BOOL) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_NOT:
        used = U_D | U_A;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (td != ta || T_BASE(td) != NXIR_BOOL) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_SELECT:
        used = U_D | U_A | U_B | U_C;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = rd_reg(c, &st->defs, b, &tb))) return e;
        if ((e = rd_reg(c, &st->defs, cc, &tc))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (td != tb || td != tc) return NXIR_E_TYPE;
        if (ta != NXIR_TYPE(NXIR_BOOL, T_LANES(td))) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_CAST:
        used = U_D | U_A;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (!T_NUM(ta) || !T_NUM(td) || T_BASE(ta) == T_BASE(td) ||
            T_LANES(ta) != T_LANES(td)) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_EXTRACT:
        used = U_D | U_A | U_X;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (T_LANES(ta) < 2u || aux >= T_LANES(ta)) return NXIR_E_OPERAND;
        if (td != NXIR_TYPE(T_BASE(ta), 1)) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_COMPOSE: {
        uint32_t lanes, k;
        uint32_t src[4];
        if ((e = wr_reg(c, dst, &td))) return e;
        lanes = T_LANES(td);
        if (lanes < 2u) return NXIR_E_TYPE;
        used = U_D | U_A | U_B | (lanes >= 3u ? U_C : 0u) | (lanes == 4u ? U_X : 0u);
        src[0] = a; src[1] = b; src[2] = cc; src[3] = aux;
        for (k = 0; k < lanes; k++) {
            uint8_t ts = 0;
            if ((e = rd_reg(c, &st->defs, src[k], &ts))) return e;
            if (ts != NXIR_TYPE(T_BASE(td), 1)) return NXIR_E_TYPE;
        }
        wdst = 1;
        break;
    }

    case NXIR_OP_LOAD_IN:
        used = U_D | U_X;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (aux >= c->n_io || c->io_dir[aux] != NXIR_IO_IN) return NXIR_E_IO_REF;
        if (c->io_type[aux] != td) return NXIR_E_TYPE;
        wdst = 1;
        break;

    case NXIR_OP_STORE_OUT:
        used = U_A | U_X;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if (aux >= c->n_io || c->io_dir[aux] != NXIR_IO_OUT) return NXIR_E_IO_REF;
        if (c->io_type[aux] != ta) return NXIR_E_TYPE;
        st->defs.outs |= 1u << aux;
        break;

    case NXIR_OP_LOAD_UNI:
        used = U_D | U_X | U_I;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (!T_NUM(td)) return NXIR_E_TYPE;
        if (aux >= c->n_bind || c->bind_kind[aux] != NXIR_BIND_UNIFORM) return NXIR_E_BIND_REF;
        if ((imm & 3u) != 0u) return NXIR_E_OFFSET;
        if ((uint64_t)imm + (uint64_t)T_LANES(td) * 4u > (uint64_t)c->bind_size[aux])
            return NXIR_E_OFFSET;
        wdst = 1;
        break;

    case NXIR_OP_SAMPLE:
        used = U_D | U_A | U_X | U_I;
        if (c->stage != NXIR_STAGE_FRAGMENT) return NXIR_E_STAGE_OP;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if ((e = wr_reg(c, dst, &td))) return e;
        if (td != NXIR_VEC4F || ta != NXIR_TYPE(NXIR_F32, 2)) return NXIR_E_TYPE;
        if (aux >= c->n_bind || c->bind_kind[aux] != NXIR_BIND_TEXTURE2D) return NXIR_E_BIND_REF;
        if (imm >= c->n_bind || c->bind_kind[imm] != NXIR_BIND_SAMPLER) return NXIR_E_BIND_REF;
        wdst = 1;
        break;

    case NXIR_OP_IF: {
        frame_t *f;
        used = U_A;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if (ta != T_BOOL1) return NXIR_E_TYPE;
        if (st->depth >= NXIR_MAX_NEST) return NXIR_E_NEST;
        f = &st->stack[st->depth++];
        f->kind = F_IF;
        f->had_else = 0;
        f->prev_mult = st->mult;
        defs_copy(&f->snap, &st->defs);
        break;
    }

    case NXIR_OP_ELSE: {
        frame_t *f;
        if (st->depth == 0u) return NXIR_E_CONTROL;
        f = &st->stack[st->depth - 1u];
        if (f->kind != F_IF || f->had_else) return NXIR_E_CONTROL;
        defs_copy(&f->then_defs, &st->defs);
        defs_copy(&st->defs, &f->snap);
        f->had_else = 1;
        break;
    }

    case NXIR_OP_ENDIF: {
        frame_t *f;
        if (st->depth == 0u) return NXIR_E_CONTROL;
        f = &st->stack[st->depth - 1u];
        if (f->kind != F_IF) return NXIR_E_CONTROL;
        if (f->had_else) defs_and(&st->defs, &f->then_defs);
        else defs_copy(&st->defs, &f->snap);
        st->depth--;
        break;
    }

    case NXIR_OP_LOOP: {
        frame_t *f;
        uint64_t m;
        used = U_I;
        if (imm == 0u || imm > NXIR_MAX_LOOP) return NXIR_E_LOOP_BOUND;
        if (st->depth >= NXIR_MAX_NEST) return NXIR_E_NEST;
        f = &st->stack[st->depth++];
        f->kind = F_LOOP;
        f->had_else = 0;
        f->prev_mult = st->mult;
        defs_copy(&f->snap, &st->defs);
        m = st->mult * (uint64_t)imm;           /* mult <= 2^22+1, imm <= 2^16: no overflow */
        st->mult = m > NXIR_MAX_COST + 1ull ? NXIR_MAX_COST + 1ull : m;
        break;
    }

    case NXIR_OP_BREAK_IF:
        used = U_A;
        if ((e = rd_reg(c, &st->defs, a, &ta))) return e;
        if (ta != T_BOOL1) return NXIR_E_TYPE;
        if (!has_loop(st)) return NXIR_E_CONTROL;
        break;

    case NXIR_OP_ENDLOOP: {
        frame_t *f;
        if (st->depth == 0u) return NXIR_E_CONTROL;
        f = &st->stack[st->depth - 1u];
        if (f->kind != F_LOOP) return NXIR_E_CONTROL;
        defs_copy(&st->defs, &f->snap);   /* the body may run zero times */
        st->mult = f->prev_mult;
        st->depth--;
        break;
    }

    case NXIR_OP_RET:
        if (st->depth != 0u || index + 1u != n_inst) return NXIR_E_CONTROL;
        if ((st->defs.outs & c->out_mask) != c->out_mask) return NXIR_E_OUTPUT_UNWRITTEN;
        break;

    default:
        return NXIR_E_OPCODE;
    }

    /* Fields the opcode does not use must be zero (one encoding per program). */
    if (!(used & U_D) && dst) return NXIR_E_OPERAND;
    if (!(used & U_A) && a)   return NXIR_E_OPERAND;
    if (!(used & U_B) && b)   return NXIR_E_OPERAND;
    if (!(used & U_C) && cc)  return NXIR_E_OPERAND;
    if (!(used & U_X) && aux) return NXIR_E_OPERAND;
    if (!(used & U_I) && imm) return NXIR_E_OPERAND;

    if (wdst) bit_set(st->defs.regs, dst);
    return NXIR_OK;
}

/* ---- Tables ---- */

static int read_io(ctx_t *c, nxir_info_t *info, uint32_t io_off) {
    uint32_t n_vpos = 0, n_color = 0;
    for (uint32_t i = 0; i < c->n_io; i++) {
        const uint8_t *e = c->d + io_off + i * NXIR_IO_SIZE;
        uint32_t dir = e[0], sem = e[1], slot = e[2], type = e[3];
        if (dir > NXIR_IO_OUT || sem > NXIR_SEM_COLOR || !type_ok(type)) return fail(info, NXIR_E_IO, NXIR_NO_INST);
        if (sem == NXIR_SEM_POSITION) {
            if (dir != NXIR_IO_OUT || c->stage != NXIR_STAGE_VERTEX || type != NXIR_VEC4F || slot != 0u)
                return fail(info, NXIR_E_IO, NXIR_NO_INST);
            n_vpos++;
        } else if (sem == NXIR_SEM_COLOR) {
            if (dir != NXIR_IO_OUT || c->stage != NXIR_STAGE_FRAGMENT || type != NXIR_VEC4F ||
                slot >= NXIR_MAX_COLOR_SLOT)
                return fail(info, NXIR_E_IO, NXIR_NO_INST);
            n_color++;
        } else {
            if (slot >= NXIR_MAX_USER_SLOT || T_BASE(type) == NXIR_BOOL)
                return fail(info, NXIR_E_IO, NXIR_NO_INST);
            if (c->stage == NXIR_STAGE_VERTEX) {
                /* inputs: any number type; outputs (varyings): f32 only */
                if (dir == NXIR_IO_OUT && T_BASE(type) != NXIR_F32) return fail(info, NXIR_E_IO, NXIR_NO_INST);
            } else {
                /* fragment: inputs are interpolated f32; outputs are colors only */
                if (dir == NXIR_IO_OUT || T_BASE(type) != NXIR_F32) return fail(info, NXIR_E_IO, NXIR_NO_INST);
            }
        }
        for (uint32_t j = 0; j < i; j++)
            if (c->io_dir[j] == dir && c->io_sem[j] == sem && c->io_slot[j] == slot)
                return fail(info, NXIR_E_IO, NXIR_NO_INST);
        c->io_dir[i] = (uint8_t)dir;
        c->io_sem[i] = (uint8_t)sem;
        c->io_slot[i] = (uint8_t)slot;
        c->io_type[i] = (uint8_t)type;
        if (dir == NXIR_IO_OUT) c->out_mask |= 1u << i;
    }
    if (c->stage == NXIR_STAGE_VERTEX && n_vpos != 1u) return fail(info, NXIR_E_IO, NXIR_NO_INST);
    if (c->stage == NXIR_STAGE_FRAGMENT && n_color == 0u) return fail(info, NXIR_E_IO, NXIR_NO_INST);
    return NXIR_OK;
}

static int read_bind(ctx_t *c, nxir_info_t *info, uint32_t bind_off) {
    for (uint32_t i = 0; i < c->n_bind; i++) {
        const uint8_t *e = c->d + bind_off + i * NXIR_BIND_SIZE;
        uint32_t kind = e[0], rsv = e[1];
        uint32_t num = nxir_rd16(e + 2), size = nxir_rd32(e + 4);
        if (kind < NXIR_BIND_UNIFORM || kind > NXIR_BIND_SAMPLER || rsv != 0u || num >= NXIR_MAX_BIND_NUMBER)
            return fail(info, NXIR_E_BIND, NXIR_NO_INST);
        if (kind == NXIR_BIND_UNIFORM) {
            if (size < 4u || size > NXIR_MAX_UNIFORM || (size & 3u)) return fail(info, NXIR_E_BIND, NXIR_NO_INST);
        } else if (size != 0u) {
            return fail(info, NXIR_E_BIND, NXIR_NO_INST);
        }
        for (uint32_t j = 0; j < i; j++)
            if (c->bind_num[j] == num) return fail(info, NXIR_E_BIND, NXIR_NO_INST);
        c->bind_kind[i] = (uint8_t)kind;
        c->bind_num[i] = (uint16_t)num;
        c->bind_size[i] = size;
    }
    return NXIR_OK;
}

/* ---- Entry points ---- */

int nxir_validate(const uint8_t *data, size_t size, nxir_info_t *info) {
    nxir_info_t local;
    ctx_t c;
    state_t st;
    uint64_t reg_bytes, io_off, bind_off, inst_off, end;
    uint32_t n_inst;
    uint8_t *z;
    int e;

    if (!info) info = &local;
    z = (uint8_t *)info;
    for (size_t k = 0; k < sizeof(*info); k++) z[k] = 0;
    info->inst = NXIR_NO_INST;

    if (!data || size < NXIR_HEADER_SIZE) return fail(info, NXIR_E_TRUNCATED, NXIR_NO_INST);
    if (nxir_rd32(data) != NXIR_MAGIC) return fail(info, NXIR_E_MAGIC, NXIR_NO_INST);
    if (nxir_rd16(data + 4) != NXIR_VERSION_MAJOR || nxir_rd16(data + 6) > NXIR_VERSION_MINOR)
        return fail(info, NXIR_E_VERSION, NXIR_NO_INST);

    info->stage = nxir_rd16(data + 8);
    if (info->stage != NXIR_STAGE_VERTEX && info->stage != NXIR_STAGE_FRAGMENT)
        return fail(info, NXIR_E_STAGE, NXIR_NO_INST);
    if (nxir_rd16(data + 10) != 0u || nxir_rd16(data + 18) != 0u || nxir_rd32(data + 28) != 0u)
        return fail(info, NXIR_E_FLAGS, NXIR_NO_INST);

    info->n_regs = nxir_rd16(data + 12);
    info->n_io = nxir_rd16(data + 14);
    info->n_bind = nxir_rd16(data + 16);
    n_inst = nxir_rd32(data + 20);
    info->n_inst = n_inst;
    if (n_inst == 0u) return fail(info, NXIR_E_EMPTY, NXIR_NO_INST);
    if (info->n_regs > NXIR_MAX_REGS || info->n_io > NXIR_MAX_IO ||
        info->n_bind > NXIR_MAX_BINDINGS || n_inst > NXIR_MAX_INSTS)
        return fail(info, NXIR_E_LIMIT, NXIR_NO_INST);

    if ((uint64_t)nxir_rd32(data + 24) != (uint64_t)size) return fail(info, NXIR_E_SIZE, NXIR_NO_INST);
    reg_bytes = ((uint64_t)info->n_regs + 3u) & ~(uint64_t)3u;
    io_off = NXIR_HEADER_SIZE + reg_bytes;
    bind_off = io_off + (uint64_t)info->n_io * NXIR_IO_SIZE;
    inst_off = bind_off + (uint64_t)info->n_bind * NXIR_BIND_SIZE;
    end = inst_off + (uint64_t)n_inst * NXIR_INST_SIZE;
    if (end > (uint64_t)size) return fail(info, NXIR_E_TRUNCATED, NXIR_NO_INST);
    if (end < (uint64_t)size) return fail(info, NXIR_E_SIZE, NXIR_NO_INST);
    info->reg_off = NXIR_HEADER_SIZE;
    info->io_off = (uint32_t)io_off;
    info->bind_off = (uint32_t)bind_off;
    info->inst_off = (uint32_t)inst_off;

    /* Context and register table */
    z = (uint8_t *)&c;
    for (size_t k = 0; k < sizeof(c); k++) z[k] = 0;
    c.d = data;
    c.stage = info->stage;
    c.n_regs = info->n_regs;
    c.n_io = info->n_io;
    c.n_bind = info->n_bind;
    for (uint32_t i = 0; i < c.n_regs; i++) {
        uint32_t t = data[NXIR_HEADER_SIZE + i];
        if (!type_ok(t)) return fail(info, NXIR_E_REG_TYPE, NXIR_NO_INST);
        c.regty[i] = (uint8_t)t;
    }
    for (uint64_t i = c.n_regs; i < reg_bytes; i++)
        if (data[NXIR_HEADER_SIZE + i] != 0u) return fail(info, NXIR_E_PADDING, NXIR_NO_INST);

    if ((e = read_io(&c, info, (uint32_t)io_off)) != NXIR_OK) return e;
    if ((e = read_bind(&c, info, (uint32_t)bind_off)) != NXIR_OK) return e;

    /* Instruction pass */
    z = (uint8_t *)&st;
    for (size_t k = 0; k < sizeof(st); k++) z[k] = 0;
    st.mult = 1u;
    for (uint32_t i = 0; i < n_inst; i++) {
        e = run_inst(&c, &st, data + inst_off + (uint64_t)i * NXIR_INST_SIZE, i, n_inst);
        if (e != NXIR_OK) return fail(info, e, i);
    }
    /* run_inst accepts RET only as the last instruction; so the last one must
     * have been RET, which also proved depth == 0 and all outputs written. */
    if (nxir_rd16(data + inst_off + (uint64_t)(n_inst - 1u) * NXIR_INST_SIZE) != NXIR_OP_RET)
        return fail(info, NXIR_E_CONTROL, n_inst - 1u);

    info->cost = st.cost;
    info->error = NXIR_OK;
    return NXIR_OK;
}

const char *nxir_strerror(int error) {
    static const char *const names[NXIR_E__COUNT] = {
        "ok",
        "module is truncated",
        "bad magic",
        "unsupported version",
        "unsupported shader stage",
        "reserved header field is not zero",
        "sizes do not match",
        "a count is above its limit",
        "module has no instructions",
        "bad type in the register table",
        "register table padding is not zero",
        "bad or duplicate input/output entry",
        "bad or duplicate binding entry",
        "unknown opcode",
        "bad operand (register range or unused field)",
        "operand types do not fit the opcode",
        "register read before it is written on every path",
        "broken control-flow structure",
        "control flow nested too deep",
        "loop bound is zero or too large",
        "worst-case instruction count is too large",
        "opcode not allowed in this stage",
        "input/output reference is wrong",
        "binding reference is wrong",
        "uniform read is unaligned or outside its block",
        "immediate value is not allowed",
        "an output is not written on every path",
    };
    if (error < 0 || error >= NXIR_E__COUNT) return "unknown error";
    return names[error];
}
