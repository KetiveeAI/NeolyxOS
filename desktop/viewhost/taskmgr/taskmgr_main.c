/*
 * NeolyxOS - Task Manager as its own process
 *
 * The Task Manager view (shell/views/taskmgr_view.c) run by the view host:
 * /apps/TaskManager. It reads the kernel through nxproc (lib/nxproc.c):
 * info (50), mem.stats (156), sys.stats and proc.* (52-56). It is an
 * ordinary user process: the only thing that lets it end or lower other
 * apps is NX_SPAWN_GRANT_PROC_ADMIN, which the desktop sets when it starts
 * this program and nobody else can (beta-process-abi.md section 9.6).
 * Started any other way it still lists processes, but the kernel refuses
 * to end them.
 *
 * The window is titled "Task Manager" so the dock, Ctrl+Shift+Esc and
 * Settings find it.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "../viewhost.h"
#include "app_view.h"
#include "nxsyscall.h"

static const viewhost_app_t k_taskmgr = {
    .title     = "Task Manager",
    .width     = 780,
    .height    = 560,
    .resizable = 1,
    .open      = taskmgr_view_open,
    .render    = taskmgr_view_render,
    .key       = taskmgr_view_key,
    .mouse     = taskmgr_view_mouse,
    .scroll    = taskmgr_view_scroll,
    .server_error = taskmgr_view_server_error,
};

/* Entry: RDI = argc, RSI = argv (kernel/src/core/process.c). The kernel
 * enters with RSP 16-byte aligned and no return address, so realign. */
__attribute__((force_align_arg_pointer, noreturn))
void _start(int argc, char **argv) {
    int status = viewhost_run(&k_taskmgr, argc, argv);
    nx_exit(status);
    for (;;) __asm__ volatile("pause");
}
