/*
 * proctest - in-QEMU test of uname (51), sys.stats (52), proc.list (53),
 * proc.info (54), proc.kill (55), proc.setprio (56) and who may set
 * NX_SPAWN_GRANT_PROC_ADMIN.
 *
 * Spec: docs/kernel/proposals/beta-process-abi.md section 9.
 *
 * What it checks, in order:
 *   1. uname and sys.stats: values, bad pointers and sizes, counters that
 *      add up and advance.
 *   2. proc.list and proc.info: bad pointers, sizes and limits; a short
 *      buffer is never overrun; a larger entry is padded with zeros; this
 *      process finds itself.
 *   3. Refused: ending or lowering pid 0, pid 1, every system process
 *      (-EACCES), itself and another app that is not its descendant
 *      (-EPERM), a pid that does not exist (-ESRCH), bad modes and grace
 *      periods (-EINVAL), and giving a child the process-control grant
 *      (-EPERM).
 *   4. KILL: status 137, also for a grandchild and for a whole job, and
 *      when the parent collects the ended child with wait (9).
 *   5. TERM: a process that watches for it ends by itself; one that sleeps
 *      or spins is ended with 143 when the grace period is over.
 *   6. setprio: LOW pins a child to the background queue, NORMAL undoes it.
 *   7. A killed process gives back its pipes, PTY, open file, mappings and
 *      memory.
 *
 * Run by the desktop as an ordinary app (no grant). Output goes to the
 * kernel debug log as "[PROCTEST] ..." lines, ending in "RESULT: PASS" or
 * "RESULT: FAIL" (scripts/qemu_run.sh --run proctest). With an argument it
 * is one of its own helper processes.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <nx/sys.h>

/* ---- ABI numbers and layouts (kernel/include/core/nx_proc.h; the test
 *      keeps its own copies so it checks the ABI) ---- */
#define SYS_MMAP         11
#define SYS_PIPE         16
#define SYS_SPAWN_EX     17
#define SYS_WAIT_EX      19
#define SYS_UNAME        51
#define SYS_SYS_STATS    52
#define SYS_PROC_LIST    53
#define SYS_PROC_INFO    54
#define SYS_PROC_KILL    55
#define SYS_PROC_SETPRIO 56
#define SYS_PTY_OPEN     60

#define ABI_FLAG_PROC    0x0100

#define SPAWN_WAITABLE   0x1u
#define SPAWN_NEW_JOB    0x2u
#define SPAWN_LOG_STDIO  0x4u
#define SPAWN_GRANT      0x8u

#define F_KERNEL         0x01u
#define F_USER           0x02u
#define F_SYSTEM         0x04u
#define F_TERM_PENDING   0x10u
#define STATE_RUNNING    2u
#define STATE_ZOMBIE     5u

#define KILL_TERM        0
#define KILL_KILL        1
#define KILL_JOB         0x100
#define PRIO_NORMAL      0
#define PRIO_LOW         1

#define E_PERM   1
#define E_SRCH   3
#define E_ACCES  13
#define E_FAULT  14
#define E_INVAL  22

#define KERNEL_ADDR  0x100000L                  /* where the kernel is loaded */
#define HIGH_ADDR    ((long)0xFFFF800000000000UL)

typedef struct {
    uint32_t size, version;
    char sysname[32], release[32], build[64], machine[16], nodename[64];
} uname_t;
_Static_assert(sizeof(uname_t) == 216, "uname v1 is 216 bytes");

typedef struct {
    uint32_t size, version, cpu_count, proc_count, thread_count, reserved;
    uint64_t uptime_ms, busy_ms, idle_ms, mem_total, mem_free, core_busy_ms[16];
    uint32_t open_files, pipes, ptys, reserved2;
    uint64_t mmap_bytes;
} stats_t;
_Static_assert(sizeof(stats_t) == 216, "sys.stats v1 is 216 bytes");

typedef struct {
    uint32_t pid, ppid, state, flags, priority, threads, uid, job;
    uint64_t cpu_time_ms, start_ms, resident_bytes;
    char name[64];
} entry_t;
_Static_assert(sizeof(entry_t) == 120, "proc entry v1 is 120 bytes");

typedef struct { int32_t child_fd, parent_fd; } spawn_fd_t;
typedef struct {
    uint32_t size, flags;
    uint64_t path, argv, envp, fd_map;
    uint32_t fd_count, job;
    uint64_t cwd;
} spawn_args_t;
_Static_assert(sizeof(spawn_args_t) == 56, "spawn_ex args v1 are 56 bytes");

#define SELF "/apps/proctest"
#define HOLD_MMAP (8L * 1024 * 1024)

static long sc(long n, long a, long b, long c) { return nxsys_call(n, a, b, c, 0, 0); }

/* ---- Log ---- */

static int g_fail;

static size_t put_num(char *m, size_t n, size_t cap, long v) {
    char d[24];
    int i = 23;
    int neg = v < 0;
    unsigned long u = neg ? (unsigned long)(-(v + 1)) + 1ul : (unsigned long)v;
    d[i] = '\0';
    if (u == 0) d[--i] = '0';
    while (u && i > 1) { d[--i] = (char)('0' + u % 10); u /= 10; }
    if (neg) d[--i] = '-';
    for (const char *p = &d[i]; *p && n < cap; p++) m[n++] = *p;
    return n;
}

static void logs(const char *a, const char *b, long v, int with_v) {
    char m[240];
    size_t n = 0;
    for (const char *p = "[PROCTEST] "; *p; p++) m[n++] = *p;
    for (const char *p = a; p && *p && n < sizeof(m) - 30; p++) m[n++] = *p;
    for (const char *p = b; p && *p && n < sizeof(m) - 30; p++) m[n++] = *p;
    if (with_v) { m[n++] = ' '; n = put_num(m, n, sizeof(m) - 2, v); }
    m[n++] = '\n';
    m[n] = '\0';
    nxsys_debug_print(m);
}

static void check(int ok, const char *what, long got) {
    logs(ok ? "ok   " : "FAIL ", what, got, 1);
    if (!ok) g_fail++;
}

/* ---- Helpers for both sides ---- */

static long spawn_self(const char *mode, const char *arg, int out_fd, uint32_t flags) {
    const char *argv[] = { SELF, mode, arg, NULL };
    spawn_fd_t map[1] = { { 1, out_fd } };
    spawn_args_t a;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.flags = flags;
    a.path = (uint64_t)(uintptr_t)SELF;
    a.argv = (uint64_t)(uintptr_t)argv;
    if (out_fd >= 0) { a.fd_map = (uint64_t)(uintptr_t)map; a.fd_count = 1; }
    else a.flags |= SPAWN_LOG_STDIO;
    return sc(SYS_SPAWN_EX, (long)&a, 0, 0);
}

static long wait_status(long pid) {
    int32_t st = -1;
    long r = sc(SYS_WAIT_EX, pid, (long)&st, 0);
    return r == pid ? st : (r < 0 ? r : -1000);
}

static long pinfo(long pid, entry_t *e) {
    memset(e, 0, sizeof(*e));
    return sc(SYS_PROC_INFO, pid, (long)e, sizeof(*e));
}

/* The child runs its own code once it has written its number to the pipe. */
static long start_and_hear(const char *mode, uint32_t flags, long *said) {
    int32_t p[2] = { -1, -1 };
    if (sc(SYS_PIPE, (long)p, 0x1000 /* CLOEXEC */, 0) != 0) return -1;
    long pid = spawn_self(mode, NULL, p[1], flags);
    nxsys_close(p[1]);
    int64_t v = 0;
    long r = pid > 0 ? nxsys_read(p[0], &v, sizeof(v)) : -1;
    nxsys_close(p[0]);
    if (said) *said = (r == (long)sizeof(v)) ? (long)v : -1;
    return pid;
}

static void say(long v) {
    int64_t x = v;
    (void)nxsys_write(1, &x, sizeof(x));
}

static long parse(const char *s) {
    long v = 0;
    while (s && *s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

/* ---- Helper processes ---- */

static int child_main(int argc, char **argv) {
    const char *mode = argv[1];
    if (strcmp(mode, "sleep") == 0) {
        say(1);
        for (;;) nxsys_sleep(1000);
    }
    if (strcmp(mode, "spin") == 0) {
        say(1);
        for (volatile unsigned long x = 0;; x++) { }
    }
    if (strcmp(mode, "polite") == 0) {              /* ends by itself on TERM */
        say(1);
        for (;;) {
            entry_t e;
            if (pinfo(nxsys_getpid(), &e) == 0 && (e.flags & F_TERM_PENDING)) return 42;
            nxsys_sleep(20);
        }
    }
    if (strcmp(mode, "parent") == 0) {              /* has a child of its own */
        long g = spawn_self("sleep", NULL, -1, SPAWN_WAITABLE);
        say(g);
        for (;;) nxsys_sleep(1000);
    }
    if (strcmp(mode, "killer") == 0 && argc > 2) {  /* another app's pid in argv[2] */
        long pid = parse(argv[2]);
        int bad = 0;
        if (sc(SYS_PROC_KILL, pid, KILL_KILL, 0) != -E_PERM) bad |= 1;
        if (sc(SYS_PROC_KILL, pid, KILL_TERM, 100) != -E_PERM) bad |= 2;
        if (sc(SYS_PROC_SETPRIO, pid, PRIO_LOW, 0) != -E_PERM) bad |= 4;
        if (sc(SYS_PROC_KILL, nxsys_getppid(), KILL_KILL, 0) != -E_PERM) bad |= 8;
        entry_t e;
        if (pinfo(pid, &e) != 0) return 64;
        if (sc(SYS_PROC_KILL, e.job, KILL_KILL | KILL_JOB, 0) != -E_SRCH) bad |= 16;
        return bad;
    }
    if (strcmp(mode, "hold") == 0) {                /* holds one of everything */
        int32_t p[2], t[2];
        long r = sc(SYS_PIPE, (long)p, 0, 0);
        if (r == 0) r = sc(SYS_PTY_OPEN, (long)t, 0, 0);
        if (r == 0) { r = nxsys_open(SELF, 1 /* RDONLY */, 0); if (r > 0) r = 0; }
        if (r == 0) {
            r = nxsys_call(SYS_MMAP, 0, HOLD_MMAP, 3 /* READ|WRITE */, 1 /* ANON */, 0);
            if (r > 0) r = 0;
        }
        say(r == 0 ? 1 : r);
        for (;;) nxsys_sleep(1000);
    }
    return 99;
}

/* ---- 1. uname and sys.stats ---- */

static void test_uname_stats(void) {
    uname_t u;
    memset(&u, 0xAA, sizeof(u));
    u.size = sizeof(u);
    long r = sc(SYS_UNAME, (long)&u, 0, 0);
    check(r == 0 && u.size == 216 && u.version == 1, "uname: filled", r);
    check(strcmp(u.sysname, "NeolyxOS") == 0 && strcmp(u.machine, "x86_64") == 0, "uname: NeolyxOS x86_64", 0);
    check(memchr(u.release, 0, sizeof(u.release)) && u.release[0] && memchr(u.build, 0, sizeof(u.build)) &&
          memchr(u.nodename, 0, sizeof(u.nodename)), "uname: strings end", 0);
    logs("     release ", u.release, 0, 0);
    u.size = 100;
    r = sc(SYS_UNAME, (long)&u, 0, 0);
    check(r == -E_INVAL, "uname: size below v1 refused", r);
    r = sc(SYS_UNAME, 0, 0, 0);
    check(r == -E_FAULT, "uname: NULL refused", r);
    r = sc(SYS_UNAME, KERNEL_ADDR, 0, 0);
    check(r == -E_FAULT, "uname: kernel address refused", r);

    stats_t s, t;
    memset(&s, 0xAA, sizeof(s));
    r = sc(SYS_SYS_STATS, (long)&s, sizeof(s), 0);
    check(r == 0 && s.size == 216 && s.version == 1, "sys.stats: filled", r);
    if (r != 0) return;
    check(s.cpu_count >= 1 && s.cpu_count <= 16, "sys.stats: cpu count", s.cpu_count);
    check(s.busy_ms + s.idle_ms == s.uptime_ms * s.cpu_count, "sys.stats: busy + idle = uptime", (long)s.uptime_ms);
    check(s.mem_total > 0 && s.mem_free <= s.mem_total, "sys.stats: memory", (long)(s.mem_free >> 20));
    check(s.proc_count >= 3, "sys.stats: processes", s.proc_count);
    check(s.reserved == 0 && s.reserved2 == 0, "sys.stats: reserved fields are 0", 0);
    check(s.core_busy_ms[0] == s.busy_ms && s.core_busy_ms[15] == 0, "sys.stats: per core", 0);
    nxsys_sleep(300);
    r = sc(SYS_SYS_STATS, (long)&t, sizeof(t), 0);
    check(r == 0 && t.uptime_ms >= s.uptime_ms + 250 && t.busy_ms >= s.busy_ms && t.idle_ms >= s.idle_ms,
          "sys.stats: advances", (long)(t.uptime_ms - s.uptime_ms));
    check(t.idle_ms > s.idle_ms, "sys.stats: idle time counted while asleep", (long)(t.idle_ms - s.idle_ms));
    r = sc(SYS_SYS_STATS, (long)&t, 192, 0);
    check(r == -E_INVAL, "sys.stats: size below v1 refused", r);
    r = sc(SYS_SYS_STATS, 0x10, sizeof(t), 0);
    check(r == -E_FAULT, "sys.stats: bad pointer refused", r);
    r = sc(SYS_SYS_STATS, HIGH_ADDR, sizeof(t), 0);
    check(r == -E_FAULT, "sys.stats: high address refused", r);
}

/* ---- 2. proc.list and proc.info ---- */

static entry_t g_list[256];

static void test_list(void) {
    long me = nxsys_getpid();
    long total = sc(SYS_PROC_LIST, 0, 0, sizeof(entry_t));
    check(total >= 3, "proc.list: max 0 counts", total);
    memset(g_list, 0xAA, sizeof(g_list));
    long n = sc(SYS_PROC_LIST, (long)g_list, 256, sizeof(entry_t));
    check(n >= 3 && n <= 256, "proc.list: all processes", n);
    int self = 0, sys = 0, sane = 1;
    for (long i = 0; i < n && i < 256; i++) {
        const entry_t *e = &g_list[i];
        if (e->pid == (uint32_t)me) {
            self = e->state == STATE_RUNNING && (e->flags & F_USER) && !(e->flags & (F_SYSTEM | F_KERNEL)) &&
                   e->ppid == (uint32_t)nxsys_getppid() && e->resident_bytes > 0 && strstr(e->name, "proctest");
        }
        if (e->flags & F_SYSTEM) sys++;
        if (e->state > STATE_ZOMBIE || e->threads != 1 || e->uid != 0 || !memchr(e->name, 0, sizeof(e->name))) sane = 0;
        if (i && e->pid <= g_list[i - 1].pid) sane = 0;
    }
    check(self, "proc.list: finds this process, running", me);
    check(sys >= 2, "proc.list: system processes are marked", sys);
    check(sane, "proc.list: entries are sane and in pid order", 0);

    memset(g_list, 0xAA, sizeof(g_list));
    long m = sc(SYS_PROC_LIST, (long)g_list, 1, sizeof(entry_t));
    check(m >= 3 && g_list[0].pid == 0 && g_list[1].pid == 0xAAAAAAAAu, "proc.list: short buffer not overrun", m);

    static unsigned char wide[2 * 160 + 8];
    memset(wide, 0xAA, sizeof(wide));
    m = sc(SYS_PROC_LIST, (long)wide, 2, 160);
    int zeros = 1;
    for (int i = 120; i < 160; i++) if (wide[i] || wide[160 + i]) zeros = 0;
    check(m >= 3 && zeros && wide[320] == 0xAA, "proc.list: larger entries padded with zeros", m);

    long r = sc(SYS_PROC_LIST, (long)g_list, 257, sizeof(entry_t));
    check(r == -E_INVAL, "proc.list: max above 256 refused", r);
    r = sc(SYS_PROC_LIST, (long)g_list, 0x100000001L, sizeof(entry_t));
    check(r == -E_INVAL, "proc.list: 64-bit max refused", r);
    r = sc(SYS_PROC_LIST, (long)g_list, 1, 119);
    check(r == -E_INVAL, "proc.list: entry size 119 refused", r);
    r = sc(SYS_PROC_LIST, (long)g_list, 1, 4097);
    check(r == -E_INVAL, "proc.list: entry size 4097 refused", r);
    r = sc(SYS_PROC_LIST, 0, 1, sizeof(entry_t));
    check(r == -E_FAULT, "proc.list: NULL refused", r);
    r = sc(SYS_PROC_LIST, KERNEL_ADDR, 256, sizeof(entry_t));
    check(r == -E_FAULT, "proc.list: kernel address refused", r);
    r = sc(SYS_PROC_LIST, HIGH_ADDR, 256, 4096);
    check(r == -E_FAULT, "proc.list: high address refused", r);

    entry_t e;
    r = pinfo(me, &e);
    check(r == 0 && e.pid == (uint32_t)me && e.start_ms > 0, "proc.info: this process", (long)e.start_ms);
    r = pinfo(100000, &e);
    check(r == -E_SRCH, "proc.info: unknown pid", r);
    r = sc(SYS_PROC_INFO, 0x100000000L + me, (long)&e, sizeof(e));
    check(r == -E_SRCH, "proc.info: 64-bit pid is not cut to 32 bits", r);
    r = sc(SYS_PROC_INFO, me, (long)&e, 8);
    check(r == -E_INVAL, "proc.info: small entry size refused", r);
    r = sc(SYS_PROC_INFO, me, KERNEL_ADDR, sizeof(e));
    check(r == -E_FAULT, "proc.info: kernel address refused", r);
}

/* ---- 3. Refusals ---- */

static void num_arg(char *buf, size_t cap, long v) { buf[put_num(buf, 0, cap - 1, v)] = '\0'; }

static void test_refusals(void) {
    long me = nxsys_getpid();
    long r;
    r = sc(SYS_PROC_KILL, 1, KILL_KILL, 0);
    check(r == -E_ACCES, "kill: pid 1 refused", r);
    r = sc(SYS_PROC_KILL, 0, KILL_KILL, 0);
    check(r == -E_ACCES, "kill: pid 0 refused", r);
    r = sc(SYS_PROC_KILL, 1, KILL_TERM, 0);
    check(r == -E_ACCES, "kill: TERM to pid 1 refused", r);
    r = sc(SYS_PROC_SETPRIO, 1, PRIO_LOW, 0);
    check(r == -E_ACCES, "setprio: pid 1 refused", r);

    long n = sc(SYS_PROC_LIST, (long)g_list, 256, sizeof(entry_t));
    int tried = 0, refused = 0;
    for (long i = 0; i < n && i < 256; i++) {
        if (!(g_list[i].flags & F_SYSTEM)) continue;
        tried++;
        if (sc(SYS_PROC_KILL, g_list[i].pid, KILL_KILL, 0) == -E_ACCES &&
            sc(SYS_PROC_KILL, g_list[i].pid, KILL_TERM, 100) == -E_ACCES &&
            sc(SYS_PROC_SETPRIO, g_list[i].pid, PRIO_LOW, 0) == -E_ACCES) refused++;
    }
    check(tried >= 2 && refused == tried, "kill: every system process refused", refused);
    entry_t e;
    r = pinfo(nxsys_getppid(), &e);
    check(r == 0 && (e.flags & F_SYSTEM) && !(e.flags & F_TERM_PENDING) && e.state != STATE_ZOMBIE,
          "kill: the desktop is still running", e.pid);

    r = sc(SYS_PROC_KILL, me, KILL_KILL, 0);
    check(r == -E_PERM, "kill: itself refused", r);
    r = sc(SYS_PROC_SETPRIO, me, PRIO_LOW, 0);
    check(r == -E_PERM, "setprio: itself refused", r);
    r = sc(SYS_PROC_KILL, 100000, KILL_KILL, 0);
    check(r == -E_SRCH, "kill: unknown pid", r);
    r = sc(SYS_PROC_KILL, 0x100000001L, KILL_KILL, 0);
    check(r == -E_SRCH, "kill: 64-bit pid is not cut to 32 bits", r);
    r = sc(SYS_PROC_KILL, 100000, KILL_KILL | KILL_JOB, 0);
    check(r == -E_SRCH, "kill: unknown job", r);

    /* Another app: a sibling, not a descendant */
    long said = 0;
    long victim = start_and_hear("sleep", SPAWN_WAITABLE | SPAWN_NEW_JOB, &said);
    check(victim > 0 && said == 1, "victim started", victim);
    if (victim <= 0) return;
    r = sc(SYS_PROC_KILL, victim, 2, 0);
    check(r == -E_INVAL, "kill: unknown mode refused", r);
    r = sc(SYS_PROC_KILL, victim, 0x200 | KILL_KILL, 0);
    check(r == -E_INVAL, "kill: unknown mode bit refused", r);
    r = sc(SYS_PROC_KILL, victim, KILL_TERM, 60001);
    check(r == -E_INVAL, "kill: grace above 60 s refused", r);
    r = sc(SYS_PROC_KILL, victim, KILL_KILL, 5);
    check(r == -E_INVAL, "kill: KILL with a grace period refused", r);
    r = sc(SYS_PROC_SETPRIO, victim, 2, 0);
    check(r == -E_INVAL, "setprio: unknown level refused", r);

    char num[24];
    num_arg(num, sizeof(num), victim);
    long k = spawn_self("killer", num, -1, SPAWN_WAITABLE);
    r = k > 0 ? wait_status(k) : k;
    check(r == 0, "kill: another app without the grant refused", r);
    r = pinfo(victim, &e);
    check(r == 0 && e.state != STATE_ZOMBIE && !(e.flags & F_TERM_PENDING), "kill: the other app still runs", r);

    r = spawn_self("sleep", NULL, -1, SPAWN_WAITABLE | SPAWN_GRANT);
    check(r == -E_PERM, "spawn_ex: an app cannot give the process-control grant", r);

    /* ---- 4. KILL ---- */
    r = sc(SYS_PROC_KILL, victim, KILL_KILL, 0);
    check(r == 0, "kill: own child ended", r);
    r = pinfo(victim, &e);
    check(r == 0 && e.state == STATE_ZOMBIE, "kill: ended child waits to be collected", e.state);
    r = sc(SYS_PROC_KILL, victim, KILL_KILL, 0);
    check(r == -E_SRCH, "kill: a second time", r);
    r = wait_status(victim);
    check(r == 137, "kill: status 137", r);
}

/*
 * wait (9) used to sleep forever when the child had already been ended.
 * Nothing may come between the kill and the wait: a log line there is long
 * enough for another process to run, which hid the bug. Repeated because a
 * timer tick can hide it too.
 */
static void test_kill_wait(void) {
    for (int i = 0; i < 10; i++) {
        long said = 0;
        int st = -1;
        long pid = start_and_hear("sleep", SPAWN_WAITABLE, &said);
        if (pid <= 0 || said != 1) { check(0, "wait: child started", pid); return; }
        long k = sc(SYS_PROC_KILL, pid, KILL_KILL, 0);
        long r = nxsys_wait(pid, &st);
        if (k != 0 || r != pid || st != 137) {
            check(0, "wait: child ended before the wait", k);
            check(0, "wait: returns the ended child", r);
            check(0, "wait: status 137", st);
            return;
        }
        r = nxsys_wait(pid, &st);
        if (r >= 0) { check(0, "wait: the child is collected only once", r); return; }
    }
    check(1, "wait: ended children collected, status 137", 10);
}

static void test_kill_tree(void) {
    long grand = 0;
    entry_t e;
    long parent = start_and_hear("parent", SPAWN_WAITABLE | SPAWN_NEW_JOB, &grand);
    check(parent > 0 && grand > 0, "tree: child and grandchild started", grand);
    if (parent <= 0 || grand <= 0) return;
    long r = pinfo(grand, &e);
    check(r == 0 && e.ppid == (uint32_t)parent && e.job == (uint32_t)parent, "tree: grandchild is in the job", e.job);
    r = sc(SYS_PROC_KILL, grand, KILL_KILL, 0);
    check(r == 0, "tree: grandchild ended", r);
    r = sc(SYS_PROC_KILL, parent, KILL_KILL, 0);
    check(r == 0 && wait_status(parent) == 137, "tree: child ended", r);

    parent = start_and_hear("parent", SPAWN_WAITABLE | SPAWN_NEW_JOB, &grand);
    if (parent <= 0 || grand <= 0) { check(0, "job: started", parent); return; }
    r = sc(SYS_PROC_KILL, parent, KILL_KILL | KILL_JOB, 0);
    check(r == 2, "job: both processes ended", r);
    check(wait_status(parent) == 137, "job: status 137", 0);
    r = pinfo(grand, &e);
    check(r == -E_SRCH || e.state == STATE_ZOMBIE, "job: grandchild is gone", r);
}

/* ---- 5. TERM ---- */

static void test_term(void) {
    entry_t e;
    long pid = start_and_hear("polite", SPAWN_WAITABLE, NULL);
    long r = sc(SYS_PROC_KILL, pid, KILL_TERM, 0);
    check(pid > 0 && r == 0, "term: accepted", r);
    r = wait_status(pid);
    check(r == 42, "term: a process that watches for it ends by itself", r);

    static const char *const modes[] = { "sleep", "spin" };
    for (int i = 0; i < 2; i++) {
        pid = start_and_hear(modes[i], SPAWN_WAITABLE, NULL);
        uint64_t t0 = nxsys_time();
        r = sc(SYS_PROC_KILL, pid, KILL_TERM, 400);
        check(pid > 0 && r == 0, i ? "term: to a spinning process" : "term: to a sleeping process", r);
        r = pinfo(pid, &e);
        check(r == 0 && (e.flags & F_TERM_PENDING) && e.state != STATE_ZOMBIE, "term: pending, still there", (long)e.flags);
        /* Asking again with a longer period does not put it off */
        r = sc(SYS_PROC_KILL, pid, KILL_TERM, 30000);
        check(r == 0, "term: asked again", r);
        r = wait_status(pid);
        long took = (long)(nxsys_time() - t0);
        check(r == 143, "term: status 143", r);
        check(took >= 395 && took < 3000, "term: ended when the grace period was over (ms)", took);
    }
}

/* ---- 6. setprio ---- */

static void test_setprio(void) {
    entry_t e;
    long pid = start_and_hear("spin", SPAWN_WAITABLE, NULL);
    check(pid > 0, "setprio: child started", pid);
    if (pid <= 0) return;
    pinfo(pid, &e);
    uint32_t before = e.priority;
    long r = sc(SYS_PROC_SETPRIO, pid, PRIO_LOW, 0);
    check(r == 0, "setprio: LOW accepted", r);
    pinfo(pid, &e);
    check(e.priority == 144, "setprio: in the background queue", e.priority);
    nxsys_sleep(200);
    uint64_t cpu = e.cpu_time_ms;
    pinfo(pid, &e);
    check(e.cpu_time_ms > cpu, "setprio: a LOW process still gets CPU time", (long)(e.cpu_time_ms - cpu));
    r = sc(SYS_PROC_SETPRIO, pid, PRIO_NORMAL, 0);
    pinfo(pid, &e);
    check(r == 0 && e.priority == before, "setprio: NORMAL undoes it", e.priority);
    r = sc(SYS_PROC_KILL, pid, KILL_KILL, 0);
    check(r == 0 && wait_status(pid) == 137, "setprio: child ended", r);
}

/* ---- 7. Resources ---- */

static void test_resources(void) {
    stats_t a, b, c;
    memset(&c, 0, sizeof(c));
    long said = 0;
    /* Load the helper once so caches do not count as a leak */
    long pid = start_and_hear("hold", SPAWN_WAITABLE, &said);
    check(pid > 0 && said == 1, "resources: helper holds a pipe, a PTY, a file and 8 MB", said);
    if (pid <= 0) return;
    sc(SYS_PROC_KILL, pid, KILL_KILL, 0);
    wait_status(pid);

    sc(SYS_SYS_STATS, (long)&a, sizeof(a), 0);
    for (int i = 0; i < 5; i++) {
        pid = start_and_hear("hold", SPAWN_WAITABLE, &said);
        if (pid <= 0 || said != 1) { check(0, "resources: helper", said); return; }
        if (i == 0) {
            sc(SYS_SYS_STATS, (long)&b, sizeof(b), 0);
            /* its own, and the one it reports through (its fd 1) */
            check(b.pipes == a.pipes + 2, "resources: two more pipes while it runs", b.pipes);
            check(b.ptys == a.ptys + 1, "resources: one more PTY", b.ptys);
            check(b.open_files > a.open_files, "resources: more open files", b.open_files);
            check(b.mmap_bytes == a.mmap_bytes + HOLD_MMAP, "resources: 8 MB more mapped", (long)(b.mmap_bytes >> 20));
            check(b.mem_free + HOLD_MMAP <= a.mem_free, "resources: less memory free", (long)(b.mem_free >> 20));
            entry_t e;
            pinfo(pid, &e);
            check(e.resident_bytes >= (uint64_t)HOLD_MMAP, "resources: resident bytes include the mapping",
                  (long)(e.resident_bytes >> 10));
        }
        sc(SYS_PROC_KILL, pid, KILL_KILL, 0);
        long st = wait_status(pid);
        if (st != 137) check(0, "resources: status 137", st);
    }
    /* The desktop may have a file open for a moment: look a few times */
    for (int i = 0; i < 20; i++) {
        sc(SYS_SYS_STATS, (long)&c, sizeof(c), 0);
        if (c.open_files <= a.open_files && c.mem_free + (1u << 20) >= a.mem_free) break;
        nxsys_sleep(100);
    }
    check(c.pipes == a.pipes, "resources: pipes given back", c.pipes);
    check(c.ptys == a.ptys, "resources: PTYs given back", c.ptys);
    check(c.open_files <= a.open_files, "resources: open files given back", c.open_files);
    check(c.mmap_bytes == a.mmap_bytes, "resources: mappings given back", (long)c.mmap_bytes);
    check(c.mem_free + (1u << 20) >= a.mem_free, "resources: 5 x 8 MB given back (KB still missing)",
          (long)(a.mem_free - c.mem_free) / 1024);
}

int main(int argc, char **argv) {
    if (argc > 1) return child_main(argc, argv);
    logs("start: uname, sys.stats, proc.list, proc.info, proc.kill, proc.setprio", "", 0, 0);
    check(nxsys_abi_has(ABI_FLAG_PROC), "the kernel reports NX_ABI_FLAG_PROC", 0);
    test_uname_stats();
    test_list();
    test_refusals();
    test_kill_wait();
    test_kill_tree();
    test_term();
    test_setprio();
    test_resources();
    if (g_fail) {
        logs("failures:", "", g_fail, 1);
        nxsys_debug_print("[PROCTEST] RESULT: FAIL\n");
        return 1;
    }
    nxsys_debug_print("[PROCTEST] RESULT: PASS\n");
    return 0;
}
