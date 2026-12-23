/*
 * Host test: the installer's typed confirmation (kernel/src/core/install_confirm.c).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdio.h>
#include <string.h>
#include "core/install_confirm.h"

static int checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

enum { E = 0x12, R = 0x13, A = 0x1E, S = 0x1F, X = 0x2D, ENTER = 0x1C, ESC = 0x01, BS = 0x0E };

static install_confirm_result_t type(install_confirm_t *c, const uint8_t *k, int n) {
    install_confirm_result_t r = INSTALL_CONFIRM_MORE;
    for (int i = 0; i < n && r == INSTALL_CONFIRM_MORE; i++) {
        r = install_confirm_key(c, k[i]);
        if (r == INSTALL_CONFIRM_MORE) CHECK(install_confirm_key(c, k[i] | 0x80) == INSTALL_CONFIRM_MORE);
    }
    return r;
}
#define TYPE(c, ...) type(c, (const uint8_t[]){ __VA_ARGS__ }, (int)sizeof((const uint8_t[]){ __VA_ARGS__ }))

int main(void) {
    install_confirm_t c;
    install_confirm_init(&c);
    CHECK(TYPE(&c, ENTER, ENTER, ENTER) == INSTALL_CONFIRM_MORE);           /* Enter alone never */
    CHECK(TYPE(&c, E, R, A, S, ENTER) == INSTALL_CONFIRM_MORE);             /* too short */
    CHECK(TYPE(&c, E, ENTER) == INSTALL_CONFIRM_YES);                       /* now complete */
    CHECK(strcmp(c.typed, "ERASE") == 0);
    install_confirm_init(&c);
    CHECK(TYPE(&c, E, R, A, S, E, E, ENTER) == INSTALL_CONFIRM_MORE);       /* too long */
    CHECK(TYPE(&c, BS, ENTER) == INSTALL_CONFIRM_YES);
    install_confirm_init(&c);
    CHECK(TYPE(&c, X, E, R, A, S, E, ENTER) == INSTALL_CONFIRM_MORE);       /* another word */
    CHECK(TYPE(&c, ESC) == INSTALL_CONFIRM_BACK);
    install_confirm_init(&c);
    CHECK(TYPE(&c, BS, BS, BS) == INSTALL_CONFIRM_MORE && c.len == 0);
    for (int i = 0; i < 100; i++) (void)install_confirm_key(&c, A);
    CHECK(c.len == INSTALL_CONFIRM_MAX && c.typed[c.len] == '\0');
    install_confirm_init(&c);
    for (int sc = 0; sc < 256; sc++) (void)install_confirm_key(&c, (uint8_t)sc);    /* no overrun */
    CHECK(c.len >= 0 && c.len <= INSTALL_CONFIRM_MAX && c.typed[c.len] == '\0');
    install_confirm_init(&c);
    CHECK(TYPE(&c, 0xE0, E, 0xE0, R, A, S, E, ENTER) == INSTALL_CONFIRM_YES);       /* prefixes are no letters */
    CHECK(install_confirm_key(0, ENTER) == INSTALL_CONFIRM_MORE);
    printf("[install_confirm_test] %d checks, %d failed: %s\n", checks, failed, failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
