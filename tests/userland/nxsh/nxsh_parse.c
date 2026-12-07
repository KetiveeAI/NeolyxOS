/*
 * NeolyxOS shell (nxsh) - command line parser. See nxsh_parse.h.
 *
 * Every input byte is treated as hostile: the whole line is checked for
 * length, UTF-8 and control characters before any word is built, every write
 * into the word buffer is bounds-checked, and every error stops the parse
 * with a code and the byte offset where it happened.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxsh_parse.h"

/* ============ Character classes ============ */

static int is_blank(char c) { return c == ' ' || c == '\t'; }

static int is_name_start(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static int is_name_char(char c) {
    return is_name_start(c) || (c >= '0' && c <= '9');
}

/* Characters that end an unquoted word. */
static int is_meta(char c) {
    return is_blank(c) || c == '|' || c == '<' || c == '>' || c == ';' ||
           c == '&' || c == '(' || c == ')' || c == '`';
}

/* ============ UTF-8 ============ */

/* Offset of the first invalid byte, or len when the text is valid. */
static size_t utf8_bad_offset(const unsigned char *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char c = s[i];
        if (c < 0x80) { i++; continue; }

        size_t need;
        uint32_t cp;
        uint32_t min;
        if (c >= 0xC2 && c <= 0xDF)      { need = 1; cp = c & 0x1Fu; min = 0x80; }
        else if (c >= 0xE0 && c <= 0xEF) { need = 2; cp = c & 0x0Fu; min = 0x800; }
        else if (c >= 0xF0 && c <= 0xF4) { need = 3; cp = c & 0x07u; min = 0x10000; }
        else return i;                   /* continuation byte, C0/C1, F5..FF */

        if (len - i <= need) return i;   /* truncated sequence */
        for (size_t k = 1; k <= need; k++) {
            unsigned char cc = s[i + k];
            if ((cc & 0xC0u) != 0x80u) return i;
            cp = (cp << 6) | (cc & 0x3Fu);
        }
        if (cp < min) return i;                        /* overlong */
        if (cp >= 0xD800u && cp <= 0xDFFFu) return i;  /* surrogate */
        if (cp > 0x10FFFFu) return i;
        i += need + 1;
    }
    return len;
}

int nxsh_utf8_valid(const char *s, size_t len) {
    if (!s) return len == 0;
    return utf8_bad_offset((const unsigned char *)s, len) == len;
}

int nxsh_name_valid(const char *name, size_t len) {
    if (!name || len == 0 || len > NXSH_NAME_MAX) return 0;
    if (!is_name_start(name[0])) return 0;
    for (size_t i = 1; i < len; i++)
        if (!is_name_char(name[i])) return 0;
    return 1;
}

/* ============ Parser state ============ */

typedef struct {
    const char      *s;
    size_t           len;
    size_t           i;
    nxsh_lookup_fn   lookup;
    void            *ctx;
    nxsh_pipeline_t *out;
} ps_t;

/* One word being built in out->words. */
typedef struct {
    char  *start;
    size_t length;
    int    quoted;      /* any quote or escape seen: keep even when empty */
    int    expanded;    /* an expansion contributed */
} word_t;

static int put(ps_t *p, word_t *w, char c) {
    nxsh_pipeline_t *o = p->out;
    /* Keep one byte for the terminating NUL. */
    if (o->words_used + 1 >= NXSH_WORDBUF_MAX) return NXSH_E_EXPAND;
    o->words[o->words_used++] = c;
    w->length++;
    return NXSH_OK;
}

static int put_n(ps_t *p, word_t *w, const char *v, size_t n) {
    for (size_t k = 0; k < n; k++) {
        int rc = put(p, w, v[k]);
        if (rc != NXSH_OK) return rc;
    }
    return NXSH_OK;
}

static int lookup_put(ps_t *p, word_t *w, const char *name, size_t n) {
    w->expanded = 1;
    if (!p->lookup) return NXSH_OK;
    const char *v = p->lookup(p->ctx, name, n);
    if (!v) return NXSH_OK;
    /* Bound the walk: a value can never be longer than the buffer. */
    size_t vl = 0;
    while (vl < NXSH_WORDBUF_MAX && v[vl]) vl++;
    if (vl >= NXSH_WORDBUF_MAX) return NXSH_E_EXPAND;
    return put_n(p, w, v, vl);
}

/*
 * At p->s[p->i] == '$'. Expands $NAME, ${NAME} or $?; a "$" not followed by
 * one of those is a literal "$". "$(" is refused.
 */
static int expand(ps_t *p, word_t *w) {
    size_t j = p->i + 1;
    if (j < p->len && p->s[j] == '(') { p->out->err_pos = p->i; return NXSH_E_UNSUPPORTED; }
    if (j < p->len && p->s[j] == '?') {
        p->i = j + 1;
        return lookup_put(p, w, "?", 1);
    }
    if (j < p->len && p->s[j] == '{') {
        size_t k = j + 1;
        while (k < p->len && p->s[k] != '}') k++;
        if (k >= p->len) { p->out->err_pos = p->i; return NXSH_E_VARNAME; }
        const char *name = p->s + j + 1;
        size_t n = k - (j + 1);
        if (!(n == 1 && name[0] == '?') && !nxsh_name_valid(name, n)) {
            p->out->err_pos = p->i;
            return NXSH_E_VARNAME;
        }
        p->i = k + 1;
        return lookup_put(p, w, name, n);
    }
    if (j < p->len && is_name_start(p->s[j])) {
        size_t k = j;
        while (k < p->len && is_name_char(p->s[k])) k++;
        if (k - j > NXSH_NAME_MAX) { p->out->err_pos = p->i; return NXSH_E_VARNAME; }
        p->i = k;
        return lookup_put(p, w, p->s + j, k - j);
    }
    p->i = j;
    return put(p, w, '$');
}

/*
 * Read one word starting at p->i (which is not blank and not a metachar).
 * The finished word is NUL-terminated in out->words.
 */
static int read_word(ps_t *p, word_t *w) {
    nxsh_pipeline_t *o = p->out;
    w->start = o->words + o->words_used;
    w->length = 0;
    w->quoted = 0;
    w->expanded = 0;

    while (p->i < p->len) {
        char c = p->s[p->i];
        int rc;

        if (is_meta(c)) break;

        if (c == '\'') {
            size_t open = p->i;
            w->quoted = 1;
            p->i++;
            while (p->i < p->len && p->s[p->i] != '\'') {
                rc = put(p, w, p->s[p->i]);
                if (rc != NXSH_OK) { o->err_pos = p->i; return rc; }
                p->i++;
            }
            if (p->i >= p->len) { o->err_pos = open; return NXSH_E_QUOTE; }
            p->i++;                         /* closing quote */
            continue;
        }

        if (c == '"') {
            size_t open = p->i;
            w->quoted = 1;
            p->i++;
            for (;;) {
                if (p->i >= p->len) { o->err_pos = open; return NXSH_E_QUOTE; }
                char d = p->s[p->i];
                if (d == '"') { p->i++; break; }
                if (d == '\\' && p->i + 1 < p->len) {
                    char e = p->s[p->i + 1];
                    if (e == '"' || e == '\\' || e == '$' || e == '`') {
                        rc = put(p, w, e);
                        if (rc != NXSH_OK) { o->err_pos = p->i; return rc; }
                        p->i += 2;
                        continue;
                    }
                }
                if (d == '`') { o->err_pos = p->i; return NXSH_E_UNSUPPORTED; }
                if (d == '$') {
                    rc = expand(p, w);
                    if (rc != NXSH_OK) { if (rc == NXSH_E_EXPAND) o->err_pos = p->i; return rc; }
                    continue;
                }
                rc = put(p, w, d);
                if (rc != NXSH_OK) { o->err_pos = p->i; return rc; }
                p->i++;
            }
            continue;
        }

        if (c == '\\') {
            if (p->i + 1 >= p->len) { o->err_pos = p->i; return NXSH_E_ESCAPE; }
            w->quoted = 1;
            rc = put(p, w, p->s[p->i + 1]);
            if (rc != NXSH_OK) { o->err_pos = p->i; return rc; }
            p->i += 2;
            continue;
        }

        if (c == '$') {
            rc = expand(p, w);
            if (rc != NXSH_OK) { if (rc == NXSH_E_EXPAND) o->err_pos = p->i; return rc; }
            continue;
        }

        rc = put(p, w, c);
        if (rc != NXSH_OK) { o->err_pos = p->i; return rc; }
        p->i++;
    }

    if (o->words_used >= NXSH_WORDBUF_MAX) { o->err_pos = p->i; return NXSH_E_EXPAND; }
    o->words[o->words_used++] = '\0';
    return NXSH_OK;
}

static void skip_blanks(ps_t *p) {
    while (p->i < p->len && is_blank(p->s[p->i])) p->i++;
}

/* Read the path after a redirection operator that started at byte op. */
static int read_target(ps_t *p, size_t op, char **dst) {
    skip_blanks(p);
    if (p->i >= p->len || is_meta(p->s[p->i]) || p->s[p->i] == '#') {
        p->out->err_pos = op;
        return NXSH_E_SYNTAX;
    }
    word_t w;
    int rc = read_word(p, &w);
    if (rc != NXSH_OK) return rc;
    if (w.length == 0 && !w.quoted) {     /* "> $UNSET": no file name */
        p->out->err_pos = op;
        return NXSH_E_SYNTAX;
    }
    if (w.length == 0) {                  /* > "" */
        p->out->err_pos = op;
        return NXSH_E_SYNTAX;
    }
    *dst = w.start;
    return NXSH_OK;
}

static void cmd_clear(nxsh_cmd_t *c) {
    for (int k = 0; k <= NXSH_ARGS_MAX; k++) c->argv[k] = 0;
    c->argc = 0;
    c->in_path = 0;
    c->out_path = 0;
    c->out_append = 0;
    c->err_path = 0;
    c->err_append = 0;
    c->err_to_out = 0;
}

/* ============ Entry point ============ */

int nxsh_parse(const char *line, size_t len, nxsh_lookup_fn lookup, void *ctx,
               nxsh_pipeline_t *out) {
    if (!out) return NXSH_E_ARG;
    out->ncmd = 0;
    out->err_pos = 0;
    out->words_used = 0;
    if (!line && len) return NXSH_E_ARG;

    /* A final newline is not part of the command. */
    if (len && line[len - 1] == '\n') len--;
    if (len && line[len - 1] == '\r') len--;

    if (len > NXSH_LINE_MAX) { out->err_pos = NXSH_LINE_MAX; return NXSH_E_TOO_LONG; }

    size_t bad = utf8_bad_offset((const unsigned char *)line, len);
    if (bad != len) { out->err_pos = bad; return NXSH_E_UTF8; }
    for (size_t k = 0; k < len; k++) {
        unsigned char c = (unsigned char)line[k];
        if ((c < 0x20 && c != '\t') || c == 0x7F) { out->err_pos = k; return NXSH_E_CTRL; }
    }

    ps_t p = { line, len, 0, lookup, ctx, out };
    nxsh_cmd_t *cur = &out->cmd[0];
    cmd_clear(cur);
    int has_redirect = 0;     /* current command has a redirection */
    size_t cmd_start = 0;     /* where the current command started */
    int rc;

    for (;;) {
        skip_blanks(&p);
        if (p.i >= len) break;
        char c = line[p.i];
        char n = (p.i + 1 < len) ? line[p.i + 1] : '\0';

        if (c == '#') break;                              /* comment */

        if (c == '|') {
            if (n == '|') { out->err_pos = p.i; return NXSH_E_UNSUPPORTED; }
            if (cur->argc == 0) { out->err_pos = p.i; return NXSH_E_SYNTAX; }
            if (out->ncmd + 1 >= NXSH_CMDS_MAX) { out->err_pos = p.i; return NXSH_E_TOO_MANY_CMDS; }
            out->ncmd++;
            cur = &out->cmd[out->ncmd];
            cmd_clear(cur);
            has_redirect = 0;
            p.i++;
            skip_blanks(&p);
            cmd_start = p.i;
            if (p.i >= len || line[p.i] == '#') { out->err_pos = p.i; return NXSH_E_SYNTAX; }
            continue;
        }

        if (c == ';' || c == '&' || c == '(' || c == ')' || c == '`') {
            out->err_pos = p.i;
            return NXSH_E_UNSUPPORTED;
        }

        if (c == '<') {
            if (n == '<' || n == '>' || n == '&') { out->err_pos = p.i; return NXSH_E_UNSUPPORTED; }
            size_t op = p.i++;
            if ((rc = read_target(&p, op, &cur->in_path)) != NXSH_OK) return rc;
            has_redirect = 1;
            continue;
        }

        if (c == '>') {
            int append = (n == '>');
            size_t op = p.i;
            p.i += append ? 2 : 1;
            if (p.i < len && (line[p.i] == '>' || line[p.i] == '&' || line[p.i] == '|')) {
                out->err_pos = p.i;
                return NXSH_E_UNSUPPORTED;
            }
            if ((rc = read_target(&p, op, &cur->out_path)) != NXSH_OK) return rc;
            cur->out_append = append;
            has_redirect = 1;
            continue;
        }

        if (c == '2' && n == '>') {
            size_t at = p.i;
            p.i += 2;
            if (p.i < len && line[p.i] == '&') {
                /* Only "2>&1", followed by a blank, a metachar or the end. */
                if (p.i + 1 < len && line[p.i + 1] == '1' &&
                    (p.i + 2 >= len || is_meta(line[p.i + 2]) || line[p.i + 2] == '#')) {
                    cur->err_to_out = 1;
                    cur->err_path = 0;
                    cur->err_append = 0;
                    p.i += 2;
                    has_redirect = 1;
                    continue;
                }
                out->err_pos = at;
                return NXSH_E_UNSUPPORTED;
            }
            int append = (p.i < len && line[p.i] == '>');
            if (append) p.i++;
            if (p.i < len && (line[p.i] == '>' || line[p.i] == '&' || line[p.i] == '|')) {
                out->err_pos = p.i;
                return NXSH_E_UNSUPPORTED;
            }
            if ((rc = read_target(&p, at, &cur->err_path)) != NXSH_OK) return rc;
            cur->err_append = append;
            cur->err_to_out = 0;
            has_redirect = 1;
            continue;
        }

        /* An ordinary word. */
        size_t at = p.i;
        word_t w;
        if ((rc = read_word(&p, &w)) != NXSH_OK) return rc;
        if (w.length == 0 && !w.quoted && w.expanded) {
            /* Unquoted expansion of nothing: no argument (POSIX). The NUL
             * stays in the buffer; that costs one byte. */
            continue;
        }
        if (cur->argc >= NXSH_ARGS_MAX) { out->err_pos = at; return NXSH_E_TOO_MANY_ARGS; }
        cur->argv[cur->argc++] = w.start;
        cur->argv[cur->argc] = 0;
    }

    if (out->ncmd == 0 && cur->argc == 0) {
        if (has_redirect) { out->err_pos = 0; return NXSH_E_SYNTAX; }
        return NXSH_EMPTY;
    }
    if (cur->argc == 0) { out->err_pos = cmd_start; return NXSH_E_SYNTAX; }
    out->ncmd++;
    return NXSH_OK;
}

const char *nxsh_strerror(int rc) {
    switch (rc) {
    case NXSH_OK:              return "ok";
    case NXSH_EMPTY:           return "empty line";
    case NXSH_E_ARG:           return "bad argument";
    case NXSH_E_TOO_LONG:      return "line too long (1024 bytes at most)";
    case NXSH_E_UTF8:          return "invalid UTF-8 in the line";
    case NXSH_E_CTRL:          return "control character in the line";
    case NXSH_E_QUOTE:         return "unterminated quote";
    case NXSH_E_ESCAPE:        return "\\ at the end of the line";
    case NXSH_E_SYNTAX:        return "syntax error: missing command or file name";
    case NXSH_E_UNSUPPORTED:   return "not supported: ; & && || ` $( ( ) << >& are not part of nxsh";
    case NXSH_E_TOO_MANY_ARGS: return "too many arguments (64 at most)";
    case NXSH_E_TOO_MANY_CMDS: return "pipeline too long (8 commands at most)";
    case NXSH_E_EXPAND:        return "command too long after expanding variables";
    case NXSH_E_VARNAME:       return "bad variable name";
    default:                   return "unknown error";
    }
}
