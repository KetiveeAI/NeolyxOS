/*
 * NXIR builder - assembles an NXIR module in memory (header only)
 *
 * For tests, tools and, later, the NXSL compiler's back end. It needs no libc
 * and no heap: the caller owns an nxb_t (about 66 KiB) and an output buffer.
 * The builder never validates; always run the result through nxir_validate
 * (nxgpu_shader_create does).
 *
 *   nxb_t *b = ...;                       // caller storage
 *   nxb_begin(b, NXIR_STAGE_VERTEX);
 *   int pos = nxb_reg(b, NXIR_VEC4F);
 *   int in0 = nxb_io(b, NXIR_IO_IN, NXIR_SEM_USER, 0, NXIR_VEC4F);
 *   nxb_inst(b, NXIR_OP_LOAD_IN, pos, 0, 0, 0, in0, 0);
 *   ...
 *   size_t n = nxb_finish(b, out, cap);   // 0 when cap is too small
 *
 * Each helper returns the index it created, or -1 when a limit is reached
 * (the builder then stays failed and nxb_finish returns 0).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXIR_BUILD_H
#define NEOLYX_NXIR_BUILD_H

#include "nxir.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t op, dst, a, b, c, aux;
    uint32_t imm;
} nxb_inst_t;

typedef struct {
    uint16_t   stage;
    int        failed;
    uint32_t   n_regs, n_io, n_bind, n_inst;
    uint8_t    regs[NXIR_MAX_REGS];
    uint8_t    io[NXIR_MAX_IO][4];
    uint8_t    bind_kind[NXIR_MAX_BINDINGS];
    uint16_t   bind_num[NXIR_MAX_BINDINGS];
    uint32_t   bind_size[NXIR_MAX_BINDINGS];
    nxb_inst_t insts[NXIR_MAX_INSTS];
} nxb_t;

static inline void nxb_begin(nxb_t *b, uint16_t stage) {
    uint8_t *p = (uint8_t *)b;
    for (size_t i = 0; i < sizeof *b; i++) p[i] = 0;
    b->stage = stage;
}

static inline int nxb_reg(nxb_t *b, uint8_t type) {
    if (b->n_regs >= NXIR_MAX_REGS) { b->failed = 1; return -1; }
    b->regs[b->n_regs] = type;
    return (int)b->n_regs++;
}

static inline int nxb_io(nxb_t *b, uint8_t dir, uint8_t sem, uint8_t slot, uint8_t type) {
    if (b->n_io >= NXIR_MAX_IO) { b->failed = 1; return -1; }
    b->io[b->n_io][0] = dir; b->io[b->n_io][1] = sem;
    b->io[b->n_io][2] = slot; b->io[b->n_io][3] = type;
    return (int)b->n_io++;
}

/* number: the binding number apps use; size: bytes of a uniform block, else 0 */
static inline int nxb_bind(nxb_t *b, uint8_t kind, uint16_t number, uint32_t size) {
    if (b->n_bind >= NXIR_MAX_BINDINGS) { b->failed = 1; return -1; }
    b->bind_kind[b->n_bind] = kind;
    b->bind_num[b->n_bind] = number;
    b->bind_size[b->n_bind] = size;
    return (int)b->n_bind++;
}

static inline int nxb_inst(nxb_t *b, uint16_t op, int dst, int a, int bb, int c, int aux, uint32_t imm) {
    nxb_inst_t *i;
    if (b->n_inst >= NXIR_MAX_INSTS) { b->failed = 1; return -1; }
    i = &b->insts[b->n_inst];
    i->op = op; i->dst = (uint16_t)dst; i->a = (uint16_t)a; i->b = (uint16_t)bb;
    i->c = (uint16_t)c; i->aux = (uint16_t)aux; i->imm = imm;
    return (int)b->n_inst++;
}

/* Bit pattern of a float, for CONST and LOAD_UNI immediates. */
static inline uint32_t nxb_f32(float f) {
    union { float f; uint32_t u; } v;
    v.f = f;
    return v.u;
}

static inline void nxb_w16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void nxb_w32(uint8_t *p, uint32_t v) { nxb_w16(p, v); nxb_w16(p + 2, v >> 16); }

/* Serializes the module. Returns its length, or 0 when the builder failed or
 * cap is too small. */
static inline size_t nxb_finish(const nxb_t *b, uint8_t *out, size_t cap) {
    size_t reg_bytes = ((size_t)b->n_regs + 3u) & ~(size_t)3u;
    size_t total = NXIR_HEADER_SIZE + reg_bytes + (size_t)b->n_io * NXIR_IO_SIZE +
                   (size_t)b->n_bind * NXIR_BIND_SIZE + (size_t)b->n_inst * NXIR_INST_SIZE;
    size_t o, i;
    if (b->failed || total > cap) return 0;
    for (i = 0; i < total; i++) out[i] = 0;
    nxb_w32(out, NXIR_MAGIC);
    nxb_w16(out + 4, NXIR_VERSION_MAJOR);
    nxb_w16(out + 6, NXIR_VERSION_MINOR);
    nxb_w16(out + 8, b->stage);
    nxb_w16(out + 12, b->n_regs);
    nxb_w16(out + 14, b->n_io);
    nxb_w16(out + 16, b->n_bind);
    nxb_w32(out + 20, b->n_inst);
    nxb_w32(out + 24, (uint32_t)total);
    o = NXIR_HEADER_SIZE;
    for (i = 0; i < b->n_regs; i++) out[o + i] = b->regs[i];
    o += reg_bytes;
    for (i = 0; i < b->n_io; i++, o += NXIR_IO_SIZE) {
        out[o] = b->io[i][0]; out[o + 1] = b->io[i][1]; out[o + 2] = b->io[i][2]; out[o + 3] = b->io[i][3];
    }
    for (i = 0; i < b->n_bind; i++, o += NXIR_BIND_SIZE) {
        out[o] = b->bind_kind[i];
        nxb_w16(out + o + 2, b->bind_num[i]);
        nxb_w32(out + o + 4, b->bind_size[i]);
    }
    for (i = 0; i < b->n_inst; i++, o += NXIR_INST_SIZE) {
        nxb_w16(out + o, b->insts[i].op);       nxb_w16(out + o + 2, b->insts[i].dst);
        nxb_w16(out + o + 4, b->insts[i].a);    nxb_w16(out + o + 6, b->insts[i].b);
        nxb_w16(out + o + 8, b->insts[i].c);    nxb_w16(out + o + 10, b->insts[i].aux);
        nxb_w32(out + o + 12, b->insts[i].imm);
    }
    return total;
}

#ifdef __cplusplus
}
#endif

#endif /* NEOLYX_NXIR_BUILD_H */
