/*
 * NeolyxOS uname (51), sys.stats (52), proc.list (53), proc.info (54),
 * proc.kill (55) and proc.setprio (56)
 *
 * Public ABI: include/core/nx_proc.h.
 * Spec: docs/kernel/proposals/beta-process-abi.md, section 9 (approved by
 * the owner 2026-11-01).
 *
 * Who may end or lower whom (section 9.6), checked here and nowhere else:
 *   - nobody: a system process, a kernel thread, the idle process. PID 1 has
 *     no special meaning: the desktop is protected by its system flag;
 *   - a system process: any other process;
 *   - a process started with NX_SPAWN_GRANT_PROC_ADMIN: the same;
 *   - any other process: its own descendants only.
 *
 * Syscalls run with interrupts masked and the kernel is not preemptible, so
 * the process table cannot change while a handler reads it. Every struct is
 * zeroed before it is filled: no kernel stack bytes reach user memory.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "core/nx_proc.h"
#include "core/nx_procinfo.h"
#include "core/nx_fdtab.h"
#include "core/nx_mmap.h"
#include "core/nx_stream.h"
#include "core/process.h"
#include "core/syscall.h"
#include "drivers/pit.h"
#include "mm/addrspace.h"
#include "mm/pmm.h"

extern void serial_puts(const char *s);

/* The public values are the kernel's own, so neither can drift */
_Static_assert(NX_PROC_STATE_CREATED == PROC_STATE_CREATED &&
               NX_PROC_STATE_READY == PROC_STATE_READY &&
               NX_PROC_STATE_RUNNING == PROC_STATE_RUNNING &&
               NX_PROC_STATE_BLOCKED == PROC_STATE_BLOCKED &&
               NX_PROC_STATE_SLEEPING == PROC_STATE_SLEEPING &&
               NX_PROC_STATE_ZOMBIE == PROC_STATE_ZOMBIE, "process states match the ABI");
_Static_assert(NX_PROC_F_KERNEL == PROC_FLAG_KERNEL && NX_PROC_F_USER == PROC_FLAG_USER &&
               NX_PROC_F_SYSTEM == PROC_FLAG_SYSTEM && NX_PROC_F_DETACHED == PROC_FLAG_DETACHED &&
               NX_PROC_F_TERM_PENDING == PROC_FLAG_TERM_PENDING, "process flags match the ABI");
_Static_assert(NX_PROC_NAME_MAX == PROCESS_NAME_MAX, "process name length matches the ABI");
_Static_assert(NX_PROC_LIST_MAX == MAX_PROCESSES, "proc.list can return the whole table");

/* ============ Helpers ============ */

static void log_dec(int64_t v) {
    char buf[22];
    int i = 21;
    int neg = v < 0;
    uint64_t u = neg ? (uint64_t)(-(v + 1)) + 1u : (uint64_t)v;
    buf[i] = '\0';
    if (u == 0) buf[--i] = '0';
    while (u > 0 && i > 1) { buf[--i] = (char)('0' + (u % 10)); u /= 10; }
    if (neg) buf[--i] = '-';
    serial_puts(&buf[i]);
}

static void zero(void *p, uint64_t n) {
    uint8_t *b = (uint8_t *)p;
    while (n--) *b++ = 0;
}

static void copy_str(char *dst, const char *src, uint32_t cap) {
    uint32_t i = 0;
    while (i + 1 < cap && src[i]) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static uint64_t ticks_to_ms(uint64_t ticks) {
    return ticks * 1000 / PIT_TICK_RATE;
}

static int proc_alive(const process_t *p) {
    return p && p->state != PROC_STATE_ZOMBIE && p->state != PROC_STATE_DEAD;
}

uint32_t nx_proc_count(void) {
    uint32_t n = 0;
    for (uint32_t pid = 0; pid < MAX_PROCESSES; pid++) {
        process_t *p = process_get(pid);
        if (p && p->state != PROC_STATE_DEAD) n++;
    }
    return n;
}

int nx_proc_refusal_log(process_t *proc) {
    /* Per PID slot; start tells a reused PID from the process counted here */
    static struct { uint64_t start; uint64_t next; uint32_t dropped; } st[MAX_PROCESSES];
    if (!proc || proc->pid >= MAX_PROCESSES) return 1;
    uint64_t now = pit_get_ticks();
    if (st[proc->pid].start != proc->start_time) {
        st[proc->pid].start = proc->start_time;
        st[proc->pid].next = 0;
        st[proc->pid].dropped = 0;
    }
    if (now < st[proc->pid].next) {
        st[proc->pid].dropped++;
        return 0;
    }
    st[proc->pid].next = now + PIT_TICK_RATE;
    if (st[proc->pid].dropped) {
        serial_puts("[PROC] PID ");
        log_dec(proc->pid);
        serial_puts(": ");
        log_dec(st[proc->pid].dropped);
        serial_puts(" more refused request(s) not logged\n");
        st[proc->pid].dropped = 0;
    }
    return 1;
}

/* ============ uname (51) ============ */

/* int uname(nx_uname_t *buf) */
int64_t sys_uname_impl(uint64_t ubuf, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a2; (void)a3; (void)a4; (void)a5;
    uint32_t size = 0;
    if (syscall_copy_from_user(&size, (const void *)ubuf, sizeof(size)) != 0) return -EFAULT;
    if (size < NX_UNAME_V1_SIZE) return -EINVAL;

    nx_uname_t u;
    zero(&u, sizeof(u));
    u.size = NX_UNAME_V1_SIZE;
    u.version = 1;
    copy_str(u.sysname, "NeolyxOS", sizeof(u.sysname));
    /* Release and build come from S10's version header once it exists; until
     * then the release is what info (50) reports. */
    copy_str(u.release, "1.0.0", sizeof(u.release));
    copy_str(u.build, "development", sizeof(u.build));
    copy_str(u.machine, "x86_64", sizeof(u.machine));
    copy_str(u.nodename, "neolyx", sizeof(u.nodename));
    return syscall_copy_to_user((void *)ubuf, &u, sizeof(u)) != 0 ? -EFAULT : 0;
}

/* ============ sys.stats (52) ============ */

/* int sys_stats(nx_sys_stats_t *buf, uint32_t size) */
int64_t sys_sys_stats_impl(uint64_t ubuf, uint64_t size, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    if (size < NX_SYS_STATS_V1_SIZE) return -EINVAL;
    if (syscall_validate_ptr((void *)ubuf, NX_SYS_STATS_V1_SIZE, 1) != 0) return -EFAULT;

    pmm_stats_t mem;
    pmm_get_stats(&mem);
    process_t *idle = process_get(0);

    nx_sys_stats_t s;
    zero(&s, sizeof(s));
    s.size = NX_SYS_STATS_V1_SIZE;
    s.version = 1;
    s.cpu_count = 1;                        /* the kernel runs one CPU */
    s.proc_count = nx_proc_count();
    s.thread_count = s.proc_count;          /* one thread per process */
    s.uptime_ms = ticks_to_ms(pit_get_ticks());
    s.idle_ms = idle ? ticks_to_ms(idle->total_time) : 0;
    if (s.idle_ms > s.uptime_ms) s.idle_ms = s.uptime_ms;
    s.busy_ms = s.uptime_ms - s.idle_ms;
    s.core_busy_ms[0] = s.busy_ms;
    s.mem_total = mem.total_memory;
    s.mem_free = mem.free_memory;
    s.open_files = nx_file_open_count();
    s.pipes = nx_pipe_count();
    s.ptys = nx_pty_count();
    s.mmap_bytes = nx_mmap_total_bytes();
    return syscall_copy_to_user((void *)ubuf, &s, sizeof(s)) != 0 ? -EFAULT : 0;
}

/* ============ proc.list (53), proc.info (54) ============ */

static void fill_entry(const process_t *p, nx_proc_entry_t *e) {
    zero(e, sizeof(*e));
    e->pid = p->pid;
    e->ppid = p->ppid;
    e->state = (uint32_t)p->state;
    e->flags = p->flags;
    e->priority = (uint32_t)p->priority;
    e->threads = 1;
    e->uid = 0;
    e->job = p->job;
    e->cpu_time_ms = ticks_to_ms(p->total_time);
    e->start_ms = ticks_to_ms(p->start_time);
    e->resident_bytes = (p->as ? p->as->pages_mapped * PAGE_SIZE : 0) +
                        (p->kernel_stack ? KERNEL_STACK_SIZE : 0);
    copy_str(e->name, p->name, sizeof(e->name));
}

/* Copy one entry; fields a newer caller knows and this kernel does not are 0 */
static int put_entry(uint64_t udst, const process_t *p, uint64_t entry_size) {
    nx_proc_entry_t e;
    fill_entry(p, &e);
    if (syscall_copy_to_user((void *)udst, &e, sizeof(e)) != 0) return -EFAULT;
    if (entry_size > sizeof(e)) zero((void *)(udst + sizeof(e)), entry_size - sizeof(e));
    return 0;
}

static int entry_size_ok(uint64_t entry_size) {
    return entry_size >= NX_PROC_ENTRY_V1_SIZE && entry_size <= NX_PROC_ENTRY_SIZE_MAX;
}

/*
 * int32_t proc_list(nx_proc_entry_t *buf, uint32_t max, uint32_t entry_size)
 * Fills up to max entries and returns how many processes there are, which
 * may be more. max 0 only counts (buf is not used).
 */
int64_t sys_proc_list_impl(uint64_t ubuf, uint64_t max, uint64_t entry_size, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (max > NX_PROC_LIST_MAX || !entry_size_ok(entry_size)) return -EINVAL;
    if (max > 0 && syscall_validate_ptr((void *)ubuf, max * entry_size, 1) != 0) return -EFAULT;

    uint32_t total = 0;
    for (uint32_t pid = 0; pid < MAX_PROCESSES; pid++) {
        process_t *p = process_get(pid);
        if (!p || p->state == PROC_STATE_DEAD) continue;
        if (total < max && put_entry(ubuf + total * entry_size, p, entry_size) != 0) return -EFAULT;
        total++;
    }
    return total;
}

/* int proc_info(uint32_t pid, nx_proc_entry_t *buf, uint32_t entry_size) */
int64_t sys_proc_info_impl(uint64_t pid, uint64_t ubuf, uint64_t entry_size, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    if (!entry_size_ok(entry_size)) return -EINVAL;
    if (syscall_validate_ptr((void *)ubuf, entry_size, 1) != 0) return -EFAULT;
    process_t *p = pid < MAX_PROCESSES ? process_get((uint32_t)pid) : NULL;
    if (!p || p->state == PROC_STATE_DEAD) return -ESRCH;
    return put_entry(ubuf, p, entry_size);
}

/* ============ Who may control whom ============ */

/* 1 when p is a child, grandchild, ... of root. A process is not its own. */
static int is_descendant(const process_t *root, const process_t *p) {
    for (uint32_t depth = 0; depth < MAX_PROCESSES; depth++) {
        if (p->ppid == 0 || p->ppid >= MAX_PROCESSES) return 0;
        if (p->ppid == root->pid) return p->pid != root->pid;
        p = process_get(p->ppid);
        if (!p) return 0;
    }
    return 0;
}

/*
 * The rule of section 9.6 for one target.
 * @param used_grant set to 1 when only the proc-admin grant allows it
 * @return 0, -EACCES (protected from everyone) or -EPERM (not the caller's)
 */
static int may_control(const process_t *caller, const process_t *target, int *used_grant) {
    *used_grant = 0;
    if (target->pid == 0 || (target->flags & (PROC_FLAG_SYSTEM | PROC_FLAG_KERNEL)) ||
        !(target->flags & PROC_FLAG_USER)) {
        return -EACCES;
    }
    if (caller->flags & PROC_FLAG_SYSTEM) return 0;
    if (is_descendant(caller, target)) return 0;
    if (caller->proc_admin) {
        *used_grant = 1;
        return 0;
    }
    return -EPERM;
}

/* The audit line of proc.kill and proc.setprio */
static void log_outcome(process_t *caller, const char *what, uint64_t id, const char *name,
                        int used_grant, int64_t result) {
    if (result < 0 && !nx_proc_refusal_log(caller)) return;
    serial_puts("[PROC] ");
    serial_puts(what);
    serial_puts(" ");
    log_dec((int64_t)id);
    if (name) {
        serial_puts(" ('");
        serial_puts(name);
        serial_puts("')");
    }
    serial_puts(" by PID ");
    log_dec(caller->pid);
    if (used_grant) serial_puts(" (proc-admin grant)");
    serial_puts(result == -EACCES ? " refused, protected (-EACCES)" :
                result == -EPERM  ? " refused, not allowed (-EPERM)" : " -> ");
    if (result != -EACCES && result != -EPERM) log_dec(result);
    serial_puts("\n");
}

/* ============ proc.kill (55) ============ */

/* End or ask one permitted process. Does not return when it is the caller
 * and mode is KILL. */
static int end_one(process_t *p, int force, uint32_t grace_ms) {
    if (!force) return process_request_term(p, grace_ms) == 0 ? 0 : -ESRCH;
    if (p == process_current()) process_exit(NX_STATUS_KILLED);
    return process_end(p, NX_STATUS_KILLED) == 0 ? 0 : -ESRCH;
}

/*
 * int proc_kill(uint32_t pid, uint32_t mode, uint32_t grace_ms) - audited
 *
 * TERM sets PROC_FLAG_TERM_PENDING and ends the process when grace_ms have
 * passed; KILL ends it now. With NX_PROC_KILL_JOB pid is a job: every
 * process of it the caller may end, except the caller, and the result is
 * how many.
 */
int64_t sys_proc_kill_impl(uint64_t pid, uint64_t mode, uint64_t grace_ms, uint64_t a4, uint64_t a5) {
    (void)a4; (void)a5;
    process_t *caller = process_current();
    if (!caller) return -EPERM;

    int job_mode = (mode & NX_PROC_KILL_JOB) != 0;
    uint64_t how = mode & ~(uint64_t)NX_PROC_KILL_JOB;
    if (how != NX_PROC_KILL_TERM && how != NX_PROC_KILL_KILL) return -EINVAL;
    int force = (how == NX_PROC_KILL_KILL);
    if (grace_ms > NX_PROC_GRACE_MAX_MS || (force && grace_ms != 0)) return -EINVAL;
    uint32_t grace = grace_ms ? (uint32_t)grace_ms : NX_PROC_GRACE_DEFAULT_MS;
    const char *what = job_mode ? (force ? "KILL job" : "TERM job") : (force ? "KILL PID" : "TERM PID");
    int grant = 0;

    if (!job_mode) {
        process_t *p = pid < MAX_PROCESSES ? process_get((uint32_t)pid) : NULL;
        if (!proc_alive(p)) return -ESRCH;
        int64_t rc = may_control(caller, p, &grant);
        char name[PROCESS_NAME_MAX];
        copy_str(name, p->name, sizeof(name));      /* p may be gone afterwards */
        if (rc == 0 && force && p == caller) {
            log_outcome(caller, what, pid, name, grant, 0);     /* no way back */
        }
        if (rc == 0) rc = end_one(p, force, grace);
        log_outcome(caller, what, pid, name, grant, rc);
        return rc;
    }

    if (pid == 0 || pid >= MAX_PROCESSES) return -ESRCH;
    /* Choose first, end second: ending a parent makes its children orphans,
     * which would no longer count as the caller's descendants. */
    uint8_t chosen[MAX_PROCESSES];
    zero(chosen, sizeof(chosen));
    for (uint32_t i = 1; i < MAX_PROCESSES; i++) {
        process_t *p = process_get(i);
        int g = 0;
        if (!proc_alive(p) || p == caller || p->job != pid) continue;
        if (may_control(caller, p, &g) != 0) continue;
        chosen[i] = 1;
        grant |= g;
    }
    int64_t n = 0;
    for (uint32_t i = 1; i < MAX_PROCESSES; i++) {
        if (chosen[i] && end_one(process_get(i), force, grace) == 0) n++;
    }
    int64_t rc = n > 0 ? n : -ESRCH;
    log_outcome(caller, what, pid, NULL, grant, rc);
    return rc;
}

/* ============ proc.setprio (56) ============ */

/* int proc_setprio(uint32_t pid, uint32_t level) - audited */
int64_t sys_proc_setprio_impl(uint64_t pid, uint64_t level, uint64_t a3, uint64_t a4, uint64_t a5) {
    (void)a3; (void)a4; (void)a5;
    process_t *caller = process_current();
    if (!caller) return -EPERM;
    if (level != NX_PRIO_NORMAL && level != NX_PRIO_LOW) return -EINVAL;
    process_t *p = pid < MAX_PROCESSES ? process_get((uint32_t)pid) : NULL;
    if (!proc_alive(p)) return -ESRCH;

    int grant = 0;
    int64_t rc = may_control(caller, p, &grant);
    if (rc == 0) process_set_low_priority(p, level == NX_PRIO_LOW);
    log_outcome(caller, level == NX_PRIO_LOW ? "priority LOW for PID" : "priority NORMAL for PID",
                pid, p->name, grant, rc);
    return rc;
}
