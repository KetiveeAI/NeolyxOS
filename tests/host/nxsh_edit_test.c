/*
 * Host test: nxsh line editor and history (tests/userland/nxsh/nxsh_edit.c)
 *
 * The editor's output goes through the Terminal's own parser
 * (desktop/lib/nxterm.c), so every check compares what a person would see
 * with what the shell would run.
 *
 * gcc -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined -Itests/userland/nxsh \
 *     -Idesktop/include tests/host/nxsh_edit_test.c tests/userland/nxsh/nxsh_edit.c \
 *     tests/userland/nxsh/nxsh_parse.c desktop/lib/nxterm.c -o nxsh_edit_test
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nxsh_edit.h"
#include "nxterm.h"

static int g_checks, g_failed;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_failed++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define UP    "\x1b[A"
#define DOWN  "\x1b[B"
#define RIGHT "\x1b[C"
#define LEFT  "\x1b[D"
#define HOME  "\x1b[H"
#define END   "\x1b[F"
#define DEL   "\x1b[3~"

/* ---- The screen: the Terminal's current line ---- */
#define CAP 240
static nxterm_t g_term;
static char g_text[CAP];
static int g_len, g_col, g_newlines, g_clears;

static void screen(void *ctx, const char *s, size_t n) {
    (void)ctx;
    for (size_t i = 0; i < n; i++) {
        nxterm_op_t op;
        nxterm_op_type_t ty = nxterm_feed(&g_term, (uint8_t)s[i], &op);
        if (ty == NXTERM_CLEAR) g_clears++;
        if (ty == NXTERM_NEWLINE || ty == NXTERM_CLEAR) {
            g_newlines += ty == NXTERM_NEWLINE;
            g_len = g_col = 0;
            g_text[0] = '\0';
        } else if (nxterm_line_apply(g_text, CAP, &g_len, &g_col, &op)) {
            CHECK(0, "the editor filled a Terminal line");
        }
    }
}

static nxsh_edit_t E;
static nxsh_hist_t H;

static void begin(const char *prompt, int cols) {
    memset(&g_term, 0, sizeof(g_term));
    g_len = g_col = g_newlines = g_clears = 0;
    g_text[0] = '\0';
    CHECK(nxsh_edit_begin(&E, &H, prompt, cols, screen, NULL) == 0, "begin");
}

static int type_n(const char *s, size_t n) {
    int r = NXSH_EDIT_MORE;
    for (size_t i = 0; i < n && r == NXSH_EDIT_MORE; i++) r = nxsh_edit_feed(&E, (unsigned char)s[i]);
    return r;
}
static int type(const char *s) { return type_n(s, strlen(s)); }

static size_t chars(const char *s, size_t n) {
    size_t c = 0;
    for (size_t i = 0; i < n; i++) c += ((unsigned char)s[i] & 0xC0) != 0x80;
    return c;
}

/* What is on screen fits the editor's state: prompt, then a window of the
 * line with the cursor at the right character. */
static int screen_ok(void) {
    size_t pc = (size_t)E.prompt_cols;
    size_t total = chars(E.buf, E.len), cur = chars(E.buf, E.cur);
    char flat[NXSH_LINE_MAX + 1];           /* one column per character, '?' for non-ASCII */
    size_t f = 0;
    for (size_t i = 0; i < E.len; i++) {
        unsigned char c = (unsigned char)E.buf[i];
        if ((c & 0xC0) != 0x80) flat[f++] = c < 0x80 ? (char)c : '?';
    }
    if (strlen(E.buf) != E.len || E.cur > E.len || !nxsh_utf8_valid(E.buf, E.len)) return 0;
    if (E.cur < E.len && ((unsigned char)E.buf[E.cur] & 0xC0) == 0x80) return 0;
    if ((size_t)g_len < pc || g_len > E.cols) return 0;
    size_t shown = (size_t)g_len - pc;
    if ((size_t)g_col < pc || g_col > g_len) return 0;
    size_t at = (size_t)g_col - pc;
    if (cur < at) return 0;
    size_t view = cur - at;
    if (view + shown > total) return 0;
    if (shown < total && shown != (size_t)E.cols - pc - 1) return 0;    /* room is used */
    return memcmp(g_text + pc, flat + view, shown) == 0;
}

static void line_is(const char *want, size_t cur, const char *what) {
    CHECK(strcmp(E.buf, want) == 0, "%s: line \"%s\" instead of \"%s\"", what, E.buf, want);
    CHECK(E.cur == cur, "%s: cursor %zu instead of %zu", what, E.cur, cur);
    CHECK(screen_ok(), "%s: screen \"%s\" col %d", what, g_text, g_col);
}

/* keys give this line and cursor, however the bytes are split (feed is one
 * byte at a time, so state always crosses calls) */
static void keys_n(const char *k, size_t n, const char *want, size_t cur) {
    begin("$ ", 80);
    CHECK(type_n(k, n) == NXSH_EDIT_MORE, "keys ended the line");
    line_is(want, cur, want);
}
#define KEYS(k, want, cur) keys_n(k, sizeof(k) - 1, want, cur)

static void test_keys(void) {
    KEYS("abc", "abc", 3);
    KEYS("abc" LEFT "X", "abXc", 3);
    KEYS("abc" LEFT LEFT LEFT LEFT "X", "Xabc", 1);
    KEYS("abc" LEFT RIGHT RIGHT "X", "abcX", 4);
    KEYS("abc" HOME "X", "Xabc", 1);
    KEYS("abc" HOME END "X", "abcX", 4);
    KEYS("abc\x01X\x05Y", "XabcY", 5);
    KEYS("abc\x1b[1~X\x1b[4~Y\x1b[7~Z\x1b[8~W", "ZXabcYW", 7);
    KEYS("abc\x1bOHX\x1bOFY\x1bODZ", "XabcZY", 5);
    KEYS("abc" LEFT "\x7f", "ac", 1);
    KEYS("abc\x08\x08", "a", 1);
    KEYS("\x7f\x08" LEFT DEL, "", 0);
    KEYS("abc" LEFT LEFT DEL, "ac", 1);
    KEYS("abc" DEL, "abc", 3);
    KEYS("abc" LEFT "\x04", "ab", 2);
    KEYS("abc\x15z", "z", 1);
    KEYS("a\tb", "a b", 3);
    KEYS("a\0b\x02\x1f" "c", "abc", 3);

    /* UTF-8: whole characters move and go; bad bytes never get in */
    KEYS("\xC3\xA9\xE2\x82\xAC" LEFT "x", "\xC3\xA9x\xE2\x82\xAC", 3);
    KEYS("\xC3\xA9\xE2\x82\xAC\x7f", "\xC3\xA9", 2);
    KEYS("\xF0\x9F\x98\x80" LEFT DEL "k", "k", 1);
    KEYS("a\x80\xBF" "b", "ab", 2);
    KEYS("a\xC3" "b", "ab", 2);
    KEYS("a\xC0\xAF\xED\xA0\x80\xFF\xF5\x80\x80\x80" "b", "ab", 2);
    KEYS("a\xE2\x82" LEFT "b", "ba", 1);
    KEYS("a\xE2\x7f\x82\xAC" "b", "b", 1);

    /* Malformed, unknown and broken-off sequences */
    KEYS("ab\x1b[Zc", "abc", 3);
    KEYS("ab\x1b[1;5Dc", "abc", 3);
    KEYS("ab\x1b[?3~c", "abc", 3);
    KEYS("ab\x1b[99999999999~c", "abc", 3);
    KEYS("ab\x1b[1000~\x1b[0~\x1b[~c", "abc", 3);
    KEYS("ab\x1bxc", "abc", 3);
    KEYS("ab\x1b\x1b[Dc", "acb", 2);
    KEYS("ab\x1b[1\x1b[Dc", "acb", 2);
    KEYS("ab\x1b[\x7f" "c", "ac", 2);
    KEYS("ab\x1b\x15" "c", "c", 1);
    KEYS("ab\x1b[12345678901234567c", "abc", 3);      /* over the length limit: rest is text */
    KEYS("ab\x1b[\xC3\xA9" "c", "abc", 3);
    KEYS("ab\x1b[", "ab", 2);
}

static void test_results(void) {
    begin("$ ", 80);
    CHECK(type("ls -l" LEFT LEFT "\r") == NXSH_EDIT_DONE, "Enter in the middle");
    CHECK(strcmp(E.buf, "ls -l") == 0 && g_newlines == 1, "the whole line is given");
    begin("$ ", 80);
    CHECK(type("\n") == NXSH_EDIT_DONE && E.len == 0, "empty line");
    begin("$ ", 80);
    CHECK(type("\x04") == NXSH_EDIT_EOF && g_newlines == 1, "Ctrl-D");
    begin("$ ", 80);
    CHECK(type("abc\x03") == NXSH_EDIT_CANCEL && g_newlines == 1, "Ctrl-C");
    begin("$ ", 80);
    CHECK(type("abc\x1b[\x03") == NXSH_EDIT_CANCEL, "Ctrl-C inside a sequence");
    begin("$ ", 80);
    type("abc" LEFT "\x0c");
    CHECK(g_clears == 1, "Ctrl-L clears");
    line_is("abc", 2, "Ctrl-L keeps the line");
    CHECK(nxsh_edit_begin(NULL, &H, "", 80, screen, NULL) == -1, "NULL editor");
    CHECK(nxsh_edit_begin(&E, &H, NULL, 80, screen, NULL) == -1, "NULL prompt");
    CHECK(nxsh_edit_begin(&E, &H, "", 80, NULL, NULL) == -1, "NULL output");

    /* The longest line runs; one byte more is refused as a whole */
    begin("$ ", 80);
    for (int i = 0; i < NXSH_LINE_MAX; i++) type("x");
    CHECK(E.len == NXSH_LINE_MAX && screen_ok(), "1024 bytes fit");
    CHECK(type("\r") == NXSH_EDIT_DONE, "1024 bytes run");
    begin("$ ", 80);
    for (int i = 0; i < NXSH_LINE_MAX + 5; i++) type("x");
    CHECK(E.len == NXSH_LINE_MAX, "no more than 1024 bytes");
    type("\x7f\x7f");
    CHECK(type("\r") == NXSH_EDIT_TOO_LONG, "a cut line is not run, also after Backspace");
    begin("$ ", 80);
    for (int i = 0; i < NXSH_LINE_MAX + 5; i++) type("x");
    CHECK(type("\x15ok\r") == NXSH_EDIT_DONE && strcmp(E.buf, "ok") == 0, "Ctrl-U starts fresh");
    begin("$ ", 80);
    for (int i = 0; i < NXSH_LINE_MAX - 1; i++) type("x");
    type("\xC3\xA9");
    CHECK(E.len == NXSH_LINE_MAX - 1 && E.too_long, "a character is never cut in half");
}

static void add(const char *s) { nxsh_hist_add(&H, s, strlen(s)); }

static void test_history(void) {
    nxsh_hist_init(&H);
    begin("$ ", 80);
    type("new" UP DOWN);
    line_is("new", 3, "empty history");
    add("one"); add("two"); add("two"); add(""); add(" secret"); add("three");
    CHECK(H.count == 3, "%d lines kept", H.count);

    begin("$ ", 80);
    type("dra" UP);           line_is("three", 5, "up");
    type(UP);                 line_is("two", 3, "up up");
    type(UP UP UP);           line_is("one", 3, "stops at the oldest");
    type(DOWN);               line_is("two", 3, "down");
    type(DOWN DOWN);          line_is("dra", 3, "back to what was typed");
    type(DOWN "ft");          line_is("draft", 5, "stops at the new line");
    type(UP UP "X");          line_is("twoX", 4, "editing an old line");
    type(DOWN UP);            line_is("two", 3, "the stored line is unchanged");
    CHECK(type("\r") == NXSH_EDIT_DONE && strcmp(E.buf, "two") == 0, "an old line runs");

    /* The limit */
    char b[32];
    for (int i = 0; i < NXSH_HIST_MAX + 10; i++) { snprintf(b, sizeof(b), "cmd %d", i); add(b); }
    CHECK(H.count == NXSH_HIST_MAX, "limit");
    size_t n = 0;
    CHECK(strcmp(nxsh_hist_get(&H, NXSH_HIST_MAX, &n), "cmd 10") == 0 && n == 6, "oldest goes first");
    CHECK(strcmp(nxsh_hist_get(&H, 1, NULL), "cmd 73") == 0, "newest");
    CHECK(!nxsh_hist_get(&H, 0, NULL) && !nxsh_hist_get(&H, NXSH_HIST_MAX + 1, NULL), "out of range");
    static char big[NXSH_LINE_MAX + 2];
    memset(big, 'y', sizeof(big) - 1);
    CHECK(!nxsh_hist_add(&H, big, NXSH_LINE_MAX + 1) && nxsh_hist_add(&H, big, NXSH_LINE_MAX), "length limit");
    begin("$ ", 80);
    type(UP);
    CHECK(E.len == NXSH_LINE_MAX && screen_ok(), "a 1024-byte line comes back");

    nxsh_hist_wipe(&H);
    int left = 0;
    for (size_t i = 0; i < sizeof(H.line); i++) left |= ((char *)H.line)[i];
    CHECK(H.count == 0 && !left, "wipe leaves nothing");
}

static void test_width(void) {
    nxsh_hist_init(&H);
    begin("nxsh ~ $ ", 30);
    for (int i = 0; i < 100; i++) { char c = (char)('a' + i % 26); type_n(&c, 1); CHECK(screen_ok(), "typing char %d", i); }
    for (int i = 0; i < 101; i++) { type(LEFT); CHECK(screen_ok(), "left %d", i); }
    type(END); CHECK(screen_ok(), "end");
    type(HOME); CHECK(screen_ok(), "home");
    nxsh_edit_resize(&E, 90); CHECK(screen_ok() && E.cols == 90, "wider");
    nxsh_edit_resize(&E, 1); CHECK(screen_ok() && E.cols == 20, "narrower");
    nxsh_edit_resize(&E, 100000); CHECK(screen_ok() && E.cols == NXSH_EDIT_COLS_MAX, "clamped");

    /* Long prompt: its end is kept */
    static char p[2000];
    memset(p, 'p', sizeof(p) - 1);
    memcpy(p + sizeof(p) - 1 - 8, "/end $ ", 8);
    begin(p, 60);
    CHECK(E.prompt_cols == 30 && strncmp(g_text, "...ppp", 6) == 0 && strstr(g_text, "/end $ "), "prompt \"%s\"", g_text);
    type("abc" LEFT); CHECK(screen_ok(), "long prompt");
    nxsh_edit_resize(&E, 20); CHECK(screen_ok(), "long prompt, narrow window");

    /* Unfinished output stays in front of the prompt */
    memset(&g_term, 0, sizeof(g_term));
    g_len = g_col = 0; g_text[0] = '\0';
    screen(NULL, "tail", 4);
    nxsh_edit_begin(&E, &H, "$ ", 40, screen, NULL);
    type("abc" LEFT "X" HOME "Y");
    CHECK(strcmp(g_text, "tail$ YabXc") == 0 && g_col == 7, "output kept: \"%s\"", g_text);
}

/* Random keys against a simple model of the line. */
static void test_random(void) {
    static const char *k[] = { "a", "b", " ", "\xC3\xA9", "\xE2\x82\xAC", LEFT, LEFT, LEFT, RIGHT, HOME, END,
                               DEL, "\x7f", "\x7f", UP, DOWN, "\x1b[1;2A", "\x1b", "\xC3", "\x15", "\x0c", "\x1b[" };
    srand(777);
    for (int round = 0; round < 300; round++) {
        begin("nxsh ~/dir $ ", 20 + rand() % 200);
        for (int i = 0; i < 600; i++) {
            const char *s = rand() % 3 ? k[rand() % 5] : k[rand() % (int)(sizeof(k) / sizeof(k[0]))];
            if (!strcmp(s, "\x15") && rand() % 8) continue;
            type(s);
            if (rand() % 50 == 0) nxsh_edit_resize(&E, rand() % 260);
            if (!screen_ok()) { CHECK(0, "round %d step %d: line \"%s\" screen \"%s\"", round, i, E.buf, g_text); return; }
        }
        nxsh_hist_add(&H, E.buf, E.len);
        g_checks++;
    }
    /* Any bytes at all */
    for (int round = 0; round < 200; round++) {
        begin("$ ", 60);
        for (int i = 0; i < 3000; i++) {
            char c = (char)rand();
            if (type_n(&c, 1) != NXSH_EDIT_MORE) begin("$ ", 60);
            if (!screen_ok()) { CHECK(0, "bytes: round %d step %d", round, i); return; }
        }
        g_checks++;
    }
}

int main(void) {
    test_keys();
    test_results();
    test_history();
    test_width();
    test_random();
    printf("nxsh_edit_test: %d checks, %d failed\n", g_checks, g_failed);
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
