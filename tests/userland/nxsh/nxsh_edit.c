/*
 * NeolyxOS shell (nxsh) - line editor and session history. See nxsh_edit.h.
 *
 * buf always holds valid UTF-8 and cur always sits on a character boundary:
 * bytes enter only through insert(), which gets whole checked characters,
 * and lines from the history went through the same path.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <string.h>

#include "nxsh_edit.h"

enum { ESC_NONE = 0, ESC_START, ESC_CSI, ESC_CSI_BAD, ESC_SS3 };

#define ESC_SEQ_MAX 16      /* bytes after ESC [ before the sequence is given up */

/* ============ History ============ */

void nxsh_hist_init(nxsh_hist_t *h) {
    if (!h) return;
    h->head = 0;
    h->count = 0;
}

void nxsh_hist_wipe(nxsh_hist_t *h) {
    if (!h) return;
    volatile char *p = (volatile char *)h->line;    /* volatile: not optimised away */
    for (size_t i = 0; i < sizeof(h->line); i++) p[i] = 0;
    nxsh_hist_init(h);
}

const char *nxsh_hist_get(const nxsh_hist_t *h, int n, size_t *len) {
    if (!h || n < 1 || n > h->count) return NULL;
    int slot = (h->head + h->count - n) % NXSH_HIST_MAX;
    if (len) *len = h->len[slot];
    return h->line[slot];
}

int nxsh_hist_add(nxsh_hist_t *h, const char *line, size_t len) {
    if (!h || !line || len == 0 || len > NXSH_LINE_MAX) return 0;
    if (line[0] == ' ') return 0;           /* the user asked not to keep it */
    size_t nl = 0;
    const char *newest = nxsh_hist_get(h, 1, &nl);
    if (newest && nl == len && memcmp(newest, line, len) == 0) return 0;

    int slot;
    if (h->count < NXSH_HIST_MAX) {
        slot = (h->head + h->count) % NXSH_HIST_MAX;
        h->count++;
    } else {
        slot = h->head;
        h->head = (h->head + 1) % NXSH_HIST_MAX;
    }
    memcpy(h->line[slot], line, len);
    h->line[slot][len] = '\0';
    h->len[slot] = (uint16_t)len;
    return 1;
}

/* ============ Characters ============ */

static int is_cont(char c) { return ((unsigned char)c & 0xC0u) == 0x80u; }

/* Characters in s[0..n) */
static size_t char_count(const char *s, size_t n) {
    size_t c = 0;
    for (size_t i = 0; i < n; i++) if (!is_cont(s[i])) c++;
    return c;
}

/* Byte offset of character number idx, or n when there are fewer */
static size_t char_offset(const char *s, size_t n, size_t idx) {
    size_t i = 0;
    while (i < n && idx > 0) {
        i++;
        while (i < n && is_cont(s[i])) i++;
        idx--;
    }
    return i;
}

static size_t prev_char(const nxsh_edit_t *e, size_t at) {
    if (at == 0) return 0;
    at--;
    while (at > 0 && is_cont(e->buf[at])) at--;
    return at;
}

static size_t next_char(const nxsh_edit_t *e, size_t at) {
    if (at >= e->len) return e->len;
    at++;
    while (at < e->len && is_cont(e->buf[at])) at++;
    return at;
}

/* ============ Drawing ============ */

static void emit(nxsh_edit_t *e, const char *s, size_t n) {
    if (n) e->out(e->ctx, s, n);
}

/* Append "ESC [ n <final>" to o; nothing when n is 0. o has room for 12. */
static size_t put_move(char *o, int n, char final) {
    char d[8];
    int k = 0;
    size_t w = 0;
    if (n <= 0) return 0;
    while (n > 0 && k < (int)sizeof(d)) { d[k++] = (char)('0' + n % 10); n /= 10; }
    o[w++] = '\x1b';
    o[w++] = '[';
    while (k > 0) o[w++] = d[--k];
    o[w++] = final;
    return w;
}

/* Columns for the text; one more is kept free for the cursor at the end. */
static size_t text_cols(const nxsh_edit_t *e) {
    return (size_t)(e->cols - e->prompt_cols - 1);
}

/* Slide the shown part so the cursor is inside it and no room is wasted. */
static void fix_view(nxsh_edit_t *e) {
    size_t w = text_cols(e);
    size_t ci = char_count(e->buf, e->cur);
    size_t total = char_count(e->buf, e->len);
    if (total <= w) e->view = 0;
    else if (e->view > total - w) e->view = total - w;
    if (ci < e->view) e->view = ci;
    if (ci > e->view + w) e->view = ci - w;
}

/* Redraw prompt and line. */
static void redraw(nxsh_edit_t *e) {
    /* prompt (at most cols/2 characters) + text (at most cols), up to 4
     * bytes each, + three sequences: well under this */
    char o[NXSH_EDIT_COLS_MAX * 8 + 64];
    size_t n = 0;
    fix_view(e);
    size_t w = text_cols(e);
    size_t from = char_offset(e->buf, e->len, e->view);
    size_t to = from + char_offset(e->buf + from, e->len - from, w);
    size_t plen = strlen(e->prompt);
    if (plen + (to - from) + 40 > sizeof(o)) return;    /* cannot happen; never overflow */

    n += put_move(o + n, e->shown, 'D');
    memcpy(o + n, e->prompt, plen);
    n += plen;
    memcpy(o + n, e->buf + from, to - from);
    n += to - from;
    memcpy(o + n, "\x1b[K", 3);
    n += 3;
    size_t end = char_count(e->buf + from, to - from);
    size_t at = char_count(e->buf, e->cur) - e->view;
    n += put_move(o + n, (int)(end - at), 'D');
    e->shown = e->prompt_cols + (int)at;
    emit(e, o, n);
}

/* The cursor moved: a short sequence when nothing has to scroll. */
static void moved(nxsh_edit_t *e) {
    size_t view = e->view;
    fix_view(e);
    if (e->view != view) { redraw(e); return; }
    int col = e->prompt_cols + (int)(char_count(e->buf, e->cur) - e->view);
    char o[16];
    size_t n = col < e->shown ? put_move(o, e->shown - col, 'D')
                              : put_move(o, col - e->shown, 'C');
    e->shown = col;
    emit(e, o, n);
}

/* ============ Editing ============ */

static void insert(nxsh_edit_t *e, const char *s, size_t n) {
    if (e->len + n > NXSH_LINE_MAX) { e->too_long = 1; return; }
    int at_end = e->cur == e->len;
    memmove(e->buf + e->cur + n, e->buf + e->cur, e->len - e->cur);
    memcpy(e->buf + e->cur, s, n);
    e->len += n;
    e->cur += n;
    e->buf[e->len] = '\0';
    if (at_end) {
        size_t ci = char_count(e->buf, e->len);
        if (ci <= e->view + text_cols(e)) {      /* it fits: just show it */
            e->shown++;
            emit(e, s, n);
            return;
        }
    }
    redraw(e);
}

/* Remove buf[from..to) and put the cursor at from. */
static void erase(nxsh_edit_t *e, size_t from, size_t to) {
    if (from >= to || to > e->len) return;
    memmove(e->buf + from, e->buf + to, e->len - to);
    e->len -= to - from;
    e->cur = from;
    e->buf[e->len] = '\0';
    if (e->len == 0) e->too_long = 0;
    redraw(e);
}

static void set_line(nxsh_edit_t *e, const char *s, size_t n) {
    if (n > NXSH_LINE_MAX) n = 0;
    memcpy(e->buf, s, n);
    e->buf[n] = '\0';
    e->len = e->cur = n;
    e->view = 0;
    e->too_long = 0;
    redraw(e);
}

static void history_step(nxsh_edit_t *e, int older) {
    if (older) {
        size_t n = 0;
        const char *s = nxsh_hist_get(e->hist, e->hist_pos + 1, &n);
        if (!s) return;
        if (e->hist_pos == 0) {
            memcpy(e->draft, e->buf, e->len);
            e->draft_len = e->len;
        }
        e->hist_pos++;
        set_line(e, s, n);
    } else if (e->hist_pos > 0) {
        e->hist_pos--;
        size_t n = e->draft_len;
        const char *s = e->hist_pos ? nxsh_hist_get(e->hist, e->hist_pos, &n) : e->draft;
        if (s) set_line(e, s, n);
    }
}

/* ============ Keys ============ */

static void go(nxsh_edit_t *e, size_t to) {
    if (to == e->cur) return;
    e->cur = to;
    moved(e);
}

/* The final byte of ESC [ ... or ESC O ... */
static void key_sequence(nxsh_edit_t *e, unsigned char final) {
    switch (final) {
    case 'A': history_step(e, 1); break;
    case 'B': history_step(e, 0); break;
    case 'C': go(e, next_char(e, e->cur)); break;
    case 'D': go(e, prev_char(e, e->cur)); break;
    case 'H': go(e, 0); break;
    case 'F': go(e, e->len); break;
    case '~':
        if (e->esc_num == 1 || e->esc_num == 7) go(e, 0);
        else if (e->esc_num == 4 || e->esc_num == 8) go(e, e->len);
        else if (e->esc_num == 3) erase(e, e->cur, next_char(e, e->cur));
        break;
    default: break;
    }
}

/* @return 1 when the byte belonged to a key sequence */
static int feed_escape(nxsh_edit_t *e, unsigned char c) {
    if (c == 0x1B) {                            /* a new sequence starts */
        e->esc = ESC_START;
        e->u8_need = 0;
        return 1;
    }
    if (e->esc == ESC_NONE) return 0;
    if (c < 0x20 || c == 0x7F) {                /* broken off: the control key counts */
        e->esc = ESC_NONE;
        return 0;
    }
    switch (e->esc) {
    case ESC_START:
        e->esc_num = 0;
        e->esc_len = 0;
        if (c == '[') e->esc = ESC_CSI;
        else if (c == 'O') e->esc = ESC_SS3;
        else e->esc = ESC_NONE;                 /* ESC x (Alt+x): no such key here */
        return 1;
    case ESC_SS3:
        e->esc = ESC_NONE;
        if (c != '~') key_sequence(e, c);
        return 1;
    default:                                    /* ESC_CSI, ESC_CSI_BAD */
        if (c >= 0x40 && c <= 0x7E) {
            int bad = e->esc == ESC_CSI_BAD;
            e->esc = ESC_NONE;
            if (!bad) key_sequence(e, c);
            return 1;
        }
        if (++e->esc_len > ESC_SEQ_MAX || c >= 0x80) { e->esc = ESC_NONE; return 1; }
        if (c >= '0' && c <= '9' && e->esc == ESC_CSI) {
            if (e->esc_num < 1000) e->esc_num = e->esc_num * 10 + (c - '0');
        } else {
            e->esc = ESC_CSI_BAD;               /* modifiers and private forms: skip it all */
        }
        return 1;
    }
}

/* Collect a UTF-8 character; insert it once it is whole and valid. */
static void feed_text(nxsh_edit_t *e, unsigned char c) {
    if (c < 0x80) {
        char ch = (char)c;
        e->u8_need = 0;
        insert(e, &ch, 1);
        return;
    }
    if ((c & 0xC0u) == 0x80u) {
        if (e->u8_need == 0) return;            /* stray continuation byte */
        e->u8[e->u8_have++] = (char)c;
        if (e->u8_have < e->u8_need) return;
        size_t n = (size_t)e->u8_need;
        e->u8_need = 0;
        if (nxsh_utf8_valid(e->u8, n)) insert(e, e->u8, n);
        return;
    }
    e->u8_need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
    e->u8[0] = (char)c;
    e->u8_have = 1;
}

int nxsh_edit_feed(nxsh_edit_t *e, unsigned char c) {
    if (!e || !e->out) return NXSH_EDIT_MORE;
    if (feed_escape(e, c)) return NXSH_EDIT_MORE;
    if (c >= 0x20 && c != 0x7F) {
        feed_text(e, c);
        return NXSH_EDIT_MORE;
    }
    e->u8_need = 0;                             /* a control key ends a half character */

    switch (c) {
    case '\r':
    case '\n':
        go(e, e->len);
        emit(e, "\n", 1);
        return e->too_long ? NXSH_EDIT_TOO_LONG : NXSH_EDIT_DONE;
    case 0x03:                                  /* Ctrl-C */
        go(e, e->len);
        emit(e, "^C\n", 3);
        return NXSH_EDIT_CANCEL;
    case 0x04:                                  /* Ctrl-D */
        if (e->len == 0) { emit(e, "\n", 1); return NXSH_EDIT_EOF; }
        erase(e, e->cur, next_char(e, e->cur));
        break;
    case 0x08:
    case 0x7F:
        erase(e, prev_char(e, e->cur), e->cur);
        break;
    case '\t': insert(e, " ", 1); break;
    case 0x01: go(e, 0); break;                 /* Ctrl-A */
    case 0x05: go(e, e->len); break;            /* Ctrl-E */
    case 0x15: erase(e, 0, e->len); break;      /* Ctrl-U */
    case 0x0C:                                  /* Ctrl-L */
        emit(e, "\x1b[H\x1b[2J", 7);
        e->shown = 0;
        redraw(e);
        break;
    default: break;                             /* NUL and the other controls */
    }
    return NXSH_EDIT_MORE;
}

/* ============ Start ============ */

static int clamp_cols(int cols) {
    if (cols < NXSH_EDIT_COLS_MIN) return NXSH_EDIT_COLS_MIN;
    if (cols > NXSH_EDIT_COLS_MAX) return NXSH_EDIT_COLS_MAX;
    return cols;
}

int nxsh_edit_begin(nxsh_edit_t *e, const nxsh_hist_t *h, const char *prompt,
                    int cols, nxsh_edit_out_fn out, void *ctx) {
    if (!e || !prompt || !out) return -1;
    memset(e, 0, sizeof(*e));
    e->hist = h;
    e->out = out;
    e->ctx = ctx;
    e->cols = clamp_cols(cols);

    /* A prompt wider than half the row keeps its end (the folder name) */
    size_t n = strlen(prompt);
    if (n >= sizeof(e->prompt)) { prompt += n - (sizeof(e->prompt) - 1); n = sizeof(e->prompt) - 1; }
    while (n > 0 && is_cont(*prompt)) { prompt++; n--; }
    size_t chars = char_count(prompt, n);
    size_t max = (size_t)e->cols / 2;            /* at least 10 */
    if (chars > max) {
        size_t skip = char_offset(prompt, n, chars - (max - 3));
        memcpy(e->prompt, "...", 3);
        memcpy(e->prompt + 3, prompt + skip, n - skip);
        e->prompt[3 + n - skip] = '\0';
        chars = max;
    } else {
        memcpy(e->prompt, prompt, n);
        e->prompt[n] = '\0';
    }
    e->prompt_cols = (int)chars;
    redraw(e);
    return 0;
}

void nxsh_edit_resize(nxsh_edit_t *e, int cols) {
    if (!e || !e->out) return;
    cols = clamp_cols(cols);
    /* Keep room for the prompt and some text; the prompt is not re-cut */
    if (cols < e->prompt_cols + 10) cols = e->prompt_cols + 10;
    if (cols == e->cols) return;
    e->cols = cols;
    redraw(e);
}
