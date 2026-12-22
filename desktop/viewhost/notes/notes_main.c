/*
 * NeolyxOS - Notes (the text editor) as its own process
 *
 * The Notes view (shell/views/notes_view.c) run by the view host:
 * /apps/Notes [file]. argv[1], and every OPEN_PATH the shell sends later
 * (window protocol 1.1: a text file opened in Files, a desktop icon, an
 * NXBus "open"), opens that file. The window is titled "Notes" so the
 * dock and app drawer find it; "Text Editor" is an alias for it.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "../viewhost.h"
#include "app_view.h"
#include "nxsyscall.h"

/* "Show in Path" asks the shell to show the folder in Files. */
int path_view_open_at(const char *path) {
    if (!path || path[0] != '/') return -1;
    return viewhost_shell_open(path);
}

static const viewhost_app_t k_notes = {
    .title     = "Notes",
    .width     = 820,
    .height    = 520,
    .resizable = 1,
    .open      = notes_view_open,
    .render    = notes_view_render,
    .key       = notes_view_key,
    .mouse     = notes_view_mouse,
    .scroll    = notes_view_scroll,
    .open_path = notes_view_open_file,
    .close     = notes_view_close,
    .server_error = notes_view_server_error,
};

/* Entry: RDI = argc, RSI = argv (kernel/src/core/process.c). The kernel
 * enters with RSP 16-byte aligned and no return address, so realign. */
__attribute__((force_align_arg_pointer, noreturn))
void _start(int argc, char **argv) {
    int status = viewhost_run(&k_notes, argc, argv);
    nx_exit(status);
    for (;;) __asm__ volatile("pause");
}
