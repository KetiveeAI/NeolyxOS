/*
 * NeolyxOS Terminal - output and key translation. See nxterm.h.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxterm.h"

enum { ST_TEXT = 0, ST_ESC, ST_ESC_MORE, ST_CSI, ST_STRING };

/* The final byte of ESC [ ... */
static nxterm_op_type_t csi_op(const nxterm_t *t, uint8_t final, nxterm_op_t *op) {
    int n = t->param > 0 ? t->param : 1;        /* absent or 0 means 1 for movement */
    int mode = t->param > 0 ? t->param : 0;     /* ... and 0 for erasing */
    if (t->bad) return NXTERM_NONE;
    switch (final) {
    case 'C': op->n = n; return NXTERM_RIGHT;
    case 'D': op->n = n; return NXTERM_LEFT;
    case 'G': op->n = n - 1; return NXTERM_COLUMN;
    case 'H': op->n = 0; return NXTERM_COLUMN;  /* no rows to move to */
    case 'K':
        if (mode == 0) return NXTERM_ERASE_END;
        if (mode == 1) return NXTERM_ERASE_START;
        if (mode == 2) return NXTERM_ERASE_LINE;
        return NXTERM_NONE;
    case 'J':
        if (mode == 0) return NXTERM_ERASE_END;
        if (mode == 2 || mode == 3) return NXTERM_CLEAR;
        return NXTERM_NONE;
    default:
        return NXTERM_NONE;
    }
}

/* Bytes outside sequences. */
static nxterm_op_type_t text_op(uint8_t c, nxterm_op_t *op) {
    switch (c) {
    case '\n': return NXTERM_NEWLINE;
    case '\r': op->n = 0; return NXTERM_COLUMN;
    case '\b': op->n = 1; return NXTERM_LEFT;
    case '\t': op->ch = ' '; return NXTERM_PUT;
    default: break;
    }
    if (c < 0x20 || c == 0x7F) return NXTERM_NONE;
    if ((c & 0xC0) == 0x80) return NXTERM_NONE;      /* rest of a UTF-8 character */
    op->ch = c >= 0x80 ? '?' : (char)c;
    return NXTERM_PUT;
}

static nxterm_op_type_t step(nxterm_t *t, uint8_t c, nxterm_op_t *op) {
    if (c == 0x1B) {                    /* always starts over (also ends a string: ESC \) */
        t->state = ST_ESC;
        return NXTERM_NONE;
    }
    if (t->state == ST_TEXT) return text_op(c, op);

    if (t->state == ST_STRING) {        /* title and other strings: end at BEL */
        if (c == 0x07 || c == '\n' || ++t->count >= NXTERM_STRING_MAX) t->state = ST_TEXT;
        return c == '\n' ? NXTERM_NEWLINE : NXTERM_NONE;
    }
    if (c < 0x20 || c == 0x7F) {        /* broken off: the control byte still counts */
        t->state = ST_TEXT;
        return text_op(c, op);
    }

    switch (t->state) {
    case ST_ESC:
        t->count = 0;
        if (c == '[') {
            t->state = ST_CSI;
            t->bad = 0;
            t->nparam = 0;
            t->param = -1;
        } else if (c == ']' || c == 'P' || c == '^' || c == '_' || c == 'X') {
            t->state = ST_STRING;
        } else if (c >= 0x20 && c <= 0x2F) {
            t->state = ST_ESC_MORE;     /* ESC ( B and the like */
        } else {
            t->state = ST_TEXT;
        }
        return NXTERM_NONE;
    case ST_ESC_MORE:
        if (c > 0x2F || ++t->count >= NXTERM_CSI_MAX) t->state = ST_TEXT;
        return NXTERM_NONE;
    default:                            /* ST_CSI */
        if (c >= 0x40 && c <= 0x7E) {
            t->state = ST_TEXT;
            return csi_op(t, c, op);
        }
        if (c >= 0x80 || ++t->count >= NXTERM_CSI_MAX) { t->state = ST_TEXT; return NXTERM_NONE; }
        if (c >= '0' && c <= '9') {
            if (t->nparam == 0) {
                if (t->param < 0) t->param = 0;
                t->param = t->param * 10 + (c - '0');
                if (t->param > NXTERM_PARAM_MAX) t->param = NXTERM_PARAM_MAX;
            }
        } else if (c == ';') {
            if (t->nparam < 255) t->nparam++;
        } else {
            t->bad = 1;                 /* ESC [ ? 25 h and the like */
        }
        return NXTERM_NONE;
    }
}

nxterm_op_type_t nxterm_feed(nxterm_t *t, uint8_t byte, nxterm_op_t *op) {
    if (!t || !op) return NXTERM_NONE;
    op->n = 0;
    op->ch = '\0';
    op->type = step(t, byte, op);
    return op->type;
}

int nxterm_line_apply(char *text, int cap, int *len, int *col, const nxterm_op_t *op) {
    if (!text || cap < 2 || !len || !col || !op) return 1;
    /* Never trust the caller's numbers with memory */
    if (*len < 0) *len = 0;
    if (*len > cap - 1) *len = cap - 1;
    if (*col < 0) *col = 0;
    if (*col > *len) *col = *len;

    switch (op->type) {
    case NXTERM_PUT:
        if (*col >= cap - 1) return 1;
        text[*col] = op->ch;
        if (*col == *len) (*len)++;
        (*col)++;
        break;
    case NXTERM_LEFT:
        *col = op->n >= *col ? 0 : *col - (op->n > 0 ? op->n : 0);
        break;
    case NXTERM_RIGHT:
        *col = op->n >= *len - *col ? *len : *col + (op->n > 0 ? op->n : 0);
        break;
    case NXTERM_COLUMN:
        *col = op->n < 0 ? 0 : op->n > *len ? *len : op->n;
        break;
    case NXTERM_ERASE_END:
        *len = *col;
        break;
    case NXTERM_ERASE_START:
        for (int i = 0; i <= *col && i < *len; i++) text[i] = ' ';
        break;
    case NXTERM_ERASE_LINE:
        for (int i = 0; i < *col; i++) text[i] = ' ';
        *len = *col;
        break;
    case NXTERM_NONE:
        break;
    default:
        return 1;                       /* NEWLINE, CLEAR */
    }
    text[*len] = '\0';
    return 0;
}

int nxterm_key(uint8_t scancode, char out[NXTERM_KEY_MAX]) {
    char final;
    if (!out) return 0;
    switch (scancode) {
    case 0x48: final = 'A'; break;      /* Up */
    case 0x50: final = 'B'; break;      /* Down */
    case 0x4D: final = 'C'; break;      /* Right */
    case 0x4B: final = 'D'; break;      /* Left */
    case 0x47: final = 'H'; break;      /* Home */
    case 0x4F: final = 'F'; break;      /* End */
    case 0x53:                          /* Delete */
        out[0] = '\x1b'; out[1] = '['; out[2] = '3'; out[3] = '~';
        return 4;
    default: return 0;
    }
    out[0] = '\x1b';
    out[1] = '[';
    out[2] = final;
    return 3;
}

uint32_t nxterm_paste(const char *text, uint32_t bytes, char *out, uint32_t cap, int *cut) {
    if (cut) *cut = 0;
    if (!text || !out) return 0;
    while (bytes > 0 && (text[bytes - 1] == '\n' || text[bytes - 1] == '\r')) bytes--;
    uint32_t n = 0;
    for (uint32_t i = 0; i < bytes; ) {
        uint8_t c = (uint8_t)text[i];
        uint32_t len = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        if (len > bytes - i) break;                             /* half a character: not UTF-8 */
        uint32_t whole = 1;
        while (whole < len && ((uint8_t)text[i + whole] & 0xC0u) == 0x80u) whole++;
        if (whole < len) { i += whole; continue; }              /* broken: never let a byte hide in it */
        if (c == '\r' && i + 1 < bytes && text[i + 1] == '\n') { i++; continue; }     /* CRLF: one line end */
        int space = c == '\n' || c == '\r' || c == '\t';
        int control = !space && (c < 0x20 || c == 0x7F || (c == 0xC2 && (uint8_t)text[i + 1] < 0xA0));
        if (!control) {
            if (len > cap - n) { if (cut) *cut = 1; break; }
            if (space) out[n++] = ' ';
            else for (uint32_t k = 0; k < len; k++) out[n++] = text[i + k];
        }
        i += len;
    }
    return n;
}
