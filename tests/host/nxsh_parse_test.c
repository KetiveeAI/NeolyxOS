/*
 * Host unit test for the nxsh command line parser
 * (tests/userland/nxsh/nxsh_parse.c).
 *
 * Checks:
 *   - words: blanks, tabs, quotes ('...' literal, "..." with \" \\ \$),
 *     backslash escapes, adjacent quoted parts forming one word, "" kept;
 *   - variables: $NAME, ${NAME}, $?, unset is empty, an unquoted empty
 *     expansion is dropped, a value with spaces stays one argument, a lone
 *     or digit-led "$" is literal;
 *   - pipelines and redirections: | < > >> 2> 2>> 2>&1 with and without
 *     blanks, last redirection wins, 2>&1 vs 2>file;
 *   - comments: "#" at a word start, literal inside a word;
 *   - errors with offsets: unterminated quotes, trailing backslash, empty
 *     pipeline stage, missing redirection target, unsupported operators
 *     (; & && || ` $( ( ) << >&), bad ${...};
 *   - hostile input: lines over 1024 bytes, invalid UTF-8 (overlong,
 *     surrogate, truncated, above U+10FFFF, stray continuation), NUL and
 *     control characters, too many arguments, too many commands, an
 *     expansion that overflows the word buffer, and a fuzz loop of random
 *     bytes that must never crash or return an unknown code.
 *
 * Build and run from the repository root:
 *   gcc -std=c11 -O1 -Wall -Wextra -Itests/userland/nxsh \
 *       -fsanitize=address,undefined \
 *       -o /tmp/nxsh_parse_test tests/host/nxsh_parse_test.c \
 *       tests/userland/nxsh/nxsh_parse.c
 *   /tmp/nxsh_parse_test
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nxsh_parse.h"

static int g_fail = 0;
static int g_checks = 0;

#define CHECK(cond, ...) do {                                         \
        g_checks++;                                                   \
        if (!(cond)) {                                                \
            g_fail++;                                                 \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);               \
            printf(__VA_ARGS__);                                      \
            printf("\n");                                             \
        }                                                             \
    } while (0)

/* ============ Variables for the tests ============ */

static const char *test_lookup(void *ctx, const char *name, size_t len) {
    (void)ctx;
    static const struct { const char *k, *v; } vars[] = {
        { "HOME",  "/Users/ada" },
        { "SPACE", "a b  c" },
        { "EMPTY", "" },
        { "?",     "3" },
        { "Q",     "it's \"x\"" },
    };
    for (size_t i = 0; i < sizeof(vars) / sizeof(vars[0]); i++) {
        if (strlen(vars[i].k) == len && memcmp(vars[i].k, name, len) == 0) return vars[i].v;
    }
    return NULL;
}

static char g_big[NXSH_WORDBUF_MAX + 16];
static const char *big_lookup(void *ctx, const char *name, size_t len) {
    (void)ctx; (void)name; (void)len;
    return g_big;
}

static nxsh_pipeline_t P;

static int parse(const char *s) {
    return nxsh_parse(s, strlen(s), test_lookup, NULL, &P);
}

/* Expect success with one command and exactly these arguments. */
static void expect_argv(int line, const char *input, int n, const char *const *want) {
    int rc = parse(input);
    if (rc != NXSH_OK) {
        g_checks++; g_fail++;
        printf("FAIL line %d: parse(\"%s\") = %d (%s)\n", line, input, rc, nxsh_strerror(rc));
        return;
    }
    CHECK(P.ncmd == 1, "line %d: \"%s\": %d commands", line, input, P.ncmd);
    CHECK(P.cmd[0].argc == n, "line %d: \"%s\": argc %d, want %d", line, input, P.cmd[0].argc, n);
    for (int i = 0; i < n && i < P.cmd[0].argc; i++) {
        CHECK(strcmp(P.cmd[0].argv[i], want[i]) == 0,
              "line %d: \"%s\": argv[%d] = \"%s\", want \"%s\"",
              line, input, i, P.cmd[0].argv[i], want[i]);
    }
    CHECK(P.cmd[0].argv[P.cmd[0].argc] == NULL, "line %d: argv not NULL-terminated", line);
}

#define ARGV(input, ...) do {                                              \
        static const char *const w_[] = { __VA_ARGS__ };                  \
        expect_argv(__LINE__, input, (int)(sizeof(w_) / sizeof(w_[0])), w_); \
    } while (0)

static void expect_err(int line, const char *input, size_t n, int want, long want_pos) {
    int rc = nxsh_parse(input, n, test_lookup, NULL, &P);
    CHECK(rc == want, "line %d: parse(\"%.*s\") = %d (%s), want %d",
          line, (int)(n > 60 ? 60 : n), input, rc, nxsh_strerror(rc), want);
    if (want_pos >= 0 && rc == want) {
        CHECK(P.err_pos == (size_t)want_pos, "line %d: err_pos %zu, want %ld",
              line, P.err_pos, want_pos);
    }
}

#define ERR(input, code, pos) expect_err(__LINE__, input, strlen(input), code, pos)

/* ============ Tests ============ */

static void test_words(void) {
    ARGV("echo hello", "echo", "hello");
    ARGV("  echo\t  hello   world  ", "echo", "hello", "world");
    ARGV("echo 'a  b' \"c  d\"", "echo", "a  b", "c  d");
    ARGV("echo 'a\\b $HOME'", "echo", "a\\b $HOME");
    ARGV("echo \"a\\\"b\\\\c\\$d\\x\"", "echo", "a\"b\\c$d\\x");
    ARGV("echo a\\ b c\\|d", "echo", "a b", "c|d");
    ARGV("echo ab'cd'\"ef\"gh", "echo", "abcdefgh");
    ARGV("echo \"\" ''", "echo", "", "");
    ARGV("echo a#b", "echo", "a#b");
    ARGV("echo a # comment | ignored", "echo", "a");
    ARGV("echo \"#not\" '#comment'", "echo", "#not", "#comment");
    ARGV("echo héllo 日本 🙂", "echo", "héllo", "日本", "🙂");
    ARGV("echo 2", "echo", "2");
    ARGV("echo a2>x", "echo", "a2");
    ARGV("cd\n", "cd");
    ARGV("cd\r\n", "cd");

    CHECK(parse("") == NXSH_EMPTY, "empty line");
    CHECK(parse("   \t ") == NXSH_EMPTY, "blank line");
    CHECK(parse("# just a comment") == NXSH_EMPTY, "comment line");
    CHECK(parse("\n") == NXSH_EMPTY, "newline only");
}

static void test_vars(void) {
    ARGV("echo $HOME", "echo", "/Users/ada");
    ARGV("echo ${HOME}/x", "echo", "/Users/ada/x");
    ARGV("echo \"$HOME\"x", "echo", "/Users/adax");
    ARGV("echo $?", "echo", "3");
    ARGV("echo ${?}", "echo", "3");
    ARGV("echo \"rc=$?\"", "echo", "rc=3");
    ARGV("echo $SPACE", "echo", "a b  c");           /* never split */
    ARGV("echo $NOPE end", "echo", "end");           /* unset, unquoted: dropped */
    ARGV("echo $EMPTY end", "echo", "end");
    ARGV("echo \"$NOPE\" end", "echo", "", "end");   /* quoted: kept */
    ARGV("echo x$NOPE", "echo", "x");
    ARGV("echo $ $1 a$", "echo", "$", "$1", "a$");
    ARGV("echo '$HOME'", "echo", "$HOME");
    ARGV("echo \\$HOME", "echo", "$HOME");
    ARGV("echo $Q", "echo", "it's \"x\"");           /* value is not re-parsed */
    ARGV("echo $HOME_X", "echo");                    /* longest name: HOME_X unset */

    /* With no lookup every variable is unset. */
    CHECK(nxsh_parse("echo $HOME x", 12, NULL, NULL, &P) == NXSH_OK && P.cmd[0].argc == 2 &&
          strcmp(P.cmd[0].argv[1], "x") == 0, "NULL lookup");

    ERR("echo ${HOME", NXSH_E_VARNAME, 5);
    ERR("echo ${1x}", NXSH_E_VARNAME, 5);
    ERR("echo ${}", NXSH_E_VARNAME, 5);
    ERR("echo $(ls)", NXSH_E_UNSUPPORTED, 5);
    ERR("echo \"$(ls)\"", NXSH_E_UNSUPPORTED, 6);
}

static void test_pipes_redirects(void) {
    int rc = parse("ls -l /apps | grep x | wc");
    CHECK(rc == NXSH_OK && P.ncmd == 3, "3-stage pipeline: rc %d n %d", rc, P.ncmd);
    if (rc == NXSH_OK && P.ncmd == 3) {
        CHECK(P.cmd[0].argc == 3 && strcmp(P.cmd[0].argv[2], "/apps") == 0, "stage 0");
        CHECK(P.cmd[1].argc == 2 && strcmp(P.cmd[1].argv[1], "x") == 0, "stage 1");
        CHECK(P.cmd[2].argc == 1 && strcmp(P.cmd[2].argv[0], "wc") == 0, "stage 2");
    }

    rc = parse("a|b");
    CHECK(rc == NXSH_OK && P.ncmd == 2, "a|b without blanks");

    rc = parse("sort < in.txt > out.txt 2> err.txt");
    CHECK(rc == NXSH_OK && P.ncmd == 1 && P.cmd[0].argc == 1, "redirects: rc %d", rc);
    if (rc == NXSH_OK) {
        CHECK(P.cmd[0].in_path && strcmp(P.cmd[0].in_path, "in.txt") == 0, "in_path");
        CHECK(P.cmd[0].out_path && strcmp(P.cmd[0].out_path, "out.txt") == 0 && !P.cmd[0].out_append, "out_path");
        CHECK(P.cmd[0].err_path && strcmp(P.cmd[0].err_path, "err.txt") == 0 && !P.cmd[0].err_append, "err_path");
        CHECK(!P.cmd[0].err_to_out, "no 2>&1");
    }

    rc = parse("echo hi>>log 2>>elog");
    CHECK(rc == NXSH_OK && P.cmd[0].argc == 2 && P.cmd[0].out_append && P.cmd[0].err_append &&
          strcmp(P.cmd[0].out_path, "log") == 0 && strcmp(P.cmd[0].err_path, "elog") == 0,
          "append without blanks");

    rc = parse("make 2>&1 | more");
    CHECK(rc == NXSH_OK && P.ncmd == 2 && P.cmd[0].err_to_out && !P.cmd[0].err_path, "2>&1 into a pipe");

    rc = parse("x 2>e 2>&1");
    CHECK(rc == NXSH_OK && P.cmd[0].err_to_out && !P.cmd[0].err_path, "2>&1 replaces 2>file");
    rc = parse("x 2>&1 2>e");
    CHECK(rc == NXSH_OK && !P.cmd[0].err_to_out && P.cmd[0].err_path, "2>file replaces 2>&1");

    rc = parse("x > a > b");
    CHECK(rc == NXSH_OK && strcmp(P.cmd[0].out_path, "b") == 0, "last > wins");

    rc = parse("> out echo hi");
    CHECK(rc == NXSH_OK && P.cmd[0].argc == 2 && strcmp(P.cmd[0].out_path, "out") == 0,
          "redirect before the command");

    rc = parse("cat < \"my file\" > $HOME/o");
    CHECK(rc == NXSH_OK && strcmp(P.cmd[0].in_path, "my file") == 0 &&
          strcmp(P.cmd[0].out_path, "/Users/ada/o") == 0, "quoted and expanded targets");

    ARGV("echo '|' \"<\" \\>", "echo", "|", "<", ">");

    ERR("| ls", NXSH_E_SYNTAX, 0);
    ERR("ls |", NXSH_E_SYNTAX, 4);
    ERR("ls | | wc", NXSH_E_SYNTAX, 5);
    ERR("ls | # x", NXSH_E_SYNTAX, 5);
    ERR("ls >", NXSH_E_SYNTAX, 3);
    ERR("ls > | wc", NXSH_E_SYNTAX, 3);
    ERR("ls < # x", NXSH_E_SYNTAX, 3);
    ERR("ls > $NOPE", NXSH_E_SYNTAX, 3);
    ERR("ls > \"\"", NXSH_E_SYNTAX, 3);
    ERR("> out", NXSH_E_SYNTAX, 0);
    ERR("ls | > out", NXSH_E_SYNTAX, 5);
}

static void test_unsupported(void) {
    ERR("a; b", NXSH_E_UNSUPPORTED, 1);
    ERR("a & b", NXSH_E_UNSUPPORTED, 2);
    ERR("a && b", NXSH_E_UNSUPPORTED, 2);
    ERR("a || b", NXSH_E_UNSUPPORTED, 2);
    ERR("echo `id`", NXSH_E_UNSUPPORTED, 5);
    ERR("echo \"`id`\"", NXSH_E_UNSUPPORTED, 6);
    ERR("(ls)", NXSH_E_UNSUPPORTED, 0);
    ERR("cat << EOF", NXSH_E_UNSUPPORTED, 4);
    ERR("ls >& f", NXSH_E_UNSUPPORTED, 4);
    ERR("ls >| f", NXSH_E_UNSUPPORTED, 4);
    ERR("ls 2>&2", NXSH_E_UNSUPPORTED, 3);
    ERR("ls 2>&1x", NXSH_E_UNSUPPORTED, 3);
    ERR("ls >>> f", NXSH_E_UNSUPPORTED, 5);
}

static void test_quotes_escapes(void) {
    ERR("echo 'abc", NXSH_E_QUOTE, 5);
    ERR("echo \"abc", NXSH_E_QUOTE, 5);
    ERR("echo \"a'b", NXSH_E_QUOTE, 5);
    ERR("echo ok 'x\" y", NXSH_E_QUOTE, 8);
    ERR("echo abc\\", NXSH_E_ESCAPE, 8);
    ERR("echo \"abc\\", NXSH_E_QUOTE, 5);
}

static void test_hostile(void) {
    /* Length: exactly the limit is fine, one more is refused. */
    static char line[NXSH_LINE_MAX + 64];
    memset(line, 'a', sizeof(line));
    memcpy(line, "echo ", 5);
    int rc = nxsh_parse(line, NXSH_LINE_MAX, test_lookup, NULL, &P);
    CHECK(rc == NXSH_OK && P.cmd[0].argc == 2 && strlen(P.cmd[0].argv[1]) == NXSH_LINE_MAX - 5,
          "line at the limit: rc %d", rc);
    expect_err(__LINE__, line, NXSH_LINE_MAX + 1, NXSH_E_TOO_LONG, NXSH_LINE_MAX);
    line[NXSH_LINE_MAX] = '\n';      /* the newline does not count */
    rc = nxsh_parse(line, NXSH_LINE_MAX + 1, test_lookup, NULL, &P);
    CHECK(rc == NXSH_OK, "limit plus newline: rc %d", rc);

    /* UTF-8 */
    ERR("echo \xC0\xAF", NXSH_E_UTF8, 5);              /* overlong "/" */
    ERR("echo \xE0\x80\xAF", NXSH_E_UTF8, 5);          /* overlong 3-byte */
    ERR("echo \xED\xA0\x80", NXSH_E_UTF8, 5);          /* surrogate D800 */
    ERR("echo \xF4\x90\x80\x80", NXSH_E_UTF8, 5);      /* U+110000 */
    ERR("echo \xF5\x80\x80\x80", NXSH_E_UTF8, 5);
    ERR("echo \x80", NXSH_E_UTF8, 5);                  /* stray continuation */
    ERR("echo ok \xE6\x97", NXSH_E_UTF8, 8);           /* truncated at end */
    ERR("echo \xE6\x97x", NXSH_E_UTF8, 5);             /* truncated mid-line */
    ERR("echo \xFF", NXSH_E_UTF8, 5);
    ERR("echo '\xC3'", NXSH_E_UTF8, 6);                /* inside quotes too */
    CHECK(nxsh_utf8_valid("\xF4\x8F\xBF\xBF", 4), "U+10FFFF is valid");
    CHECK(nxsh_utf8_valid("\xEF\xBF\xBF", 3), "U+FFFF is valid");
    CHECK(!nxsh_utf8_valid("\xC1\xBF", 2), "C1 lead is overlong");

    /* Control characters, including NUL inside the given length. */
    expect_err(__LINE__, "echo a\0b", 8, NXSH_E_CTRL, 6);
    ERR("echo \x1b[31m", NXSH_E_CTRL, 5);
    ERR("echo a\rb", NXSH_E_CTRL, 6);
    ERR("echo \x7f", NXSH_E_CTRL, 5);
    ERR("echo \x03", NXSH_E_CTRL, 5);

    /* Too many arguments: 64 is the limit including argv[0]. */
    char args[NXSH_LINE_MAX];
    size_t n = 0;
    for (int i = 0; i < NXSH_ARGS_MAX; i++) { args[n++] = 'a'; args[n++] = ' '; }
    rc = nxsh_parse(args, n, test_lookup, NULL, &P);
    CHECK(rc == NXSH_OK && P.cmd[0].argc == NXSH_ARGS_MAX, "64 arguments: rc %d argc %d", rc, P.cmd[0].argc);
    args[n++] = 'b';
    rc = nxsh_parse(args, n, test_lookup, NULL, &P);
    CHECK(rc == NXSH_E_TOO_MANY_ARGS && P.err_pos == n - 1, "65 arguments: rc %d pos %zu", rc, P.err_pos);
    /* Dropped empty expansions do not count. */
    rc = parse("a $NOPE $NOPE $NOPE");
    CHECK(rc == NXSH_OK && P.cmd[0].argc == 1, "dropped words do not count");

    /* Too many commands. */
    n = 0;
    for (int i = 0; i < NXSH_CMDS_MAX; i++) {
        if (i) { args[n++] = '|'; }
        args[n++] = 'c';
    }
    rc = nxsh_parse(args, n, test_lookup, NULL, &P);
    CHECK(rc == NXSH_OK && P.ncmd == NXSH_CMDS_MAX, "8 commands: rc %d n %d", rc, P.ncmd);
    args[n++] = '|'; args[n++] = 'c';
    rc = nxsh_parse(args, n, test_lookup, NULL, &P);
    CHECK(rc == NXSH_E_TOO_MANY_CMDS, "9 commands: rc %d", rc);

    /* Expansion that would overflow the word buffer. */
    memset(g_big, 'x', sizeof(g_big) - 1);
    g_big[sizeof(g_big) - 1] = '\0';
    rc = nxsh_parse("echo $BIG", 9, big_lookup, NULL, &P);
    CHECK(rc == NXSH_E_EXPAND, "huge value: rc %d", rc);
    g_big[NXSH_WORDBUF_MAX / 2] = '\0';
    rc = nxsh_parse("echo $A $A", 10, big_lookup, NULL, &P);
    CHECK(rc == NXSH_E_EXPAND, "two half-buffer values: rc %d", rc);
    g_big[100] = '\0';
    rc = nxsh_parse("echo $A $A", 10, big_lookup, NULL, &P);
    CHECK(rc == NXSH_OK && strlen(P.cmd[0].argv[2]) == 100, "small values fit: rc %d", rc);

    /* Bad arguments. */
    CHECK(nxsh_parse("x", 1, NULL, NULL, NULL) == NXSH_E_ARG, "NULL out");
    CHECK(nxsh_parse(NULL, 3, NULL, NULL, &P) == NXSH_E_ARG, "NULL line");
    CHECK(nxsh_parse(NULL, 0, NULL, NULL, &P) == NXSH_EMPTY, "NULL empty line");

    /* Names. */
    CHECK(nxsh_name_valid("PATH", 4) && nxsh_name_valid("_a1", 3), "valid names");
    CHECK(!nxsh_name_valid("1A", 2) && !nxsh_name_valid("A-B", 3) && !nxsh_name_valid("", 0) &&
          !nxsh_name_valid(NULL, 1), "invalid names");
    char longname[NXSH_NAME_MAX + 2];
    memset(longname, 'A', sizeof(longname));
    CHECK(nxsh_name_valid(longname, NXSH_NAME_MAX) && !nxsh_name_valid(longname, NXSH_NAME_MAX + 1),
          "name length limit");

    /* Every error code has a message. */
    for (int c = -12; c <= 1; c++) {
        const char *m = nxsh_strerror(c);
        CHECK(m && m[0] && strcmp(m, "unknown error") != 0, "message for %d", c);
    }
}

/* Random bytes from a small alphabet that hits every branch. */
static void test_fuzz(void) {
    static const char alpha[] = "ab $?{}'\"\\|<>&;#2()`\t\xC3\xA9\xE2\x80\xFF\n\x01=_1";
    uint32_t seed = 12345;
    char buf[NXSH_LINE_MAX + 32];
    long ok = 0, errs = 0;
    for (int iter = 0; iter < 200000; iter++) {
        seed = seed * 1103515245u + 12345u;
        size_t n = (seed >> 8) % 80;
        if (iter % 997 == 0) n = NXSH_LINE_MAX + (seed % 8);
        for (size_t i = 0; i < n; i++) {
            seed = seed * 1103515245u + 12345u;
            buf[i] = alpha[(seed >> 16) % (sizeof(alpha) - 1)];
        }
        int rc = nxsh_parse(buf, n, test_lookup, NULL, &P);
        if (rc == NXSH_OK) {
            ok++;
            if (P.ncmd < 1 || P.ncmd > NXSH_CMDS_MAX || P.words_used > NXSH_WORDBUF_MAX) {
                CHECK(0, "fuzz %d: bad result shape", iter);
                break;
            }
            for (int c = 0; c < P.ncmd; c++) {
                if (P.cmd[c].argc < 1 || P.cmd[c].argc > NXSH_ARGS_MAX ||
                    P.cmd[c].argv[P.cmd[c].argc] != NULL) {
                    CHECK(0, "fuzz %d: bad command %d", iter, c);
                    return;
                }
            }
        } else if (rc == NXSH_EMPTY) {
            ok++;
        } else {
            errs++;
            if (rc < NXSH_E_VARNAME || rc > NXSH_E_ARG || P.err_pos > n) {
                CHECK(0, "fuzz %d: rc %d pos %zu len %zu", iter, rc, P.err_pos, n);
                break;
            }
        }
    }
    CHECK(ok > 1000 && errs > 1000, "fuzz covered both paths (%ld ok, %ld errors)", ok, errs);
}

int main(void) {
    test_words();
    test_vars();
    test_pipes_redirects();
    test_unsupported();
    test_quotes_escapes();
    test_hostile();
    test_fuzz();
    printf("%d checks, %d failed\n", g_checks, g_fail);
    printf("RESULT: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
