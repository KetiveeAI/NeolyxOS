/*
 * NeolyxOS - What the kernel does when the desktop process ends
 *
 * The desktop is also the window server and the lock screen, so without it
 * nobody can do anything. A kernel thread, "desktopd", notices that it ended,
 * clears the screen, lets the apps save and exit, ends the ones that are left
 * and shows one line of text: press R to restart the computer.
 *
 * Plan: docs/kernel/proposals/desktop-crash-recovery.md. This is step 3; the
 * desktop is not started again yet (step 4).
 *
 * No GUI: the text is drawn by the boot log's own text screen.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NEOLYX_DESKTOP_SUPERVISOR_H
#define NEOLYX_DESKTOP_SUPERVISOR_H

#include <stdint.h>

struct process;

/*
 * Watch the desktop, which was just started as PID @pid, and create the
 * thread. Call once, before the scheduler runs.
 * Returns 0, or -1 (logged): the desktop runs, but nobody watches it.
 */
int desktop_supervisor_start(uint32_t pid);

/*
 * A process is ending, for whatever reason (process.c, terminate()). Does
 * nothing unless it is the desktop. Only notes it and wakes the thread: the
 * caller is in the middle of ending the process.
 */
void desktop_supervisor_process_ended(const struct process *proc, int exit_code);

#endif /* NEOLYX_DESKTOP_SUPERVISOR_H */
