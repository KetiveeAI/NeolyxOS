/*
 * NeolyxOS Installer - "type ERASE" before a disk is erased.
 * See install_confirm.h.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "core/install_confirm.h"

void install_confirm_init(install_confirm_t *c) {
    if (!c) return;
    c->len = 0;
    c->typed[0] = '\0';
}

/* Letter keys by scancode; positions as on a US keyboard, like the rest of
 * the installer and Setup */
static char letter(uint8_t sc) {
    static const char top[] = "QWERTYUIOP", mid[] = "ASDFGHJKL", low[] = "ZXCVBNM";
    if (sc >= 0x10 && sc < 0x10 + 10) return top[sc - 0x10];
    if (sc >= 0x1E && sc < 0x1E + 9) return mid[sc - 0x1E];
    if (sc >= 0x2C && sc < 0x2C + 7) return low[sc - 0x2C];
    return 0;
}

install_confirm_result_t install_confirm_key(install_confirm_t *c, uint8_t scancode) {
    if (!c || (scancode & 0x80)) return INSTALL_CONFIRM_MORE;   /* release or prefix */
    if (scancode == 0x01) return INSTALL_CONFIRM_BACK;
    if (scancode == 0x0E) {                                     /* Backspace */
        if (c->len > 0) c->typed[--c->len] = '\0';
        return INSTALL_CONFIRM_MORE;
    }
    if (scancode == 0x1C) {                                     /* Enter */
        static const char word[] = INSTALL_CONFIRM_WORD;
        int i = 0;
        while (word[i] && c->typed[i] == word[i]) i++;
        return !word[i] && !c->typed[i] ? INSTALL_CONFIRM_YES : INSTALL_CONFIRM_MORE;
    }
    char ch = letter(scancode);
    if (ch && c->len < INSTALL_CONFIRM_MAX) {
        c->typed[c->len++] = ch;
        c->typed[c->len] = '\0';
    }
    return INSTALL_CONFIRM_MORE;
}
