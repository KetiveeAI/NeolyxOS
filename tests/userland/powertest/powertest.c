/*
 * NeolyxOS powertest - a file written before Shut Down / Restart survives
 *
 * Spec: docs/kernel/proposals/shutdown-flush.md (tests).
 *
 * Each run:
 *   1. reads /Users/Shared/powertest.txt if it exists and prints
 *      "[POWERTEST] FOUND <token>" (or "[POWERTEST] NONE" on a fresh disk);
 *   2. writes a new token there, calls fsync (36) and prints
 *      "[POWERTEST] WROTE <token>";
 *   3. checks that an ordinary app cannot shut down or restart (-EPERM,
 *      nothing turned off) and that fsync on a closed fd is -EBADF;
 *   4. prints "[POWERTEST] RESULT: PASS" (or FAIL on any error).
 *
 * The QEMU check (docs/kernel/proposals/shutdown-flush.md) runs it, shuts
 * the machine down from the desktop, boots the same disk again, runs it
 * again and compares FOUND with the WROTE of the previous boot.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>

#define SYS_EXIT        1
#define SYS_TIME        3
#define SYS_GETPID      5
#define SYS_OPEN        20
#define SYS_CLOSE       21
#define SYS_READ        22
#define SYS_WRITE       23
#define SYS_FSYNC       36
#define SYS_REBOOT      100
#define SYS_SHUTDOWN    101
#define SYS_DEBUG_PRINT 127

#define EPERM           1
#define EBADF           9

#define O_RDONLY        0x0001
#define O_WRONLY        0x0002
#define O_CREATE        0x0100
#define O_TRUNC         0x0200
#define ENOENT          2

static const char *const PATH = "/Users/Shared/powertest.txt";
static const char PREFIX[] = "NXPOWERTEST ";

static inline int64_t sc1(int64_t n, int64_t a1) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1) : "rcx", "r11", "memory");
    return r;
}
static inline int64_t sc3(int64_t n, int64_t a1, int64_t a2, int64_t a3) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return r;
}

static char g_line[160];
static int g_len;
static void out_str(const char *s) { while (*s && g_len < (int)sizeof(g_line) - 1) g_line[g_len++] = *s++; }
static void out_dec(uint64_t u) {
    char b[21]; int i = 20; b[i] = '\0';
    if (u == 0) b[--i] = '0';
    while (u && i > 0) { b[--i] = (char)('0' + u % 10); u /= 10; }
    out_str(&b[i]);
}
static void out_sdec(int64_t v) { if (v < 0) { out_str("-"); out_dec((uint64_t)(-v)); } else out_dec((uint64_t)v); }
static void flush(void) { g_line[g_len] = '\0'; sc1(SYS_DEBUG_PRINT, (int64_t)g_line); g_len = 0; }

static void finish(int ok) {
    out_str(ok ? "[POWERTEST] RESULT: PASS\n" : "[POWERTEST] RESULT: FAIL\n");
    flush();
    sc1(SYS_EXIT, ok ? 0 : 1);
    for (;;) __asm__ volatile("pause");
}
static void fail(const char *what, int64_t rc) {
    out_str("[POWERTEST] FAIL: "); out_str(what); out_str(" rc="); out_sdec(rc); out_str("\n");
    flush();
    finish(0);
}

/* Read the old token. Returns 1 found, 0 none; fails on anything else. */
static int read_old(char *tok, int cap) {
    int64_t fd = sc3(SYS_OPEN, (int64_t)PATH, O_RDONLY, 0);
    if (fd == -ENOENT) return 0;
    if (fd < 0) fail("open for reading", fd);
    char buf[64];
    int64_t n = sc3(SYS_READ, fd, (int64_t)buf, (int64_t)sizeof(buf) - 1);
    sc1(SYS_CLOSE, fd);
    if (n < 0) fail("read", n);
    buf[n] = '\0';
    int p = (int)sizeof(PREFIX) - 1;
    for (int i = 0; i < p; i++) if (buf[i] != PREFIX[i]) fail("old file has the wrong contents", n);
    int k = 0;
    while (buf[p + k] >= '0' && buf[p + k] <= '9' && k < cap - 1) { tok[k] = buf[p + k]; k++; }
    tok[k] = '\0';
    if (k == 0 || buf[p + k] != '\n') fail("old file is truncated", n);
    return 1;
}

void _start(void) {
    char old[32];
    if (read_old(old, (int)sizeof(old))) {
        out_str("[POWERTEST] FOUND "); out_str(old); out_str("\n");
    } else {
        out_str("[POWERTEST] NONE\n");
    }
    flush();

    /* New token: uptime in ms * 1000 + pid, different on every run */
    uint64_t tok = (uint64_t)sc1(SYS_TIME, 0) * 1000u + (uint64_t)sc1(SYS_GETPID, 0) % 1000u;
    char text[48];
    int n = 0;
    for (int i = 0; PREFIX[i]; i++) text[n++] = PREFIX[i];
    char d[21]; int i = 20; d[i] = '\0';
    if (tok == 0) d[--i] = '0';
    while (tok) { d[--i] = (char)('0' + tok % 10); tok /= 10; }
    for (; d[i]; i++) text[n++] = d[i];
    text[n++] = '\n';

    int64_t fd = sc3(SYS_OPEN, (int64_t)PATH, O_WRONLY | O_CREATE | O_TRUNC, 0644);
    if (fd < 0) fail("open for writing", fd);
    int64_t w = sc3(SYS_WRITE, fd, (int64_t)text, n);
    if (w != n) fail("write", w);
    int64_t s = sc1(SYS_FSYNC, fd);
    if (s != 0) fail("fsync", s);
    int64_t c = sc1(SYS_CLOSE, fd);
    if (c != 0) fail("close", c);

    text[n - 1] = '\0';
    out_str("[POWERTEST] WROTE "); out_str(text + sizeof(PREFIX) - 1); out_str("\n");
    flush();

    /* Only system processes (the desktop) may turn the machine off */
    int64_t r = sc1(SYS_SHUTDOWN, 0);
    if (r != -EPERM) fail("shutdown from an app was not refused", r);
    r = sc1(SYS_REBOOT, 0);
    if (r != -EPERM) fail("reboot from an app was not refused", r);
    r = sc1(SYS_SHUTDOWN, 0x80);
    if (r != -EPERM) fail("shutdown with bad flags from an app: privilege not checked first", r);
    r = sc1(SYS_FSYNC, 60);
    if (r != -EBADF) fail("fsync on a closed fd", r);
    out_str("[POWERTEST] PASS: apps get -EPERM from shutdown/reboot, fsync(closed) is -EBADF\n");
    flush();
    finish(1);
}
