/*
 * NeolyxOS stream files: pipes, PTY ends, the kernel log and null
 * (kernel-internal)
 *
 * These are the open-file types of docs/kernel/proposals/beta-process-abi.md
 * that are not VFS files: pipe ends (section 6.2), PTY master and slave
 * (section 8, core/nx_pty.c) and the log/null files spawn_ex gives a child
 * with NX_SPAWN_LOG_STDIO (section 7). core/nx_file.c sends read, write and
 * the last close of such a file here.
 *
 * Blocking: a reader or writer that cannot progress sleeps with a short
 * deadline after registering as an I/O waiter; every state change of any
 * stream wakes every waiter, which re-checks (level-triggered, as obj.wait
 * does for channels). A missed wake-up costs at most the deadline.
 *
 * Not part of the user ABI.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_NX_STREAM_H
#define NEOLYX_NX_STREAM_H

#include <stdint.h>
#include "core/nx_fdtab.h"

struct process;

#define NX_PIPE_MAX         256     /* pipes in the system */
#define NX_LOG_LINE_MAX     512     /* log lines are split here */
#define NX_LOG_RATE_BYTES   16384   /* per process per second */

/* ---- Open files that are not VFS files ---- */

/** A new open file of a stream type with one reference, or NULL. */
nx_file_t *nx_file_new_obj(uint32_t type, uint32_t status, void *obj);

/* ---- Waiting ---- */

/**
 * Sleep until a stream changes state (or a short deadline passes).
 * @return 0 after sleeping, -1 when the caller cannot block
 */
int nx_io_sleep(void);

/** Wake every process sleeping in nx_io_sleep(). */
void nx_io_wake_all(void);

/* ---- Pipes (section 6.2) ---- */

/**
 * Create a pipe as two open files (read end, write end), each with one
 * reference. status_extra may hold NX_O_NONBLOCK.
 * @return 0, -ENFILE (256 pipes exist) or -ENOMEM
 */
int nx_pipe_create(uint32_t status_extra, nx_file_t **rd, nx_file_t **wr);

/* Read/write on an end. ubuf is a user pointer already validated for count
 * bytes. Return bytes moved or -errno. */
int64_t nx_pipe_read(nx_file_t *f, uint64_t ubuf, uint64_t count);
int64_t nx_pipe_write(nx_file_t *f, uint64_t ubuf, uint64_t count);

/** Last reference to an end is gone. */
void nx_pipe_release(nx_file_t *f);

/* ---- PTY ends (section 8, core/nx_pty.c) ---- */

int64_t nx_pty_read(nx_file_t *f, uint64_t ubuf, uint64_t count);
int64_t nx_pty_write(nx_file_t *f, uint64_t ubuf, uint64_t count);
void    nx_pty_release(nx_file_t *f);
/* spawn_ex with NX_SPAWN_FG. check: 0, -ENOTTY when f is no PTY end, -EIO when
 * the terminal has hung up. set: make job (the new child's) the foreground job;
 * called with interrupts off before the child is on the ready queue. */
int     nx_pty_fg_check(const nx_file_t *f);
void    nx_pty_fg_set(nx_file_t *f, uint32_t job);
/* After that spawn, before the caller returns to user mode: a Ctrl-C that came
 * before the job existed ends it now. */
void    nx_pty_fg_started(nx_file_t *f);

/* ---- Log and null (section 7, NX_SPAWN_LOG_STDIO) ---- */

/** A null file: reads return 0, writes are dropped. NULL when out of memory. */
nx_file_t *nx_null_file_create(void);

/** A log file for one process: lines go to the kernel log as "[pid name] ".
 *  The pid is set later with nx_log_file_set_owner (spawn_ex creates the
 *  file before the child exists). NULL when out of memory. */
nx_file_t *nx_log_file_create(void);
void nx_log_file_set_owner(nx_file_t *f, uint32_t pid, const char *name);

int64_t nx_log_write(nx_file_t *f, uint64_t ubuf, uint64_t count);
void    nx_log_release(nx_file_t *f);

/** Pipes alive in the system. */
uint32_t nx_pipe_count(void);

/** PTY pairs alive in the system. */
uint32_t nx_pty_count(void);

#endif /* NEOLYX_NX_STREAM_H */
