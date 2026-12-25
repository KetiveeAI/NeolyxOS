/*
 * NeolyxOS - What the kernel does when the desktop process ends
 *
 * The desktop is also the window server and the lock screen, so without it
 * nobody can do anything. A kernel thread, "desktopd", notices that it ended,
 * clears the screen, lets the apps save and exit, ends the ones that are left
 * and starts the desktop again from the image the boot loader left in memory.
 * It comes up as after switching the computer on: with the sign-in screen.
 *
 * After 3 restarts in 5 minutes one line of text stays instead: press R to
 * restart the computer, or S for NeolyxOS Rescue without a restart. Only R is
 * offered when Rescue itself keeps stopping, when an app could not be ended,
 * and when the image has changed or the start fails.
 *
 * A desktop that runs but asks for no input for 10 seconds gets a line in the
 * log, and another when it asks again. It is never ended for that.
 *
 * Plan: docs/kernel/proposals/desktop-crash-recovery.md (steps 3 to 6).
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

/* A system process calls input.poll (nx_input.c). Does nothing unless it is
 * the desktop. */
void desktop_supervisor_input_asked(const struct process *proc);

#endif /* NEOLYX_DESKTOP_SUPERVISOR_H */
