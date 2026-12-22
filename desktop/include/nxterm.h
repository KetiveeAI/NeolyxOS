/*
 * NeolyxOS Terminal - output and key translation (pure, no drawing)
 *
 * Program output is untrusted input. nxterm_feed() reads it one byte at a
 * time and returns at most one operation per byte; nxterm_line_apply() does
 * the operations that stay on the current line, inside the caller's buffer.
 * No allocation, no global state, no syscalls: shell_view.c and the host
 * test tests/host/nxterm_test.c use the same code.
 *
 * The Terminal keeps logical lines, not a screen grid, so it understands
 * the sequences that edit the current line and clearing the screen:
 *   BS, CR, LF, TAB
 *   ESC [ n C   ESC [ n D   ESC [ n G      right, left, to column n
 *   ESC [ K  (0 1 2)                       erase in the line
 *   ESC [ H                                start of the line
 *   ESC [ J  (0)                           as ESC [ K
 *   ESC [ 2 J   ESC [ 3 J                  clear the tab
 * Everything else (colours, titles, other movement) is recognised as a
 * sequence and skipped. Sequences may be split over any number of reads.
 * A sequence that is too long, or broken off by a control byte, is dropped
 * and normal text continues.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXTERM_H
#define NEOLYX_NXTERM_H

#include <stdint.h>

typedef enum {
    NXTERM_NONE = 0,
    NXTERM_PUT,            /* show ch at the cursor (replacing what is there) */
    NXTERM_NEWLINE,
    NXTERM_LEFT,           /* n columns */
    NXTERM_RIGHT,          /* n columns, never past the text */
    NXTERM_COLUMN,         /* to column n (0-based), never past the text */
    NXTERM_ERASE_END,      /* from the cursor to the end */
    NXTERM_ERASE_START,    /* from the start up to and with the cursor */
    NXTERM_ERASE_LINE,     /* all of it; the cursor stays */
    NXTERM_CLEAR           /* the whole tab */
} nxterm_op_type_t;

typedef struct {
    nxterm_op_type_t type;
    int              n;
    char             ch;
} nxterm_op_t;

#define NXTERM_PARAM_MAX   9999    /* larger numbers count as this */
#define NXTERM_CSI_MAX     32      /* bytes in one ESC [ sequence */
#define NXTERM_STRING_MAX  512     /* bytes in one ESC ] ... string */
#define NXTERM_KEY_MAX     4       /* bytes nxterm_key writes at most */

/* Zero-filled is the start state. */
typedef struct {
    uint8_t  state;
    uint8_t  bad;          /* private or odd form: skip to its end */
    uint8_t  nparam;       /* parameters finished with ';' */
    uint16_t count;        /* bytes in this sequence */
    int      param;        /* first parameter, -1 when absent */
} nxterm_t;

/**
 * One byte of output. Non-ASCII characters give one '?' each.
 * @return the operation type, also in op->type
 */
nxterm_op_type_t nxterm_feed(nxterm_t *t, uint8_t byte, nxterm_op_t *op);

/**
 * Apply an operation to the current line.
 * @param text  the line, cap bytes including the NUL
 * @param len   its length (0..cap-1)
 * @param col   the cursor (0..*len)
 * @return 0 when done; 1 when op is not a line operation, or it is a
 *         NXTERM_PUT and the line is full: the caller starts a new line
 */
int nxterm_line_apply(char *text, int cap, int *len, int *col, const nxterm_op_t *op);

/**
 * The bytes for an editing key (set-1 scancode): arrows, Home, End, Delete.
 * @return bytes written to out, 0 when the scancode is another key
 */
int nxterm_key(uint8_t scancode, char out[NXTERM_KEY_MAX]);

/**
 * Make clipboard text safe to type into a shell. Pasting must never run a
 * command or send a key sequence: each line end (CR, LF, CRLF) and tab
 * becomes one space, line ends at the end are dropped, and control
 * characters (C0, DEL, C1) are removed.
 * @param text  valid UTF-8, bytes long, not NUL-terminated
 * @param cut   set to 1 when the text did not fit, else 0 (may be NULL)
 * @return bytes written to out (0..cap); whole UTF-8 characters only
 */
uint32_t nxterm_paste(const char *text, uint32_t bytes, char *out, uint32_t cap, int *cut);

#endif /* NEOLYX_NXTERM_H */
