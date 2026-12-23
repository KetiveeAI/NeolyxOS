/*
 * NeolyxOS Installer - "type ERASE" before a disk is erased
 *
 * The boot menu offers the installer without a password, so one more thing
 * than Enter has to be meant (docs/kernel/proposals/boot-menu-password.md).
 * Pure logic on PS/2 set 1 scancodes; tests/host/install_confirm_test.c.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_INSTALL_CONFIRM_H
#define NEOLYX_INSTALL_CONFIRM_H

#include <stdint.h>

#define INSTALL_CONFIRM_WORD "ERASE"
#define INSTALL_CONFIRM_MAX  8

typedef struct {
    char typed[INSTALL_CONFIRM_MAX + 1];    /* capital letters, always terminated */
    int  len;
} install_confirm_t;

typedef enum {
    INSTALL_CONFIRM_MORE = 0,   /* go on typing */
    INSTALL_CONFIRM_YES,        /* the word, then Enter */
    INSTALL_CONFIRM_BACK        /* Esc */
} install_confirm_result_t;

void install_confirm_init(install_confirm_t *c);
/* One scancode as the keyboard sends it, releases included. */
install_confirm_result_t install_confirm_key(install_confirm_t *c, uint8_t scancode);

#endif /* NEOLYX_INSTALL_CONFIRM_H */
