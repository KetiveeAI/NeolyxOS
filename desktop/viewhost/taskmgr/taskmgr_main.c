/*
 * NeolyxOS - Task Manager as its own process
 *
 * The Task Manager view (shell/views/taskmgr_view.c) run by the view host:
 * /apps/TaskManager. It reads the kernel through nxproc (lib/nxproc.c):
 * info (50) and mem.stats (156) today. It has no rights over other
 * processes: ending one needs the proc.kill call (beta-process-abi.md
 * section 9), which this kernel does not have yet, and the kernel will
 * decide who may end whom.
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
