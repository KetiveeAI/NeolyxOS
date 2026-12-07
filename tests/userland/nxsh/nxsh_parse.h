/*
 * NeolyxOS shell (nxsh) - command line parser
 *
 * Turns one command line into a pipeline: up to NXSH_CMDS_MAX commands joined
 * by "|", each with its arguments and redirections. Pure C over caller
 * storage: no allocation, no syscalls, no global state, so the same file is
 * built into /bin/nxsh (nxlibc) and into the host test
 * tests/host/nxsh_parse_test.c.
 *
 * Grammar (a small, predictable subset of the POSIX shell):
 *   line      := [pipeline] [comment]
 *   pipeline  := command ( "|" command )*
 *   command   := ( word | redirect )+
 *   redirect  := "<" word | ">" word | ">>" word | "2>" word | "2>>" word
 *              | "2>&1"
 *   "2>&1" sends errors wherever the command's output finally goes (the
 *   terminal, the next command, or the ">" file), wherever it is written on
 *   the command; a later "2>" file replaces it and vice versa.
 *   comment   := "#" ... (only where a word could start)
 *
 * Words:
 *   'single'   literal, no escapes
 *   "double"   \" \\ \$ escape; $NAME ${NAME} $? expand
 *   \c         outside quotes: c literally (a trailing "\" is an error)
 *   $NAME ${NAME} $?   expand through the caller's lookup; unset is empty
 * Expansions are never split into several words and never globbed, so a
 * value with spaces stays one argument. A word that is only an unquoted
 * expansion of an empty value is dropped (as in POSIX); "" is kept.
 *
 * Refused with a clear error rather than guessed at: ";", "&", "&&", "||",
 * "`", "$(", "(", ")", unterminated quotes, invalid UTF-8, control
 * characters other than tab, lines over NXSH_LINE_MAX bytes, and anything
 * over the limits below.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NXSH_PARSE_H
#define NEOLYX_NXSH_PARSE_H

#include <stddef.h>
#include <stdint.h>

#define NXSH_LINE_MAX     1024    /* bytes in one line, without the newline */
#define NXSH_ARGS_MAX     64      /* arguments per command, including argv[0] */
#define NXSH_CMDS_MAX     8       /* commands in one pipeline */
#define NXSH_WORDBUF_MAX  4096    /* bytes for all words after expansion */
#define NXSH_NAME_MAX     64      /* variable name length */

/* Results */
#define NXSH_OK               0
#define NXSH_EMPTY            1   /* blank line or only a comment */
#define NXSH_E_ARG          (-1)  /* NULL pointer or bad length */
#define NXSH_E_TOO_LONG     (-2)  /* line over NXSH_LINE_MAX */
#define NXSH_E_UTF8         (-3)  /* invalid UTF-8 */
#define NXSH_E_CTRL         (-4)  /* NUL or another control character */
#define NXSH_E_QUOTE        (-5)  /* unterminated ' or " */
#define NXSH_E_ESCAPE       (-6)  /* "\" at the end of the line */
#define NXSH_E_SYNTAX       (-7)  /* "|" or a redirection in the wrong place */
#define NXSH_E_UNSUPPORTED  (-8)  /* ; & && || ` $( ( ) */
#define NXSH_E_TOO_MANY_ARGS (-9)
#define NXSH_E_TOO_MANY_CMDS (-10)
#define NXSH_E_EXPAND       (-11) /* words too long after expansion */
#define NXSH_E_VARNAME      (-12) /* bad ${...} */

/* Redirection targets per command. A path of NULL means "not redirected". */
typedef struct {
    char *argv[NXSH_ARGS_MAX + 1];   /* NULL-terminated */
    int   argc;
    char *in_path;                   /* < path */
    char *out_path;                  /* > or >> path */
    int   out_append;
    char *err_path;                  /* 2> or 2>> path */
    int   err_append;
    int   err_to_out;                /* 2>&1: errors go where output goes */
} nxsh_cmd_t;

typedef struct {
    nxsh_cmd_t cmd[NXSH_CMDS_MAX];
    int        ncmd;
    /* Where the parse stopped (byte offset into the line) for error messages. */
    size_t     err_pos;
    /* Storage for every word (argv strings and paths point here). */
    char       words[NXSH_WORDBUF_MAX];
    size_t     words_used;
} nxsh_pipeline_t;

/*
 * Variable lookup. Returns the value of name[0..len) (not NUL-terminated),
 * or NULL when it is unset. "?" is asked for $?. Must not keep the pointer.
 */
typedef const char *(*nxsh_lookup_fn)(void *ctx, const char *name, size_t len);

/**
 * Parse one line (no trailing newline needed; a final "\n" or "\r\n" is
 * ignored). On success fills *out and returns NXSH_OK or NXSH_EMPTY. On error
 * returns a negative NXSH_E_* and sets out->err_pos; the rest of *out is
 * unspecified.
 *
 * @param line    bytes of the line (need not be NUL-terminated)
 * @param len     number of bytes
 * @param lookup  variable lookup, or NULL (every variable is unset)
 */
int nxsh_parse(const char *line, size_t len, nxsh_lookup_fn lookup, void *ctx,
               nxsh_pipeline_t *out);

/** A short English message for a result code. Never NULL. */
const char *nxsh_strerror(int rc);

/**
 * 1 if s[0..len) is valid UTF-8 (no overlong forms, no surrogates, nothing
 * above U+10FFFF), else 0.
 */
int nxsh_utf8_valid(const char *s, size_t len);

/**
 * 1 if name[0..len) is a valid variable name for export/unset:
 * [A-Za-z_][A-Za-z0-9_]*, at most NXSH_NAME_MAX bytes.
 */
int nxsh_name_valid(const char *name, size_t len);

#endif /* NEOLYX_NXSH_PARSE_H */
