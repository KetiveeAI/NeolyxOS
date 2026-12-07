/*
 * NeolyxOS stream files: I/O waiting, pipes (16), log and null files
 *
 * Spec: docs/kernel/proposals/beta-process-abi.md, sections 6.2 and 7
 * (approved by the owner 2026-11-01; implementation approved 2026-12-07).
 * See core/nx_stream.h for the model.
 *
 * Every user buffer is validated by the caller (core/nx_file.c) and still
 * copied with syscall_copy_*_user through a small bounce buffer, so a
 * mapping that changes while a process sleeps is caught as -EFAULT rather
 * than a kernel fault.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/nx_stream.h"
#include "core/nx_file.h"
#include "core/nx_ring.h"
#include "core/process.h"
#include "core/syscall.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "mm/addrspace.h"

extern void serial_puts(const char *s);
extern void serial_putc(char c);
extern uint64_t pit_get_ticks(void);

#define IO_WAITERS      64
#define IO_SLEEP_TICKS  100      /* fallback deadline (ms): a missed wake costs this */
#define BOUNCE          512
#define IDENTITY_LIMIT  0x100000000ULL

/* ============ Helpers ============ */

static void log_dec(uint64_t v) {
    char buf[21];
    int i = 20;
    buf[i] = '\0';
    if (v == 0) buf[--i] = '0';
    while (v > 0 && i > 0) { buf[--i] = (char)('0' + (v % 10)); v /= 10; }
    serial_puts(&buf[i]);
}

static inline uint64_t irq_save(void) {
    uint64_t f;
    __asm__ volatile("pushfq; popq %0; cli" : "=r"(f) : : "memory");
    return f;
}

static inline void irq_restore(uint64_t f) {
    __asm__ volatile("pushq %0; popfq" : : "r"(f) : "memory", "cc");
}

/*
 * One zeroed 4 KiB frame the kernel reaches through its identity map and
 * that can never be a user-window address. 0 when none is available.
 */
uint64_t nx_stream_page_alloc(void) {
    uint64_t p = pmm_alloc_page();
    if (!p) return 0;
    if (p + PAGE_SIZE > IDENTITY_LIMIT ||
        (p < USER_WINDOW_END && p + PAGE_SIZE > USER_WINDOW_BASE)) {
        serial_puts("[PIPE] WARNING: frame outside the kernel identity map refused\n");
        pmm_free_page(p);
        return 0;
    }
    uint64_t *q = (uint64_t *)p;
    for (uint32_t i = 0; i < PAGE_SIZE / 8; i++) q[i] = 0;
    return p;
}

void nx_stream_page_free(uint64_t p) {
    if (!p) return;
    /* Clear before returning: the page held another process's data */
    uint64_t *q = (uint64_t *)p;
    for (uint32_t i = 0; i < PAGE_SIZE / 8; i++) q[i] = 0;
    pmm_free_page(p);
}

/* ============ Waiting ============ */

typedef struct {
    uint32_t pid;           /* 0 = free */
    uint64_t start;         /* process start tick: guards against PID reuse */
} io_waiter_t;

static io_waiter_t g_waiters[IO_WAITERS];

int nx_io_sleep(void) {
    process_t *self = process_current();
    if (!self) return -1;

    uint64_t irq = irq_save();
    int slot = -1;
    for (int i = 0; i < IO_WAITERS; i++) {
        if (g_waiters[i].pid == 0) { slot = i; break; }
    }
    if (slot >= 0) {
        g_waiters[slot].pid = self->pid;
        g_waiters[slot].start = self->start_time;
    }
    /* With no free slot the deadline alone wakes us (polling, never lost) */
    uint64_t deadline = pit_get_ticks() + (slot >= 0 ? IO_SLEEP_TICKS : 10);
    int rc = process_sleep_until(deadline);
    if (slot >= 0) g_waiters[slot].pid = 0;
    irq_restore(irq);
    return rc;
}

void nx_io_wake_all(void) {
    uint64_t irq = irq_save();
    for (int i = 0; i < IO_WAITERS; i++) {
        if (g_waiters[i].pid == 0) continue;
        process_t *p = process_get(g_waiters[i].pid);
        if (p && p->start_time == g_waiters[i].start && p->state == PROC_STATE_SLEEPING) {
            process_wake_sleeper(p);
        }
        /* The slot is freed by the sleeper when it runs again; a process
         * that died while sleeping leaves a slot that no longer matches. */
        if (!p || p->start_time != g_waiters[i].start ||
            p->state == PROC_STATE_ZOMBIE || p->state == PROC_STATE_DEAD) {
            g_waiters[i].pid = 0;
        }
    }
    irq_restore(irq);
}

/* ============ Pipes ============ */

typedef struct nx_pipe {
    nx_ring_t ring;
    uint64_t  page;
    uint8_t   read_open;     /* the read end's open file exists */
    uint8_t   write_open;
} nx_pipe_t;

static uint32_t g_pipes;

uint32_t nx_pipe_count(void) { return g_pipes; }

int nx_pipe_create(uint32_t status_extra, nx_file_t **rd, nx_file_t **wr) {
    if (!rd || !wr) return -EINVAL;
    *rd = *wr = NULL;
    if (g_pipes >= NX_PIPE_MAX) {
        serial_puts("[PIPE] system limit of 256 pipes reached\n");
        return -ENFILE;
    }
    nx_pipe_t *p = (nx_pipe_t *)kzalloc(sizeof(nx_pipe_t));
    if (!p) return -ENOMEM;
    p->page = nx_stream_page_alloc();
    if (!p->page) { kfree(p); return -ENOMEM; }
    nx_ring_init(&p->ring, (uint8_t *)p->page, NX_PIPE_BUF);

    uint32_t nb = status_extra & NX_O_NONBLOCK;
    nx_file_t *r = nx_file_new_obj(NX_FD_TYPE_PIPE_READ, NX_O_RDONLY | nb, p);
    nx_file_t *w = r ? nx_file_new_obj(NX_FD_TYPE_PIPE_WRITE, NX_O_WRONLY | nb, p) : NULL;
    if (!r || !w) {
        /* Free directly: the release hooks would count a pipe never counted */
        if (r) { r->obj = NULL; nx_file_unref(r); }
        nx_stream_page_free(p->page);
        kfree(p);
        return -ENOMEM;
    }
    p->read_open = 1;
    p->write_open = 1;
    g_pipes++;
    *rd = r;
    *wr = w;
    return 0;
}

int64_t nx_pipe_read(nx_file_t *f, uint64_t ubuf, uint64_t count) {
    nx_pipe_t *p = f ? (nx_pipe_t *)f->obj : NULL;
    if (!p || f->type != NX_FD_TYPE_PIPE_READ) return -EBADF;
    if (count == 0) return 0;

    uint8_t bounce[BOUNCE];
    for (;;) {
        if (nx_ring_used(&p->ring) > 0) {
            uint64_t done = 0;
            while (done < count && nx_ring_used(&p->ring) > 0) {
                uint32_t want = (count - done > BOUNCE) ? BOUNCE : (uint32_t)(count - done);
                uint32_t n = nx_ring_read(&p->ring, bounce, want);
                if (n == 0) break;
                if (syscall_copy_to_user((void *)(ubuf + done), bounce, n) != 0) {
                    nx_io_wake_all();
                    return -EFAULT;
                }
                done += n;
            }
            nx_io_wake_all();                  /* room for writers */
            return (int64_t)done;
        }
        if (!p->write_open) return 0;          /* end of file */
        if (f->status & NX_O_NONBLOCK) return -EAGAIN;
        if (nx_io_sleep() != 0) return -EAGAIN;
    }
}

int64_t nx_pipe_write(nx_file_t *f, uint64_t ubuf, uint64_t count) {
    nx_pipe_t *p = f ? (nx_pipe_t *)f->obj : NULL;
    if (!p || f->type != NX_FD_TYPE_PIPE_WRITE) return -EBADF;
    if (count == 0) return 0;

    int atomic = count <= NX_PIPE_BUF;
    uint64_t done = 0;
    uint8_t bounce[BOUNCE];

    while (done < count) {
        if (!p->read_open) {
            return done ? (int64_t)done : -EPIPE;
        }
        uint32_t room = nx_ring_free(&p->ring);
        /* Writes up to NX_PIPE_BUF go in whole, never interleaved */
        int fits = atomic ? (room >= count) : (room > 0);
        if (!fits) {
            if (f->status & NX_O_NONBLOCK) {
                return done ? (int64_t)done : -EAGAIN;
            }
            if (nx_io_sleep() != 0) return done ? (int64_t)done : -EAGAIN;
            continue;
        }
        /* Copy as much as fits now; with atomic writes that is all of it */
        while (done < count && nx_ring_free(&p->ring) > 0) {
            uint32_t want = nx_ring_free(&p->ring);
            if (want > BOUNCE) want = BOUNCE;
            if (want > count - done) want = (uint32_t)(count - done);
            if (syscall_copy_from_user(bounce, (const void *)(ubuf + done), want) != 0) {
                nx_io_wake_all();
                return done ? (int64_t)done : -EFAULT;
            }
            uint32_t n = nx_ring_write(&p->ring, bounce, want);
            done += n;
            if (n < want) break;
        }
        nx_io_wake_all();                      /* data for readers */
        if ((f->status & NX_O_NONBLOCK) && done < count) {
            if (nx_ring_free(&p->ring) == 0) return (int64_t)done;
        }
    }
    return (int64_t)done;
}

void nx_pipe_release(nx_file_t *f) {
    nx_pipe_t *p = f ? (nx_pipe_t *)f->obj : NULL;
    if (!p) return;
    if (f->type == NX_FD_TYPE_PIPE_READ) p->read_open = 0;
    else p->write_open = 0;
    f->obj = NULL;
    nx_io_wake_all();                          /* the other end sees the close */
    if (!p->read_open && !p->write_open) {
        nx_stream_page_free(p->page);
        kfree(p);
        if (g_pipes) g_pipes--;
    }
}

/* ============ Null ============ */

nx_file_t *nx_null_file_create(void) {
    return nx_file_new_obj(NX_FD_TYPE_NULL, NX_O_RDWR, NULL);
}

/* ============ Kernel log ============ */

typedef struct {
    uint32_t pid;
    char     name[24];
    char     line[NX_LOG_LINE_MAX];
    uint32_t len;
    uint64_t window_start;     /* tick the current one-second window began */
    uint32_t window_bytes;
    uint64_t dropped;
} nx_logf_t;

nx_file_t *nx_log_file_create(void) {
    nx_logf_t *l = (nx_logf_t *)kzalloc(sizeof(nx_logf_t));
    if (!l) return NULL;
    nx_file_t *f = nx_file_new_obj(NX_FD_TYPE_LOG, NX_O_WRONLY, l);
    if (!f) kfree(l);
    return f;
}

void nx_log_file_set_owner(nx_file_t *f, uint32_t pid, const char *name) {
    if (!f || f->type != NX_FD_TYPE_LOG || !f->obj) return;
    nx_logf_t *l = (nx_logf_t *)f->obj;
    l->pid = pid;
    uint32_t i = 0;
    while (name && name[i] && i < sizeof(l->name) - 1) { l->name[i] = name[i]; i++; }
    l->name[i] = '\0';
}

static void log_prefix(const nx_logf_t *l) {
    serial_puts("[");
    log_dec(l->pid);
    serial_puts(" ");
    serial_puts(l->name[0] ? l->name : "?");
    serial_puts("] ");
}

static void log_flush(nx_logf_t *l) {
    if (l->len == 0) return;
    log_prefix(l);
    for (uint32_t i = 0; i < l->len; i++) serial_putc(l->line[i]);
    serial_putc('\n');
    l->len = 0;
}

static void log_report_dropped(nx_logf_t *l) {
    if (!l->dropped) return;
    log_prefix(l);
    serial_puts("(");
    log_dec(l->dropped);
    serial_puts(" bytes of output dropped: over 16 KiB per second)\n");
    l->dropped = 0;
}

int64_t nx_log_write(nx_file_t *f, uint64_t ubuf, uint64_t count) {
    nx_logf_t *l = f ? (nx_logf_t *)f->obj : NULL;
    if (!l) return -EBADF;
    uint8_t bounce[BOUNCE];
    uint64_t done = 0;

    while (done < count) {
        uint32_t want = (count - done > BOUNCE) ? BOUNCE : (uint32_t)(count - done);
        if (syscall_copy_from_user(bounce, (const void *)(ubuf + done), want) != 0) {
            return done ? (int64_t)done : -EFAULT;
        }
        uint64_t now = pit_get_ticks();
        if (now - l->window_start >= 1000) {
            log_report_dropped(l);
            l->window_start = now;
            l->window_bytes = 0;
        }
        for (uint32_t i = 0; i < want; i++) {
            if (l->window_bytes >= NX_LOG_RATE_BYTES) { l->dropped++; continue; }
            l->window_bytes++;
            char c = (char)bounce[i];
            if (c == '\n') { log_flush(l); continue; }
            if (c == '\r') continue;
            /* No control sequences in the log: it is an audit record */
            if ((unsigned char)c < 0x20 && c != '\t') c = '?';
            if ((unsigned char)c == 0x7F) c = '?';
            l->line[l->len++] = c;
            if (l->len >= NX_LOG_LINE_MAX) log_flush(l);
        }
        done += want;
    }
    return (int64_t)done;
}

void nx_log_release(nx_file_t *f) {
    nx_logf_t *l = f ? (nx_logf_t *)f->obj : NULL;
    if (!l) return;
    log_flush(l);
    log_report_dropped(l);
    f->obj = NULL;
    kfree(l);
}
