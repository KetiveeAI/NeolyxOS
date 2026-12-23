/*
 * NeolyxOS - System Settings as its own process
 *
 * The Settings view (shell/views/settings_*.c) run by the view host:
 * /apps/Settings. It is an ordinary user process with no extra rights: it
 * reads what any app may read, and asks the desktop for everything else
 * over the NXBus service "sys.settings" (include/settings_proto.h), which
 * only this program, started by the desktop, may use. Started any other way
 * it opens, says that it cannot reach the desktop, and changes nothing.
 *
 * The window is titled "System Settings" so the dock and the shell find it.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "../viewhost.h"
#include "app_view.h"
#include "nxsyscall.h"
#include "../../shell/views/settings_internal.h"

/* The log call of the libraries this program shares with the desktop. */
void serial_puts(const char *s);
void serial_puts(const char *s) {
    if (s) nx_debug_print(s);
}

static const viewhost_app_t k_settings = {
    .title     = SETTINGS_APP_NAME,
    .width     = 860,
    .height    = 560,
    .resizable = 1,
    .open      = settings_view_open,
    .render    = settings_view_render,
    .key       = settings_view_key,
    .mouse     = settings_view_mouse,
    .scroll    = settings_view_scroll,
    .poll      = sset_poll,
    .poll_ms   = 100,           /* a page the shell asks for shows within this time */
};

/* Entry: RDI = argc, RSI = argv (kernel/src/core/process.c). The kernel
 * enters with RSP 16-byte aligned and no return address, so realign. */
__attribute__((force_align_arg_pointer, noreturn))
void _start(int argc, char **argv) {
    int status = viewhost_run(&k_settings, argc, argv);
    settings_passwords_forget();
    nx_exit(status);
    for (;;) __asm__ volatile("pause");
}
