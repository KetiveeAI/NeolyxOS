/*
 * Host test: Terminal output and key translation (desktop/lib/nxterm.c)
 *
 * gcc -std=c11 -O1 -Wall -Wextra -fsanitize=address,undefined -Idesktop/include \
 *     tests/host/nxterm_test.c desktop/lib/nxterm.c -o nxterm_test
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nxterm.h"

static int g_checks, g_failed;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_failed++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* A tab with one open line, as shell_view.c drives it. */
#define CAP 240
typedef struct {
    nxterm_t t;
    char *text;             /* exactly CAP bytes on the heap: ASan sees any overrun */
    int len, col, newlines, clears;
    char last[CAP];         /* the line before the last newline */
} tab_t;

static void tab_init(tab_t *s) {
    memset(s, 0, sizeof(*s));
    s->text = calloc(1, CAP);
}

static void feed(tab_t *s, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        nxterm_op_t op;
        nxterm_op_type_t ty = nxterm_feed(&s->t, (uint8_t)b[i], &op);
        CHECK(ty == op.type, "return value and op differ");
        if (ty == NXTERM_CLEAR) { s->clears++; s->len = s->col = 0; s->text[0] = '\0'; continue; }
        int full = nxterm_line_apply(s->text, CAP, &s->len, &s->col, &op);
        if (ty == NXTERM_NEWLINE || full) {
            memcpy(s->last, s->text, CAP);
            s->newlines++;
            s->len = s->col = 0;
            s->text[0] = '\0';
            if (ty == NXTERM_PUT) CHECK(nxterm_line_apply(s->text, CAP, &s->len, &s->col, &op) == 0, "put on a new line");
        }
        if (s->len < 0 || s->len >= CAP || s->col < 0 || s->col > s->len || s->text[s->len] != '\0' ||
            strlen(s->text) != (size_t)s->len) {
            CHECK(0, "line state broken: len %d col %d", s->len, s->col);
            exit(1);
        }
    }
}

/* Feed whole, then again split at every byte: same result. */
static void expect(const char *in, size_t n, const char *text, int col, int clears) {
    for (size_t cut = 0; cut <= n; cut++) {
        tab_t s;
        tab_init(&s);
        feed(&s, in, cut);
        feed(&s, in + cut, n - cut);
        CHECK(strcmp(s.text, text) == 0, "\"%s\" instead of \"%s\"", s.text, text);
        CHECK(s.col == col, "%s: column %d instead of %d", text, s.col, col);
        CHECK(s.clears == clears, "%s: %d clears", text, s.clears);
        free(s.text);
    }
}
#define EXPECT(in, text, col, clears) expect(in, sizeof(in) - 1, text, col, clears)

int main(void) {
    /* Plain text, CR, BS */
    EXPECT("hello", "hello", 5, 0);
    EXPECT("hello\rJ", "Jello", 1, 0);
    EXPECT("abc\b \b", "ab ", 2, 0);             /* the kernel's echo of Backspace */
    EXPECT("a\r\nb", "b", 1, 0);
    EXPECT("\b\b\bx", "x", 1, 0);
    EXPECT("a\x07\x00\x7f" "b", "ab", 2, 0);
    EXPECT("\xC3\xA9t\xE2\x82\xAC", "?t?", 3, 0); /* one '?' per character */

    /* Movement and erasing */
    EXPECT("hello\x1b[3D", "hello", 2, 0);
    EXPECT("hello\x1b[D\x1b[0D", "hello", 3, 0);
    EXPECT("hello\x1b[99D\x1b[2C", "hello", 2, 0);
    EXPECT("hello\x1b[99C!", "hello!", 6, 0);     /* never past the text */
    EXPECT("hello\x1b[2GE", "hEllo", 2, 0);
    EXPECT("hello\x1b[3D\x1b[K", "he", 2, 0);
    EXPECT("hello\x1b[3D\x1b[1K", "   lo", 2, 0);
    EXPECT("hello\x1b[3D\x1b[2K", "  ", 2, 0);
    EXPECT("hello\x1b[3D\x1b[J", "he", 2, 0);
    EXPECT("hello\x1b[9K\x1b[9J", "hello", 5, 0);
    EXPECT("hello\x1b[H\x1b[2J", "", 0, 1);
    EXPECT("hello\x1b[3Jx", "x", 1, 1);

    /* Recognised and skipped */
    EXPECT("\x1b[31mred\x1b[0m", "red", 3, 0);
    EXPECT("\x1b[1;31;40mx", "x", 1, 0);
    EXPECT("\x1b[?25lx\x1b[?2Jy", "xy", 2, 0);    /* private forms do nothing */
    EXPECT("\x1b[>2Kx", "x", 1, 0);
    EXPECT("\x1b(Bx\x1b=y\x1b" "7z", "xyz", 3, 0);
    EXPECT("\x1b]0;a title\x07x", "x", 1, 0);
    EXPECT("\x1b]0;a title\x1b\\x", "x", 1, 0);
    EXPECT("\x1bPdata\x1b\\x", "x", 1, 0);

    /* Malformed: broken off, repeated, huge numbers */
    EXPECT("ab\x1b[1\rX", "Xb", 1, 0);
    EXPECT("ab\x1b[5\x1b[DX", "aX", 2, 0);
    EXPECT("ab\x1b\x1b\x1b[DX", "aX", 2, 0);
    EXPECT("abc\x1b[99999999999999999999DX", "Xbc", 1, 0);
    EXPECT("abc\x1b[-5DX", "abcX", 4, 0);
    EXPECT("abc\x1b[;5DX", "abX", 3, 0);          /* empty first parameter: 1 */
    EXPECT("ab\x1b[\x80x", "abx", 3, 0);
    EXPECT("ab\x1b", "ab", 2, 0);
    EXPECT("ab\x1b[12", "ab", 2, 0);

    /* A sequence that never ends gives the text back */
    {
        tab_t s;
        tab_init(&s);
        feed(&s, "\x1b[", 2);
        for (int i = 0; i < NXTERM_CSI_MAX; i++) feed(&s, ";", 1);
        feed(&s, "ok", 2);
        CHECK(strcmp(s.text, "ok") == 0, "endless ESC [: \"%s\"", s.text);
        feed(&s, "\r\x1b[K\x1b]", 6);
        for (int i = 0; i < NXTERM_STRING_MAX; i++) feed(&s, "a", 1);
        feed(&s, "ok", 2);
        CHECK(strcmp(s.text, "ok") == 0, "endless title: \"%s\"", s.text);
        feed(&s, "\x1b]0;never closed\nnext", 21);
        CHECK(strcmp(s.text, "next") == 0, "a newline ends a title: \"%s\"", s.text);
        free(s.text);
    }

    /* A full line continues on a new one */
    {
        tab_t s;
        tab_init(&s);
        for (int i = 0; i < CAP + 9; i++) feed(&s, "x", 1);
        CHECK(s.newlines == 1 && s.len == 10, "overflow: %d lines, %d left", s.newlines, s.len);
        CHECK(strlen(s.last) == CAP - 1, "full line holds %zu", strlen(s.last));
        free(s.text);
    }

    /* Bad callers */
    {
        char b[4] = "ab";
        int len = 900, col = -7;
        nxterm_op_t op = { NXTERM_PUT, 0, 'z' };
        CHECK(nxterm_line_apply(b, 4, &len, &col, &op) == 0 && len == 3 && col == 1, "wild len/col are clamped");
        op = (nxterm_op_t){ NXTERM_LEFT, -5, 0 };
        CHECK(nxterm_line_apply(b, 4, &len, &col, &op) == 0 && col == 1, "negative count");
        CHECK(nxterm_line_apply(NULL, 4, &len, &col, &op) == 1, "NULL line");
        CHECK(nxterm_feed(NULL, 'a', &op) == NXTERM_NONE, "NULL state");
        CHECK(nxterm_key(0x48, NULL) == 0, "NULL key buffer");
    }

    /* Keys */
    {
        static const struct { uint8_t sc; const char *s; } k[] = {
            { 0x48, "\x1b[A" }, { 0x50, "\x1b[B" }, { 0x4D, "\x1b[C" }, { 0x4B, "\x1b[D" },
            { 0x47, "\x1b[H" }, { 0x4F, "\x1b[F" }, { 0x53, "\x1b[3~" }, { 0x1E, "" }, { 0x49, "" } };
        for (size_t i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
            char o[NXTERM_KEY_MAX];
            int n = nxterm_key(k[i].sc, o);
            CHECK(n == (int)strlen(k[i].s) && memcmp(o, k[i].s, (size_t)n) == 0, "key %02x", k[i].sc);
        }
    }

    /* Paste */
    {
        static const struct { const char *in, *out; } p[] = {
            { "list /Users", "list /Users" },
            { "echo one\n", "echo one" }, { "echo one\r\n\r\n", "echo one" }, { "\n\n", "" },
            { "a\nb", "a b" }, { "a\r\nb", "a b" }, { "a\rb", "a b" }, { "a\n\nb", "a  b" }, { "a\tb", "a b" },
            { "a\x1b[Ab", "a[Ab" }, { "a\x03" "b\x7F" "c\x04", "abc" },
            { "a\xC2\x9B" "Ab", "aAb" },                       /* C1 CSI */
            { "caf\xC3\xA9 \xF0\x9F\x98\x80", "caf\xC3\xA9 \xF0\x9F\x98\x80" }, { "\xC2\xA0", "\xC2\xA0" },
        };
        for (size_t i = 0; i < sizeof(p) / sizeof(p[0]); i++) {
            char *in = malloc(strlen(p[i].in) + 1), o[64];
            size_t n = strlen(p[i].in);
            memcpy(in, p[i].in, n);
            int cut = 9;
            uint32_t got = nxterm_paste(in, (uint32_t)n, o, sizeof(o), &cut);
            CHECK(got == strlen(p[i].out) && memcmp(o, p[i].out, got) == 0 && cut == 0, "paste %zu", i);
            free(in);
        }
        char o[8];
        int cut = 0;
        CHECK(nxterm_paste("12345678", 8, o, 8, &cut) == 8 && cut == 0, "paste that fits exactly");
        CHECK(nxterm_paste("123456789", 9, o, 8, &cut) == 8 && cut == 1, "paste too long is cut");
        CHECK(nxterm_paste("1234567\xC3\xA9", 9, o, 8, &cut) == 7 && cut == 1, "cut before a whole character");
        CHECK(nxterm_paste("12345678\x01\x02", 10, o, 8, &cut) == 8 && cut == 0, "dropped bytes are not a cut");
        CHECK(nxterm_paste(NULL, 5, o, 8, &cut) == 0 && nxterm_paste("a", 1, NULL, 8, NULL) == 0, "paste NULL");
        /* Hostile bytes: never a control byte out, never past either buffer */
        srand(99);
        for (int r = 0; r < 200000; r++) {
            uint32_t n = (uint32_t)(rand() % 24), cap = (uint32_t)(rand() % 16);
            char *in = malloc(n + 1u), *b = malloc(cap + 1u);
            char *tight = malloc(n ? n : 1u);
            for (uint32_t i = 0; i < n; i++) tight[i] = (char)(rand() % 3 ? rand() % 64 : rand());
            uint32_t got = nxterm_paste(tight, n, b, cap, &cut);
            int bad = got > cap;
            for (uint32_t i = 0; i < got && !bad; i++) bad = (uint8_t)b[i] < 0x20 || b[i] == 0x7F;
            CHECK(!bad, "hostile paste");
            free(in); free(b); free(tight);
        }
    }

    /* Random bytes, weighted to sequences: feed() checks the line each time */
    {
        static const char pool[] = "\x1b\x1b\x1b[[[]0123456789;;?ABCDGHJKmXP\\\x07\b\r\n\t ab\x80\xC3\xFF";
        tab_t s;
        tab_init(&s);
        srand(12345);
        for (int i = 0; i < 2000000; i++) {
            char c = rand() % 8 ? pool[rand() % (sizeof(pool) - 1)] : (char)rand();
            feed(&s, &c, 1);
        }
        g_checks++;
        free(s.text);
    }

    printf("nxterm_test: %d checks, %d failed\n", g_checks, g_failed);
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
