/*
 * ptytest - in-QEMU test of pipe (16), spawn_ex (17), wait_ex (19), the
 * PTY calls (60-65) and /bin/nxsh running on a PTY.
 *
 * Spec: docs/kernel/proposals/beta-process-abi.md sections 6.2, 7 and 8.
 *
 * What it checks, in order:
 *   1. pipe: data goes through; end of file after the writer closes;
 *      -EPIPE after the reader closes; bad flags and bad pointers refused.
 *   2. spawn_ex / wait_ex: bad arguments refused before any process exists;
 *      a child's stdout given as a pipe reaches the parent; wait_ex returns
 *      the exit status; NOHANG returns 0 while the child runs.
 *   3. NX_SPAWN_FG: bad arguments refused, the old 56-byte struct still
 *      accepted, a failed spawn leaves the foreground job alone, and Ctrl-C
 *      sent as early as possible always ends the new program. A Ctrl-C that
 *      comes before the program is kept for it, and for no later one.
 *   4. PTY: open, size and mode get/set with their limits; -ENOTTY on a
 *      pipe; then /bin/nxsh on the slave, driven through the master like
 *      the Terminal does: a command, a pipe, a redirect, an exit status,
 *      a syntax error, an over-long line, Ctrl-C ending the foreground job
 *      (status 130) while the shell lives on, and "exit 3" ending the shell
 *      with status 3. Ctrl-C right after a program started, many times;
 *      Ctrl-C at the prompt of a nested shell that has already run a
 *      program; Ctrl-C on two programs joined by a pipe, and on a nested
 *      shell's program in one; a pipe whose first program ends at once.
 *
 * Output goes to the kernel debug log as "[PTYTEST] ..." lines, ending in
 * "RESULT: PASS" or "RESULT: FAIL" (scripts/qemu_run.sh --run ptytest).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <nx/sys.h>

/* ---- ABI numbers and layouts (kernel/include/core/nx_proc.h, nx_pty.h,
 *      nx_file.h; the test keeps its own copies so it checks the ABI) ---- */
#define SYS_PIPE        16
#define SYS_SPAWN_EX    17
#define SYS_FD_CTL      18
#define SYS_WAIT_EX     19
#define SYS_PTY_OPEN    60
#define SYS_PTY_SET_SIZE 61
#define SYS_PTY_GET_SIZE 62
#define SYS_PTY_SET_MODE 63
#define SYS_PTY_GET_MODE 64
#define SYS_PTY_SET_FG  65

#define O_CLOEXEC   0x1000u
#define O_NONBLOCK  0x2000u
#define FD_GET_STATUS 3u
#define FD_SET_STATUS 4u
#define FD_GET_TYPE   5u
#define FD_TYPE_PIPE_READ  3
#define FD_TYPE_PIPE_WRITE 4
#define FD_TYPE_PTY_MASTER 5
#define FD_TYPE_PTY_SLAVE  6

#define SPAWN_WAITABLE  0x1u
#define SPAWN_NEW_JOB   0x2u
#define SPAWN_LOG_STDIO 0x4u
#define SPAWN_FG        0x10u
#define SPAWN_ARGS_V1   56u
#define WAIT_NOHANG     0x1u

#define PTY_ECHO   0x01u
#define PTY_CANON  0x02u
#define PTY_ISIG   0x04u
#define PTY_ONLCR  0x08u
#define PTY_ICRNL  0x10u

#define E_PERM   1
#define E_NOENT  2
#define E_IO     5
#define E_BADF   9
#define E_CHILD  10
#define E_AGAIN  11
#define E_FAULT  14
#define E_INVAL  22
#define E_NOTTY  25
#define E_PIPE   32

typedef struct { int32_t child_fd, parent_fd; } spawn_fd_t;
typedef struct {
    uint32_t size, flags;
    uint64_t path, argv, envp, fd_map;
    uint32_t fd_count, job;
    uint64_t cwd;
    int32_t  pty_fd;
    uint32_t reserved;
} spawn_args_t;
_Static_assert(sizeof(spawn_args_t) == 64, "spawn_ex args v2 are 64 bytes");

typedef struct { uint16_t rows, cols, xpix, ypix; } pty_size_t;
_Static_assert(sizeof(pty_size_t) == 8, "pty size is 8 bytes");

static long sc(long n, long a, long b, long c) { return nxsys_call(n, a, b, c, 0, 0); }

/* ---- Log ---- */

static int g_fail;

static void logs(const char *a, const char *b, long v, int with_v) {
    char m[240];
    size_t n = 0;
    const char *pre = "[PTYTEST] ";
    for (const char *p = pre; *p && n < sizeof(m) - 1; p++) m[n++] = *p;
    for (const char *p = a; p && *p && n < sizeof(m) - 1; p++) m[n++] = *p;
    for (const char *p = b; p && *p && n < sizeof(m) - 1; p++) {
        char ch = *p;
        if (ch == '\n') { if (n < sizeof(m) - 3) { m[n++] = '\\'; m[n++] = 'n'; } continue; }
        if (ch == '\r') { if (n < sizeof(m) - 3) { m[n++] = '\\'; m[n++] = 'r'; } continue; }
        if ((unsigned char)ch < 0x20 || (unsigned char)ch >= 0x7F) ch = '?';
        m[n++] = ch;
    }
    if (with_v) {
        char d[24];
        int i = 23;
        int neg = v < 0;
        unsigned long u = neg ? (unsigned long)(-(v + 1)) + 1ul : (unsigned long)v;
        d[i] = '\0';
        if (u == 0) d[--i] = '0';
        while (u && i > 1) { d[--i] = (char)('0' + u % 10); u /= 10; }
        if (neg) d[--i] = '-';
        if (n < sizeof(m) - 2) m[n++] = ' ';
        for (const char *p = &d[i]; *p && n < sizeof(m) - 2; p++) m[n++] = *p;
    }
    m[n++] = '\n';
    m[n] = '\0';
    nxsys_debug_print(m);
}

static void check(int ok, const char *what, long got) {
    logs(ok ? "ok   " : "FAIL ", what, got, 1);
    if (!ok) g_fail++;
}

/* ---- 1. Pipes ---- */

static void test_pipe(void) {
    int32_t fds[2] = { -1, -1 };
    long r = sc(SYS_PIPE, (long)fds, 0, 0);
    check(r == 0 && fds[0] >= 3 && fds[1] >= 3 && fds[0] != fds[1], "pipe: created", r);
    if (r != 0) return;
    check(sc(SYS_FD_CTL, fds[0], FD_GET_TYPE, 0) == FD_TYPE_PIPE_READ, "pipe: read end type", fds[0]);
    check(sc(SYS_FD_CTL, fds[1], FD_GET_TYPE, 0) == FD_TYPE_PIPE_WRITE, "pipe: write end type", fds[1]);

    char buf[16];
    check(nxsys_write(fds[1], "abc", 3) == 3, "pipe: write 3 bytes", 0);
    memset(buf, 0, sizeof(buf));
    r = nxsys_read(fds[0], buf, sizeof(buf));
    check(r == 3 && memcmp(buf, "abc", 3) == 0, "pipe: read them back", r);
    check(nxsys_read(fds[1], buf, 1) < 0, "pipe: read on the write end refused", 0);

    /* Empty pipe with NONBLOCK: -EAGAIN instead of sleeping */
    sc(SYS_FD_CTL, fds[0], FD_SET_STATUS, O_NONBLOCK);
    r = nxsys_read(fds[0], buf, 1);
    check(r == -E_AGAIN, "pipe: empty + nonblock -> -EAGAIN", r);

    nxsys_close(fds[1]);
    r = nxsys_read(fds[0], buf, 1);
    check(r == 0, "pipe: end of file after the writer closed", r);
    nxsys_close(fds[0]);

    r = sc(SYS_PIPE, (long)fds, 0, 0);
    if (r == 0) {
        nxsys_close(fds[0]);
        r = nxsys_write(fds[1], "x", 1);
        check(r == -E_PIPE, "pipe: write with no reader -> -EPIPE", r);
        nxsys_close(fds[1]);
    }
    r = sc(SYS_PIPE, (long)fds, 0x4, 0);
    check(r == -E_INVAL, "pipe: unknown flag refused", r);
    r = sc(SYS_PIPE, 0x10, 0, 0);
    check(r == -E_FAULT, "pipe: bad pointer refused", r);
}

/* ---- 2. spawn_ex and wait_ex ---- */

static long spawn(const char *path, const char *const *argv, const spawn_fd_t *map,
                  uint32_t n, uint32_t flags, uint32_t job) {
    spawn_args_t a;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.flags = flags;
    a.path = (uint64_t)(uintptr_t)path;
    a.argv = (uint64_t)(uintptr_t)argv;
    a.fd_map = (uint64_t)(uintptr_t)map;
    a.fd_count = n;
    a.job = job;
    return sc(SYS_SPAWN_EX, (long)&a, 0, 0);
}

/* Read until want appears, the end, or timeout_ms. Returns 1 if found. */
static char g_out[8192];
static size_t g_out_len;

static int read_until(int fd, const char *want, uint32_t timeout_ms) {
    uint64_t end = nxsys_time() + timeout_ms;
    for (;;) {
        g_out[g_out_len] = '\0';
        if (want && strstr(g_out, want)) return 1;
        if (nxsys_time() > end) return 0;
        if (g_out_len >= sizeof(g_out) - 1) {
            /* keep the last half */
            size_t keep = sizeof(g_out) / 2;
            memmove(g_out, g_out + g_out_len - keep, keep);
            g_out_len = keep;
        }
        long r = nxsys_read(fd, g_out + g_out_len, sizeof(g_out) - 1 - g_out_len);
        if (r > 0) { g_out_len += (size_t)r; continue; }
        if (r == -E_AGAIN) { nxsys_sleep(20); continue; }
        g_out[g_out_len] = '\0';
        return want ? (strstr(g_out, want) != NULL) : 1;
    }
}

static void test_spawn(void) {
    static const char *const argv_echo[] = { "/bin/nxsh", "-c", "echo spawn-ok", NULL };
    static const char *const argv_exit[] = { "/bin/nxsh", "-c", "exit 5", NULL };
    static const char *const argv_wait[] = { "/bin/nxsh", "-c", "/bin/nxsh -c 'exit 0'", NULL };

    long r;
    spawn_args_t small;
    memset(&small, 0, sizeof(small));
    small.size = 8;
    r = sc(SYS_SPAWN_EX, (long)&small, 0, 0);
    check(r == -E_INVAL, "spawn_ex: size below v1 refused", r);
    r = spawn("/bin/nxsh", argv_echo, NULL, 0, 0x80, 0);
    check(r == -E_INVAL, "spawn_ex: unknown flag refused", r);
    r = spawn("/bin/nxsh", argv_echo, NULL, 0, SPAWN_NEW_JOB, 7);
    check(r == -E_INVAL, "spawn_ex: NEW_JOB with a job refused", r);
    r = spawn("/bin/no-such-program", argv_echo, NULL, 0, SPAWN_WAITABLE, 0);
    check(r == -E_NOENT, "spawn_ex: missing program -> -ENOENT", r);
    r = spawn("/bin/nxsh", argv_echo, NULL, 0, SPAWN_WAITABLE, 999);
    check(r == -E_PERM, "spawn_ex: foreign job -> -EPERM", r);
    spawn_fd_t badmap[1] = { { 1, 77 } };
    r = spawn("/bin/nxsh", argv_echo, badmap, 1, SPAWN_WAITABLE, 0);
    check(r < 0, "spawn_ex: closed parent fd refused", r);
    r = sc(SYS_WAIT_EX, 0, 0, 0);
    check(r == -E_INVAL, "wait_ex: pid 0 refused", r);
    r = sc(SYS_WAIT_EX, -1, 0, 0x8);
    check(r == -E_INVAL, "wait_ex: unknown flag refused", r);

    /* stdout through a pipe */
    int32_t p[2];
    if (sc(SYS_PIPE, (long)p, O_CLOEXEC, 0) != 0) { check(0, "spawn_ex: pipe", 0); return; }
    spawn_fd_t map[2] = { { 1, p[1] }, { 2, p[1] } };
    long pid = spawn("/bin/nxsh", argv_echo, map, 2, SPAWN_WAITABLE | SPAWN_NEW_JOB, 0);
    check(pid > 0, "spawn_ex: /bin/nxsh -c 'echo spawn-ok' started", pid);
    nxsys_close(p[1]);
    g_out_len = 0;
    int found = pid > 0 && read_until(p[0], "spawn-ok\n", 10000);
    check(found, "spawn_ex: child stdout came through the pipe", (long)g_out_len);
    nxsys_close(p[0]);
    if (pid > 0) {
        int32_t st = -1;
        r = sc(SYS_WAIT_EX, pid, (long)&st, 0);
        check(r == pid && st == 0, "wait_ex: status 0", st);
    }

    pid = spawn("/bin/nxsh", argv_exit, NULL, 0, SPAWN_WAITABLE | SPAWN_LOG_STDIO, 0);
    if (pid > 0) {
        int32_t st = -1;
        r = sc(SYS_WAIT_EX, pid, (long)&st, 0);
        check(r == pid && st == 5, "wait_ex: 'exit 5' gives status 5", st);
    } else {
        check(0, "spawn_ex: exit-5 child", pid);
    }

    pid = spawn("/bin/nxsh", argv_wait, NULL, 0, SPAWN_WAITABLE | SPAWN_LOG_STDIO, 0);
    if (pid > 0) {
        int32_t st = -1;
        r = sc(SYS_WAIT_EX, pid, (long)&st, WAIT_NOHANG);
        check(r == 0 || r == pid, "wait_ex: NOHANG returns at once", r);
        if (r == 0) r = sc(SYS_WAIT_EX, pid, (long)&st, 0);
        check(r == pid && st == 0, "wait_ex: nested shell status 0", st);
    }
    r = sc(SYS_WAIT_EX, -1, 0, WAIT_NOHANG);
    check(r == -E_CHILD, "wait_ex: no children left -> -ECHILD", r);
}

/* ---- 3. PTY and nxsh on it ---- */

static int g_master = -1;

static void send(const char *s) {
    size_t n = strlen(s);
    long w = nxsys_write(g_master, s, n);
    if (w != (long)n) logs("short write to the master: ", s, w, 1);
}

/* Send a command line, wait for want in the output after it. */
static int step(const char *line, const char *want, const char *what) {
    g_out_len = 0;
    g_out[0] = '\0';
    send(line);
    int ok = read_until(g_master, want, 15000);
    check(ok, what, 0);
    if (!ok) logs("  output: ", g_out, 0, 0);
    return ok;
}

/* Start /bin/cat on the slave: it reads the terminal until something ends it. */
static long spawn_cat(int slave, uint32_t size, uint32_t flags, int pty_fd, uint32_t reserved,
                      const char *path) {
    static const char *const argv_cat[] = { "/bin/cat", NULL };
    static spawn_fd_t map[3];
    for (int k = 0; k < 3; k++) { map[k].child_fd = k; map[k].parent_fd = slave; }
    spawn_args_t a;
    memset(&a, 0, sizeof(a));
    a.size = size;
    a.flags = flags;
    a.path = (uint64_t)(uintptr_t)path;
    a.argv = (uint64_t)(uintptr_t)argv_cat;
    a.fd_map = (uint64_t)(uintptr_t)map;
    a.fd_count = 3;
    a.pty_fd = pty_fd;
    a.reserved = reserved;
    return sc(SYS_SPAWN_EX, (long)&a, 0, 0);
}

/* Exit status of pid, or -1 when it is still running after ms (then ended). */
static int32_t status_of(long pid, uint32_t ms) {
    int32_t st = -1;
    uint64_t end = nxsys_time() + ms;
    for (;;) {
        long r = sc(SYS_WAIT_EX, pid, (long)&st, WAIT_NOHANG);
        if (r == pid) return st;
        if (r < 0 || nxsys_time() > end) break;
        nxsys_sleep(2);
    }
    nxsys_proc_kill((uint32_t)pid, NXSYS_PROC_KILL_KILL, 0);
    sc(SYS_WAIT_EX, pid, 0, 0);
    return -1;
}

/* 1 when a new foreground program is still there after 200 ms, and a Ctrl-C
 * then ends it. */
static int stays(int slave, int master, int log) {
    long pid = spawn_cat(slave, sizeof(spawn_args_t), SPAWN_WAITABLE | SPAWN_NEW_JOB | SPAWN_FG,
                         slave, 0, "/bin/cat");
    if (pid <= 0) return 0;
    nxsys_sleep(200);
    long w = sc(SYS_WAIT_EX, pid, 0, WAIT_NOHANG);
    if (w != 0) return 0;
    nxsys_write(master, "\x03", 1);
    int32_t st = status_of(pid, 3000);
    if (st != 130 && log) logs("  later Ctrl-C gave status ", "", st, 1);
    return st == 130;
}

#define FG_ROUNDS 60

static void test_spawn_fg(void) {
    const uint32_t v2 = sizeof(spawn_args_t);
    const uint32_t fl = SPAWN_WAITABLE | SPAWN_NEW_JOB;
    int32_t fds[2] = { -1, -1 }, p[2] = { -1, -1 };
    long r = sc(SYS_PTY_OPEN, (long)fds, O_CLOEXEC, 0);
    check(r == 0, "fg: pty.open", r);
    if (r != 0) return;
    int master = fds[0], slave = fds[1];

    r = spawn_cat(slave, SPAWN_ARGS_V1, fl | SPAWN_FG, slave, 0, "/bin/cat");
    check(r == -E_INVAL, "fg: flag with the 56-byte struct refused", r);
    r = spawn_cat(slave, v2, fl | SPAWN_FG, slave, 1, "/bin/cat");
    check(r == -E_INVAL, "fg: reserved field set refused", r);
    r = spawn_cat(slave, v2, fl | SPAWN_FG, 63, 0, "/bin/cat");
    check(r == -E_BADF, "fg: closed fd -> -EBADF", r);
    if (sc(SYS_PIPE, (long)p, O_CLOEXEC, 0) == 0) {
        r = spawn_cat(slave, v2, fl | SPAWN_FG, p[0], 0, "/bin/cat");
        check(r == -E_NOTTY, "fg: a pipe -> -ENOTTY", r);
        nxsys_close(p[0]);
        nxsys_close(p[1]);
    }

    /* The old struct, and pty_fd without the flag: not the foreground job */
    r = spawn_cat(slave, SPAWN_ARGS_V1, fl, slave, 0, "/bin/cat");
    check(r > 0, "fg: the 56-byte struct still starts a program", r);
    if (r > 0) {
        nxsys_write(master, "\x03", 1);
        nxsys_sleep(50);
        long w = sc(SYS_WAIT_EX, r, 0, WAIT_NOHANG);
        check(w == 0, "fg: without the flag Ctrl-C does not end it", w);
        nxsys_proc_kill((uint32_t)r, NXSYS_PROC_KILL_KILL, 0);
        if (w == 0) sc(SYS_WAIT_EX, r, 0, 0);
        sc(SYS_PTY_SET_FG, slave, 0, 0);        /* forget the kept Ctrl-C */
    }

    r = spawn_cat(slave, v2, fl | SPAWN_FG, slave, 0, "/bin/cat");
    check(r > 0, "fg: started in the foreground", r);
    if (r > 0) {
        long bad = spawn_cat(slave, v2, fl | SPAWN_FG, slave, 0, "/bin/no-such-program");
        check(bad == -E_NOENT, "fg: missing program -> -ENOENT", bad);
        nxsys_sleep(50);
        check(sc(SYS_WAIT_EX, r, 0, WAIT_NOHANG) == 0, "fg: the program still runs", r);
        nxsys_write(master, "\x03", 1);
        int32_t st = status_of(r, 3000);
        check(st == 130, "fg: a failed spawn left the foreground job alone", st);
    }

    /* As early as possible, after giving the CPU away, and a little later */
    int lost = 0, failed = 0, st = 0;
    for (int i = 0; i < FG_ROUNDS; i++) {
        long pid = spawn_cat(slave, v2, fl | SPAWN_FG, i & 1 ? master : slave, 0, "/bin/cat");
        if (pid <= 0) { failed++; continue; }
        if (i % 3 == 1) nxsys_yield();
        if (i % 3 == 2) nxsys_sleep((uint32_t)(i % 7));
        nxsys_write(master, "\x03", 1);
        if (status_of(pid, 3000) != 130) lost++;
        char sink[256];
        sc(SYS_FD_CTL, master, FD_SET_STATUS, O_NONBLOCK);
        while (nxsys_read(master, sink, sizeof(sink)) > 0) { }
    }
    check(failed == 0, "fg: every start worked (failed)", failed);
    check(lost == 0, "fg: no early Ctrl-C was lost (lost)", lost);

    /* Ctrl-C before the program exists: kept for it, used once, and gone
     * when something typed later has been read or no job is set */
    nxsys_write(master, "\x03", 1);
    r = spawn_cat(slave, v2, fl | SPAWN_FG, slave, 0, "/bin/cat");
    st = r > 0 ? status_of(r, 3000) : -2;
    check(st == 130, "early: Ctrl-C before the start ends the program", st);
    check(stays(slave, master, 1), "early: used only once", 0);

    nxsys_write(master, "\x03", 1);
    r = spawn_cat(slave, v2, fl, slave, 0, "/bin/cat");
    if (r > 0) {
        nxsys_sleep(100);
        long w = sc(SYS_WAIT_EX, r, 0, WAIT_NOHANG);
        check(w == 0, "early: a program that is not the foreground job lives", w);
        sc(SYS_PTY_SET_FG, slave, r, 0);
        st = status_of(r, 3000);
        check(st == 130, "early: pty.set_fg uses it too", st);
    } else {
        check(0, "early: program started", r);
    }

    nxsys_write(master, "\x03", 1);
    sc(SYS_PTY_SET_FG, slave, 0, 0);
    check(stays(slave, master, 1), "early: forgotten when no job is set", 0);

    char line[8];
    nxsys_write(master, "\x03x\r", 3);
    r = nxsys_read(slave, line, sizeof(line));
    check(r == 2 && line[0] == 'x', "early: a line typed after it is read", r);
    check(stays(slave, master, 1), "early: forgotten once that line was read", 0);

    /* After a hang-up nothing could end the job: refused */
    nxsys_close(master);
    r = spawn_cat(slave, v2, fl | SPAWN_FG, slave, 0, "/bin/cat");
    check(r == -E_IO, "fg: terminal hung up -> -EIO", r);
    if (r > 0) status_of(r, 0);
    nxsys_close(slave);
}

/* Wait until exactly want processes named "cat" live. Returns 1 if so in time. */
static int wait_cats(int want, uint32_t ms) {
    static nxsys_proc_entry_t e[128];
    uint64_t end = nxsys_time() + ms;
    for (;;) {
        long n = nxsys_proc_list(e, 128, sizeof(e[0]));
        int cats = 0;
        for (long i = 0; i < n && i < 128; i++)
            if (e[i].state != 5 /* ended, not collected */ && strcmp(e[i].name, "cat") == 0) cats++;
        if (n > 0 && cats == want) return 1;
        if (nxsys_time() > end) return 0;
        nxsys_sleep(10);
    }
}

/* As step(), but silent when it works: for rounds. */
static int quiet_step(const char *line, const char *want) {
    g_out_len = 0;
    g_out[0] = '\0';
    send(line);
    return read_until(g_master, want, 15000);
}

/* Ctrl-C as soon as the shell has handed the terminal over (canonical mode
 * is back), whether the program has started by then or not. */
static void early_rounds(const char *what) {
    int bad = 0;
    for (int i = 0; i < 20 && !bad; i++) {
        send("/bin/cat\r");
        uint64_t end = nxsys_time() + 15000;
        while (!(sc(SYS_PTY_GET_MODE, g_master, 0, 0) & PTY_CANON) && nxsys_time() < end) nxsys_yield();
        if (!quiet_step("\x03", "nxsh ~ ! ") || !wait_cats(0, 3000)) bad = 1;
    }
    check(!bad, what, bad);
    if (bad) logs("  output: ", g_out, 0, 0);
}

static void test_pty(void) {
    int32_t fds[2] = { -1, -1 };
    long r = sc(SYS_PTY_OPEN, (long)fds, 0x40, 0);
    check(r == -E_INVAL, "pty.open: unknown flag refused", r);
    r = sc(SYS_PTY_OPEN, (long)fds, O_CLOEXEC, 0);
    check(r == 0, "pty.open", r);
    if (r != 0) return;
    g_master = fds[0];
    int slave = fds[1];
    check(sc(SYS_FD_CTL, g_master, FD_GET_TYPE, 0) == FD_TYPE_PTY_MASTER, "pty: master type", g_master);
    check(sc(SYS_FD_CTL, slave, FD_GET_TYPE, 0) == FD_TYPE_PTY_SLAVE, "pty: slave type", slave);

    pty_size_t sz = { 0, 0, 0, 0 };
    r = sc(SYS_PTY_GET_SIZE, g_master, (long)&sz, 0);
    check(r == 0 && sz.rows == 24 && sz.cols == 80, "pty: default size 24x80", r);
    pty_size_t big = { 2000, 80, 0, 0 };
    r = sc(SYS_PTY_SET_SIZE, g_master, (long)&big, 0);
    check(r == -E_INVAL, "pty: 2000 rows refused", r);
    pty_size_t set = { 30, 100, 0, 0 };
    r = sc(SYS_PTY_SET_SIZE, g_master, (long)&set, 0);
    memset(&sz, 0, sizeof(sz));
    sc(SYS_PTY_GET_SIZE, slave, (long)&sz, 0);
    check(r == 0 && sz.rows == 30 && sz.cols == 100, "pty: size set and read from the slave", r);
    r = sc(SYS_PTY_GET_MODE, slave, 0, 0);
    check(r == (long)(PTY_ECHO | PTY_CANON | PTY_ISIG | PTY_ONLCR | PTY_ICRNL), "pty: default mode", r);
    r = sc(SYS_PTY_SET_MODE, slave, 0x100, 0);
    check(r == -E_INVAL, "pty: unknown mode bit refused", r);

    int32_t p[2];
    if (sc(SYS_PIPE, (long)p, O_CLOEXEC, 0) == 0) {
        r = sc(SYS_PTY_GET_MODE, p[0], 0, 0);
        check(r == -E_NOTTY, "pty: mode on a pipe -> -ENOTTY", r);
        r = sc(SYS_PTY_SET_FG, p[0], 0, 0);
        check(r == -E_NOTTY, "pty: set_fg on a pipe -> -ENOTTY", r);
        nxsys_close(p[0]);
        nxsys_close(p[1]);
    }
    r = sc(SYS_PTY_SET_FG, g_master, 4242, 0);
    check(r == -E_PERM, "pty: set_fg to a foreign job -> -EPERM", r);

    /* nxsh on the slave, as the Terminal starts it */
    static const char *const argv_sh[] = { "/bin/nxsh", NULL };
    static const char *const envp_sh[] = { "HOME=/Users", "PATH=/bin:/apps", "TERM=nx", NULL };
    spawn_args_t a;
    memset(&a, 0, sizeof(a));
    spawn_fd_t map[3] = { { 0, slave }, { 1, slave }, { 2, slave } };
    a.size = sizeof(a);
    a.flags = SPAWN_WAITABLE | SPAWN_NEW_JOB;
    a.path = (uint64_t)(uintptr_t)"/bin/nxsh";
    a.argv = (uint64_t)(uintptr_t)argv_sh;
    a.envp = (uint64_t)(uintptr_t)envp_sh;
    a.fd_map = (uint64_t)(uintptr_t)map;
    a.fd_count = 3;
    a.cwd = (uint64_t)(uintptr_t)"/Users";
    long pid = sc(SYS_SPAWN_EX, (long)&a, 0, 0);
    check(pid > 0, "nxsh started on the PTY", pid);
    nxsys_close(slave);
    if (pid <= 0) { nxsys_close(g_master); return; }
    sc(SYS_FD_CTL, g_master, FD_SET_STATUS, O_NONBLOCK);

    g_out_len = 0;
    check(read_until(g_master, "nxsh ~ $ ", 15000), "nxsh: prompt in /Users (HOME as ~)", 0);
    step("pwd\r", "\r\n/Users\r\n", "nxsh: pwd");
    step("echo hello  \"quoted  words\" 'single'\r", "hello quoted  words single\r\n", "nxsh: echo with quoting");
    step("echo 'echo PIPED''-OK' | /bin/nxsh\r", "PIPED-OK", "nxsh: pipe into a second shell");
    step("echo REDIR-OK > /tmp/ptytest.txt\r", "nxsh ~ $ ", "nxsh: redirect to a file");
    {
        char fb[32];
        memset(fb, 0, sizeof(fb));
        long fd = nxsys_open("/tmp/ptytest.txt", NXSYS_O_RDONLY, 0);
        long n = fd >= 0 ? nxsys_read((int)fd, fb, sizeof(fb) - 1) : fd;
        if (fd >= 0) nxsys_close((int)fd);
        check(n == 9 && memcmp(fb, "REDIR-OK\n", 9) == 0, "nxsh: the file holds the echoed line", n);
    }
    step("/bin/nxsh -c 'echo IN:$X' < /tmp/ptytest.txt\r", "IN:\r\n", "nxsh: input redirect and unset variable");
    step("/bin/nxsh -c 'exit 7'\r", "nxsh ~ ! ", "nxsh: nonzero status marks the prompt");
    step("echo st=$?\r", "st=7\r\n", "nxsh: $? is 7");
    step("echo a | | b\r", "nxsh: ", "nxsh: syntax error reported");
    step("echo $?\r", "\r\n2\r\n", "nxsh: syntax error status 2");
    step("no-such-cmd\r", "not found", "nxsh: unknown command reported");
    step("echo $?\r", "\r\n127\r\n", "nxsh: not found status 127");
    {
        /* A line longer than the PTY line limit (1024): refused, the
         * shell lives on. */
        static char longline[1300];
        memset(longline, 'x', sizeof(longline) - 2);
        longline[sizeof(longline) - 2] = '\r';
        longline[sizeof(longline) - 1] = '\0';
        g_out_len = 0;
        send(longline);
        read_until(g_master, NULL, 1500);
        step("echo alive-after-long-line\r", "alive-after-long-line\r\n", "nxsh: still working after a 1298-byte line");
    }
    step("echo bad\x01\x7f" "byte\r", "nxsh ~ ", "nxsh: control byte in a line handled");

    /* Ctrl-C: a second interactive shell is the foreground job; ^C ends it
     * (status 130) and the first shell prompts again. */
    step("/bin/nxsh\r", "Type 'help'", "nxsh: nested shell running in the foreground");
    read_until(g_master, "$ ", 3000);
    step("\x03", "nxsh ~ ! ", "nxsh: Ctrl-C ended the foreground job, shell still alive");
    step("echo cc=$?\r", "cc=130\r\n", "nxsh: Ctrl-C status 130");

    /* The same without a pause, again and again: Ctrl-C can arrive while the
     * outer shell has not run since it started the program. Whether it does
     * is up to the scheduler; test_spawn_fg() checks the kernel side firmly. */
    int bad = 0;
    for (int i = 0; i < 15 && !bad; i++) {
        if (!quiet_step("/bin/nxsh\r", "Type 'help'")) bad = 1;
        else if (!quiet_step("\x03", "nxsh ~ ! ")) bad = 1;
    }
    check(!bad, "nxsh: Ctrl-C right after the start, 15 times", bad);
    if (bad) logs("  output: ", g_out, 0, 0);

    early_rounds("nxsh: Ctrl-C as soon as the shell has the line, 20 times");

    /* A nested shell stays the foreground job after it has run a program */
    step("/bin/nxsh\r", "Type 'help'", "nxsh: second nested shell");
    check(read_until(g_master, "$ ", 15000), "nxsh: nested prompt", 0);
    step("export WHO=in\r", "nxsh ~ $ ", "nxsh: mark the nested shell");
    early_rounds("nxsh: the same in a nested shell");
    step("echo in=$WHO.\r", "in=in.\r\n", "nxsh: the nested shell is still there");
    check(read_until(g_master, "nxsh ~ $ ", 15000), "nxsh: nested prompt again", 0);
    step("/bin/nxsh -c 'echo IN''NER'\r", "INNER\r\n", "nxsh: a program in the nested shell");
    check(read_until(g_master, "nxsh ~ $ ", 15000), "nxsh: nested prompt after the program", 0);
    step("\x03", "nxsh ~ ! ", "nxsh: Ctrl-C at the nested prompt after a program");
    /* No mark: the outer shell answers, so the nested one has ended */
    step("echo nc=$?-$WHO.\r", "nc=130-.\r\n", "nxsh: nested shell ended with status 130");

    /* Two programs in one job */
    send("/bin/cat | /bin/cat\r");
    check(wait_cats(2, 15000), "nxsh: both programs of a pipe run", 0);
    step("\x03", "nxsh ~ ! ", "nxsh: Ctrl-C ends both programs of a pipe");
    check(wait_cats(0, 3000), "nxsh: neither program is left", 0);
    step("echo pc=$?\r", "pc=130\r\n", "nxsh: pipe status 130");
    check(read_until(g_master, "nxsh ~ $ ", 15000), "nxsh: prompt after the pipe", 0);

    /* A nested shell's program keeps the foreground when the outer shell
     * starts the rest of the pipe. Ctrl-C ends that program; the other one
     * then reads the end of the pipe. */
    bad = 0;
    for (int i = 0; i < 10 && !bad; i++) {
        if (!quiet_step("/bin/nxsh -c '/bin/cat' | /bin/cat\r", "\r\n")) bad = 4;
        else if (!wait_cats(2, 15000)) bad = 1;
        else if (!quiet_step("\x03", "nxsh ~ ")) bad = 2;
        else if (!wait_cats(0, 3000)) bad = 3;
    }
    check(!bad, "nxsh: Ctrl-C reaches a nested shell's program in a pipe, 10 times", bad);

    /* The first program can end before the second one starts */
    bad = 0;
    for (int i = 0; i < 10 && !bad; i++) {
        if (!quiet_step("/bin/nxsh -c 'exit 0' | /bin/nxsh -c 'echo TWO''-OK'\r", "TWO-OK\r\n")) bad = 1;
        else if (!read_until(g_master, "$ ", 3000)) bad = 1;
    }
    check(!bad, "nxsh: pipe whose first program ends at once, 10 times", bad);
    if (bad) logs("  output: ", g_out, 0, 0);

    /* A built-in with more output than a pipe holds (4096 bytes), for a
     * program that ends without reading it */
    {
        static char set[600];
        bad = 0;
        for (char c = '0'; c <= '9' && !bad; c++) {
            memcpy(set, "export BIG0=", 12);
            set[10] = c;
            memset(set + 12, 'x', 480);
            set[492] = '\r';
            set[493] = '\0';
            if (!quiet_step(set, "\r\n") || !read_until(g_master, "nxsh ~ $ ", 15000)) bad = 1;
        }
        check(!bad, "nxsh: ten long variables set", bad);
        step("env | /bin/nxsh -c 'exit 6'\r", "nxsh ~ ! ", "nxsh: built-in into a program that does not read");
        step("echo bp=$?\r", "bp=6\r\n", "nxsh: its status 6");
    }

    step("exit 3\r", "", "nxsh: exit sent");
    /* With a limit: after a lost Ctrl-C another program takes the "exit 3" */
    int32_t st = status_of(pid, 15000);
    check(st == 3, "nxsh: 'exit 3' gives status 3", st);
    g_out_len = 0;
    char b[64];
    long rr = 0;
    for (int i = 0; i < 50; i++) {
        rr = nxsys_read(g_master, b, sizeof(b));
        if (rr != -E_AGAIN && rr <= 0) break;
        nxsys_sleep(20);
    }
    check(rr <= 0 && rr != -E_AGAIN, "pty: master sees the end once the shell exited", rr);
    nxsys_close(g_master);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    logs("start: pipe, spawn_ex, wait_ex, PTY and /bin/nxsh", "", 0, 0);
    if (!nxsys_abi_has(0x80)) {
        logs("the kernel does not report NX_ABI_FLAG_PTY", "", 0, 0);
        g_fail++;
    }
    test_pipe();
    test_spawn();
    test_spawn_fg();
    test_pty();
    if (g_fail) {
        logs("failures:", "", g_fail, 1);
        nxsys_debug_print("[PTYTEST] RESULT: FAIL\n");
        return 1;
    }
    logs("ptytest: done", "", 0, 0);
    nxsys_debug_print("[PTYTEST] RESULT: PASS\n");
    return 0;
}
