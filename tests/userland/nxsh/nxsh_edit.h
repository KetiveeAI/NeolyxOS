/*
 * NeolyxOS shell (nxsh) - line editor and session history
 *
 * Turns key bytes read from a terminal in raw mode into one edited command
 * line. Pure C over caller storage: no allocation, no syscalls, no global
 * state. The caller feeds bytes one at a time and gives an output function;
 * the same file is built into /bin/nxsh and into the host tests
 * tests/host/nxsh_edit_test.c.
 *
 * Keys:
 *   Left Right Home End      move the cursor      (ESC [ D/C/H/F, ESC O .., ESC [ 1~ 4~ 7~ 8~)
 *   Up Down                  older / newer line   (ESC [ A/B)
 *   Backspace Delete         erase before / under the cursor (0x7F 0x08 / ESC [ 3~)
 *   Ctrl-A Ctrl-E            start / end of the line
 *   Ctrl-U                   erase the whole line
 *   Ctrl-L                   clear the screen, keep the line
 *   Ctrl-C                   give the line up
 *   Ctrl-D                   end of input on an empty line, else Delete
 *   Tab                      a space (there is no completion yet)
 * Unknown or malformed sequences are dropped, never inserted. A sequence or
 * a UTF-8 character may be split over any number of calls.
 *
 * The line stays on one row: when it is wider than the terminal, the part
 * around the cursor is shown. Output uses only printable text and these
 * sequences: ESC [ n D, ESC [ n C, ESC [ K (and ESC [ H, ESC [ 2 J for
 * Ctrl-L). Movement is relative to the prompt, so output of a program that
 * did not end its last line stays visible in front of the prompt.
 *
 * History is kept in memory for the life of the shell and never written to
 * disk: typed lines can hold passwords. A line that starts with a space is
 * not kept.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXSH_EDIT_H
#define NEOLYX_NXSH_EDIT_H

#include <stddef.h>
#include <stdint.h>

#include "nxsh_parse.h"

#define NXSH_HIST_MAX       64     /* lines kept; the oldest goes first */
#define NXSH_EDIT_COLS_MIN  20
#define NXSH_EDIT_COLS_MAX  200    /* Terminal stores 239 columns per line */
#define NXSH_PROMPT_MAX     512    /* prompt bytes with the NUL */

/* nxsh_edit_feed results */
#define NXSH_EDIT_MORE      0      /* keep feeding */
#define NXSH_EDIT_DONE      1      /* Enter: the line is in buf[0..len) */
#define NXSH_EDIT_EOF       2      /* Ctrl-D on an empty line */
#define NXSH_EDIT_CANCEL    3      /* Ctrl-C */
#define NXSH_EDIT_TOO_LONG  4      /* Enter, but typed bytes did not fit: do not run it */

typedef struct {
    char     line[NXSH_HIST_MAX][NXSH_LINE_MAX + 1];
    uint16_t len[NXSH_HIST_MAX];
    int      head;                 /* slot of the oldest line */
    int      count;
} nxsh_hist_t;

typedef void (*nxsh_edit_out_fn)(void *ctx, const char *s, size_t n);

typedef struct {
    char    buf[NXSH_LINE_MAX + 1];  /* the line; NUL-terminated */
    size_t  len, cur;                /* bytes; cur is on a character boundary */
    int     too_long;                /* bytes were refused since the line was last empty */

    char    prompt[NXSH_PROMPT_MAX];
    int     prompt_cols;             /* columns of the shown prompt */
    int     cols;                    /* usable columns */
    size_t  view;                    /* first shown character (index, not byte) */
    int     shown;                   /* cursor column counted from the prompt's start */

    int     esc;                     /* key sequence state */
    int     esc_num, esc_len;
    char    u8[4];                   /* UTF-8 character being received */
    int     u8_have, u8_need;

    const nxsh_hist_t *hist;         /* may be NULL */
    int     hist_pos;                /* 0 = the new line, 1 = newest entry, ... */
    char    draft[NXSH_LINE_MAX + 1];
    size_t  draft_len;

    nxsh_edit_out_fn out;
    void   *ctx;
} nxsh_edit_t;

/** Empty the history. */
void nxsh_hist_init(nxsh_hist_t *h);

/** Overwrite every stored byte, then empty it (the shell is ending). */
void nxsh_hist_wipe(nxsh_hist_t *h);

/**
 * Remember a line. Blank lines, lines that start with a space, lines over
 * NXSH_LINE_MAX bytes and a repeat of the newest line are not kept.
 * @return 1 when it was stored, 0 when not
 */
int nxsh_hist_add(nxsh_hist_t *h, const char *line, size_t len);

/** The n-th newest line (1 = newest), or NULL. *len receives its length. */
const char *nxsh_hist_get(const nxsh_hist_t *h, int n, size_t *len);

/**
 * Start a new line: shows the prompt and an empty line.
 * @param cols  terminal width; clamped to NXSH_EDIT_COLS_MIN..MAX
 * @return 0, or -1 when e, prompt or out is NULL
 */
int nxsh_edit_begin(nxsh_edit_t *e, const nxsh_hist_t *h, const char *prompt,
                    int cols, nxsh_edit_out_fn out, void *ctx);

/** The terminal's width changed: redraw if that matters. */
void nxsh_edit_resize(nxsh_edit_t *e, int cols);

/** One byte from the terminal. @return NXSH_EDIT_* */
int nxsh_edit_feed(nxsh_edit_t *e, unsigned char byte);

#endif /* NEOLYX_NXSH_EDIT_H */
