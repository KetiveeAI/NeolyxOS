/*
 * NeolyxOS pseudo-terminals: pty.open (60) to pty.set_fg (65)
 *
 * Spec: docs/kernel/proposals/beta-process-abi.md, section 8
 * (approved by the owner 2026-11-01; implementation approved 2026-12-07).
 *
 * A PTY pair is one nx_pty_t with two open files: the master (Terminal)
 * and the slave (the shell and its jobs, as fds 0-2 through spawn_ex). The
 * terminal rules - line editing, echo, CR/LF, Ctrl-C detection - are in
 * core/nx_ldisc.c (host-tested by tests/host/nx_ldisc_test.c); this file
 * moves bytes between user memory and the line discipline, blocks, ends the
 * foreground job on Ctrl-C (130) and on hang-up (129), and logs.
 *
 *   master write -> nx_ldisc_input        slave read  -> nx_ldisc_read
 *   slave write  -> nx_ldisc_output       master read -> nx_ldisc_read_output
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/nx_pty.h"
#include "core/nx_proc.h"
#include "core/nx_stream.h"
#include "core/nx_file.h"
#include "core/nx_ldisc.h"
#include "core/process.h"
#include "core/syscall.h"
#include "mm/kheap.h"

extern void serial_puts(const char *s);
extern uint64_t nx_stream_page_alloc(void);
extern void nx_stream_page_free(uint64_t p);

#define BOUNCE 256

typedef struct nx_pty {
    int32_t       index;          /* pty<N> in logs, slot in g_ptys */
    nx_ldisc_t    ld;
    uint64_t      in_page;        /* slave input ring storage */
    uint64_t      out_page;       /* master output ring storage */
    uint8_t       master_open;    /* the master's open file exists */
    uint8_t       slave_open;
    uint32_t      fg_job;         /* 0 = none */
    uint8_t       intr_pending;   /* a Ctrl-C found no program to end */
    nx_pty_size_t size;
    uint32_t      creator_pid;    /* NX_PTY_PROC_MAX accounting */
    uint64_t      creator_start;
} nx_pty_t;

static nx_pty_t *g_ptys[NX_PTY_MAX];

/* ============ Helpers ============ */

static void log_dec(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    if (v == 0) buf[--i] = '0';
    while (v > 0 && i > 0) { buf[--i] = (char)('0' + (v % 10)); v /= 10; }
    serial_puts(&buf[i]);
}

static void pty_log(const nx_pty_t *t, const char *msg) {
    serial_puts("[PTY] pty");
    log_dec(t ? (uint64_t)t->index : 0);
    serial_puts(" ");
    serial_puts(msg);
}

static int is_pty(const nx_file_t *f) {
    return f && (f->type == NX_FD_TYPE_PTY_MASTER || f->type == NX_FD_TYPE_PTY_SLAVE) && f->obj;
}

static nx_pty_t *pty_of_fd(int64_t fd, int64_t *err) {
    nx_file_t *f = nx_fd_get(process_current(), fd);
    if (!f) { *err = -EBADF; return NULL; }
    if (!is_pty(f)) { *err = -ENOTTY; return NULL; }
    return (nx_pty_t *)f->obj;
}

static int proc_alive(const process_t *p) {
    return p && p->state != PROC_STATE_ZOMBIE && p->state != PROC_STATE_DEAD;
}

/*
 * End every non-system process of job J with status code. Never ends the
 * caller (Terminal is not in the job it controls). Returns how many ended.
 */
static uint32_t end_job(uint32_t job, int code) {
    if (job == 0) return 0;
    process_t *self = process_current();
    uint32_t n = 0;
    for (uint32_t pid = 1; pid < MAX_PROCESSES; pid++) {
        process_t *p = process_get(pid);
        if (!proc_alive(p) || p == self || p->job != job) continue;
        if (p->flags & (PROC_FLAG_SYSTEM | PROC_FLAG_KERNEL)) continue;
        if (process_end(p, code) == 0) n++;
    }
    return n;
}

/*
 * Ctrl-C. When no program is there to end, it is kept for the job that becomes
 * the foreground job next: a shell may be about to start it. It is forgotten
 * when the slave reads input typed after it, or when a process sets no job or
 * its own (pty.set_fg, NX_SPAWN_FG), so it never ends a later command.
 */
static void interrupt_fg(nx_pty_t *t) {
    uint32_t n = end_job(t->fg_job, NX_STATUS_INTERRUPT);
    t->intr_pending = (n == 0);
    pty_log(t, "Ctrl-C: ended job ");
    log_dec(t->fg_job);
    serial_puts(" (");
    log_dec(n);
    serial_puts(n ? " processes)\n" : " processes), kept for the next job\n");
}

/* The foreground job has just been set to a job of process p. */
static void deliver_kept_interrupt(nx_pty_t *t, const process_t *p) {
    if (!t->intr_pending) return;
    t->intr_pending = 0;
    if (t->fg_job != 0 && p && t->fg_job != p->job) {
        interrupt_fg(t);
        t->intr_pending = 0;            /* used up, whatever it found */
    }
}

uint32_t nx_pty_count(void) {
    uint32_t n = 0;
    for (int i = 0; i < NX_PTY_MAX; i++) if (g_ptys[i]) n++;
    return n;
}

static void free_pty(nx_pty_t *t) {
    if (t->index >= 0 && t->index < NX_PTY_MAX && g_ptys[t->index] == t) g_ptys[t->index] = NULL;
    nx_stream_page_free(t->in_page);
    nx_stream_page_free(t->out_page);
    pty_log(t, "freed\n");
    kfree(t);
}

/* ============ Read and write ============ */

int64_t nx_pty_read(nx_file_t *f, uint64_t ubuf, uint64_t count) {
    if (!is_pty(f)) return -EBADF;
    nx_pty_t *t = (nx_pty_t *)f->obj;
    if (count == 0) return 0;
    uint8_t bounce[BOUNCE];
    uint32_t want = count > BOUNCE ? BOUNCE : (uint32_t)count;

    for (;;) {
        if (f->type == NX_FD_TYPE_PTY_MASTER) {
            /* Program output and echo, as much as is there (in pieces) */
            uint64_t done = 0;
            while (done < count) {
                uint32_t w = (count - done > BOUNCE) ? BOUNCE : (uint32_t)(count - done);
                uint32_t n = nx_ldisc_read_output(&t->ld, bounce, w);
                if (n == 0) break;
                if (syscall_copy_to_user((void *)(ubuf + done), bounce, n) != 0) {
                    nx_io_wake_all();
                    return -EFAULT;
                }
                done += n;
            }
            if (done) { nx_io_wake_all(); return (int64_t)done; }
            if (!t->slave_open) return 0;               /* slave gone: end of file */
        } else {
            int32_t n = nx_ldisc_read(&t->ld, bounce, want);
            if (n >= 0) {
                if (n > 0) t->intr_pending = 0;     /* typed after the Ctrl-C */
                if (n > 0 && syscall_copy_to_user((void *)ubuf, bounce, (uint32_t)n) != 0) {
                    nx_io_wake_all();
                    return -EFAULT;
                }
                nx_io_wake_all();                        /* room for typing */
                return n;                                /* 0: Ctrl-D */
            }
            if (!t->master_open) return 0;               /* hang-up */
        }
        if (f->status & NX_O_NONBLOCK) return -EAGAIN;
        if (nx_io_sleep() != 0) return -EAGAIN;
        /* The pair may have lost its other side while we slept; f->obj is
         * kept until this file's own last close, so t is still valid. */
    }
}

int64_t nx_pty_write(nx_file_t *f, uint64_t ubuf, uint64_t count) {
    if (!is_pty(f)) return -EBADF;
    nx_pty_t *t = (nx_pty_t *)f->obj;
    if (count == 0) return 0;
    uint8_t bounce[BOUNCE];
    uint64_t done = 0;
    int is_master = (f->type == NX_FD_TYPE_PTY_MASTER);

    while (done < count) {
        if (!is_master && !t->master_open) return done ? (int64_t)done : -EIO;

        uint32_t want = (count - done > BOUNCE) ? BOUNCE : (uint32_t)(count - done);
        if (syscall_copy_from_user(bounce, (const void *)(ubuf + done), want) != 0) {
            return done ? (int64_t)done : -EFAULT;
        }

        uint32_t used;
        if (is_master) {
            uint32_t ev = 0;
            used = nx_ldisc_input(&t->ld, bounce, want, &ev);
            if (ev & NX_LDISC_EV_INTR) interrupt_fg(t);
        } else {
            used = nx_ldisc_output(&t->ld, bounce, want);
        }
        done += used;
        if (used) nx_io_wake_all();
        if (used == want) continue;

        /* Full: the other side must read first */
        if (is_master && !t->slave_open) return done ? (int64_t)done : -EIO;
        if (f->status & NX_O_NONBLOCK) return done ? (int64_t)done : -EAGAIN;
        if (nx_io_sleep() != 0) return done ? (int64_t)done : -EAGAIN;
    }
    return (int64_t)done;
}

void nx_pty_release(nx_file_t *f) {
    if (!is_pty(f)) return;
    nx_pty_t *t = (nx_pty_t *)f->obj;
    f->obj = NULL;

    if (f->type == NX_FD_TYPE_PTY_MASTER) {
        t->master_open = 0;
        /* Nobody will read the output; the foreground job hangs up */
        uint8_t sink[BOUNCE];
        while (nx_ldisc_read_output(&t->ld, sink, sizeof(sink)) > 0) { }
        uint32_t job = t->fg_job;
        t->fg_job = 0;
        uint32_t n = end_job(job, NX_STATUS_HANGUP);
        pty_log(t, "master closed");
        if (job) {
            serial_puts(": ended job ");
            log_dec(job);
            serial_puts(" (");
            log_dec(n);
            serial_puts(" processes)");
        }
        serial_puts("\n");
    } else {
        t->slave_open = 0;
        pty_log(t, "slave closed\n");
    }
    nx_io_wake_all();
    if (!t->master_open && !t->slave_open) free_pty(t);
}

/* ============ Foreground job at spawn (NX_SPAWN_FG) ============ */

int nx_pty_fg_check(const nx_file_t *f) {
    if (!is_pty(f)) return -ENOTTY;
    /* After a hang-up nothing could end the new job any more */
    return ((const nx_pty_t *)f->obj)->master_open ? 0 : -EIO;
}

/* The job is the new child's, so the rule of pty.set_fg (own or a child's
 * job, through an fd the caller holds) is met by construction. */
void nx_pty_fg_set(nx_file_t *f, uint32_t job) {
    if (nx_pty_fg_check(f) != 0) return;
    ((nx_pty_t *)f->obj)->fg_job = job;
}

/* Not in nx_pty_fg_set: there the child is not on the ready queue yet, and
 * ending a process takes it off that queue. */
void nx_pty_fg_started(nx_file_t *f) {
    if (is_pty(f)) deliver_kept_interrupt((nx_pty_t *)f->obj, process_current());
}

/* ============ Syscalls ============ */

/* int pty_open(int32_t fds[2], uint32_t flags) */
int64_t sys_pty_open_impl(uint64_t ufds, uint64_t flags, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    if (!proc) return -EPERM;
    if (flags & ~(uint64_t)(NX_O_CLOEXEC | NX_O_NONBLOCK)) return -EINVAL;
    if (syscall_validate_ptr((void *)ufds, 2 * sizeof(int32_t), 1) != 0) return -EFAULT;

    /* Limits before anything is created */
    int slot = -1;
    uint32_t mine = 0;
    for (int i = 0; i < NX_PTY_MAX; i++) {
        nx_pty_t *t = g_ptys[i];
        if (!t) { if (slot < 0) slot = i; continue; }
        if (t->creator_pid == proc->pid && t->creator_start == proc->start_time) mine++;
    }
    if (slot < 0) {
        serial_puts("[PTY] system limit of 32 PTY pairs reached\n");
        return -ENFILE;
    }
    if (mine >= NX_PTY_PROC_MAX) return -EMFILE;
    nx_fdtab_t *tab = nx_fd_table(proc, 1);
    if (!tab) return -ENOMEM;
    uint32_t free_fds = 0;
    for (int fd = NX_FD_FIRST_AUTO; fd < NX_FD_MAX; fd++) if (!tab->e[fd].file) free_fds++;
    if (free_fds < 2) return -EMFILE;

    nx_pty_t *t = (nx_pty_t *)kzalloc(sizeof(nx_pty_t));
    if (!t) return -ENOMEM;
    t->index = slot;
    t->in_page = nx_stream_page_alloc();
    t->out_page = t->in_page ? nx_stream_page_alloc() : 0;
    if (!t->in_page || !t->out_page) {
        nx_stream_page_free(t->in_page);
        kfree(t);
        return -ENOMEM;
    }
    if (nx_ldisc_init(&t->ld, (uint8_t *)t->in_page, NX_PTY_BUF,
                      (uint8_t *)t->out_page, NX_PTY_BUF, NX_LDISC_MODE_DEFAULT) != 0) {
        nx_stream_page_free(t->in_page);
        nx_stream_page_free(t->out_page);
        kfree(t);
        return -ENOMEM;
    }
    t->size.rows = NX_PTY_ROWS_DEFAULT;
    t->size.cols = NX_PTY_COLS_DEFAULT;
    t->creator_pid = proc->pid;
    t->creator_start = proc->start_time;

    uint32_t nb = (uint32_t)flags & NX_O_NONBLOCK;
    uint32_t fdf = (flags & NX_O_CLOEXEC) ? NX_FD_CLOEXEC : 0;
    nx_file_t *m = nx_file_new_obj(NX_FD_TYPE_PTY_MASTER, NX_O_RDWR | nb, t);
    nx_file_t *s = m ? nx_file_new_obj(NX_FD_TYPE_PTY_SLAVE, NX_O_RDWR | nb, t) : NULL;
    if (!m || !s) {
        if (m) { m->obj = NULL; nx_file_unref(m); }
        nx_stream_page_free(t->in_page);
        nx_stream_page_free(t->out_page);
        kfree(t);
        return -ENOMEM;
    }
    t->master_open = 1;
    t->slave_open = 1;
    g_ptys[slot] = t;

    int32_t mfd = nx_fd_install(proc, m, fdf, NX_FD_FIRST_AUTO);
    int32_t sfd = mfd >= 0 ? nx_fd_install(proc, s, fdf, NX_FD_FIRST_AUTO) : -EMFILE;
    if (mfd < 0 || sfd < 0) {
        /* Cannot happen after the free-fd check; undo cleanly anyway */
        if (mfd >= 0) nx_fd_close(proc, mfd); else nx_file_unref(m);
        nx_file_unref(s);
        return -EMFILE;
    }
    int32_t out[2] = { mfd, sfd };
    if (syscall_copy_to_user((void *)ufds, out, sizeof(out)) != 0) {
        nx_fd_close(proc, mfd);
        nx_fd_close(proc, sfd);
        return -EFAULT;
    }

    serial_puts("[PTY] pty");
    log_dec((uint64_t)slot);
    serial_puts(" opened by PID ");
    log_dec(proc->pid);
    serial_puts(" (master fd ");
    log_dec((uint64_t)mfd);
    serial_puts(", slave fd ");
    log_dec((uint64_t)sfd);
    serial_puts(")\n");
    return 0;
}

/* int pty_set_size(int32_t fd, const nx_pty_size_t *size) */
int64_t sys_pty_set_size_impl(uint64_t fd, uint64_t usize, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    int64_t err = 0;
    nx_pty_t *t = pty_of_fd((int64_t)fd, &err);
    if (!t) return err;
    nx_pty_size_t sz;
    if (syscall_copy_from_user(&sz, (const void *)usize, sizeof(sz)) != 0) return -EFAULT;
    if (sz.rows < 1 || sz.rows > NX_PTY_DIM_MAX || sz.cols < 1 || sz.cols > NX_PTY_DIM_MAX) {
        return -EINVAL;
    }
    t->size = sz;
    /* NX_SIGNAL_RESIZED for obj.wait (section 4.5) is not implemented yet */
    return 0;
}

/* int pty_get_size(int32_t fd, nx_pty_size_t *size) */
int64_t sys_pty_get_size_impl(uint64_t fd, uint64_t usize, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    int64_t err = 0;
    nx_pty_t *t = pty_of_fd((int64_t)fd, &err);
    if (!t) return err;
    if (syscall_copy_to_user((void *)usize, &t->size, sizeof(t->size)) != 0) return -EFAULT;
    return 0;
}

/* int pty_set_mode(int32_t fd, uint32_t mode) */
int64_t sys_pty_set_mode_impl(uint64_t fd, uint64_t mode, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    int64_t err = 0;
    nx_pty_t *t = pty_of_fd((int64_t)fd, &err);
    if (!t) return err;
    if (mode & ~(uint64_t)NX_PTY_MODE_ALL) return -EINVAL;
    if (nx_ldisc_set_mode(&t->ld, (uint32_t)mode) != 0) return -EINVAL;
    nx_io_wake_all();       /* leaving canonical mode can make data readable */
    return 0;
}

/* int64_t pty_get_mode(int32_t fd) */
int64_t sys_pty_get_mode_impl(uint64_t fd, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    int64_t err = 0;
    nx_pty_t *t = pty_of_fd((int64_t)fd, &err);
    if (!t) return err;
    return (int64_t)t->ld.mode;
}

/* int pty_set_fg(int32_t fd, uint32_t job) */
int64_t sys_pty_set_fg_impl(uint64_t fd, uint64_t job, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    process_t *proc = process_current();
    if (!proc) return -EPERM;
    int64_t err = 0;
    nx_pty_t *t = pty_of_fd((int64_t)fd, &err);
    if (!t) return err;
    if (job > 0xFFFFFFFFULL) return -EINVAL;

    uint32_t j = (uint32_t)job;
    int ok = (j == 0 || j == proc->job);
    for (uint32_t pid = 1; !ok && pid < MAX_PROCESSES; pid++) {
        process_t *c = process_get(pid);
        if (proc_alive(c) && c->ppid == proc->pid && c->job == j) ok = 1;
    }
    if (!ok) {
        serial_puts("[PTY] DENIED pty.set_fg by PID ");
        log_dec(proc->pid);
        serial_puts(": job ");
        log_dec(j);
        serial_puts(" is not the caller's or a child's (-EPERM)\n");
        return -EPERM;
    }
    t->fg_job = j;
    deliver_kept_interrupt(t, proc);
    return 0;
}
