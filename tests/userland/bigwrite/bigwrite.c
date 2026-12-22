/*
 * NeolyxOS bigwrite - a large file can be written to the system disk
 *
 * Every other test writes a few bytes, which hid a FAT driver that read the
 * allocation table from the disk once per entry for every cluster: a few
 * hundred KB froze the machine for minutes (ops #604).
 *
 * Each run, twice (the second pass reuses the name after a delete):
 *   1. writes 300 KB to /Users/Shared/bigwrite.bin in 4 KB calls, with a
 *      "[BIGWRITE] at <KB> KB" line every 20 KB, then fsync;
 *   2. reads the file back and compares every byte;
 *   3. deletes it.
 * Prints "[BIGWRITE] RESULT: PASS" (or FAIL on any error).
 *
 * The uptime clock stands still inside a system call, so the test does not
 * time itself: time the serial lines from outside the machine.
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>

#define SYS_EXIT        1
#define SYS_OPEN        20
#define SYS_CLOSE       21
#define SYS_READ        22
#define SYS_WRITE       23
#define SYS_UNLINK      27
#define SYS_FSYNC       36
#define SYS_DEBUG_PRINT 127

#define O_RDONLY        0x0001
#define O_WRONLY        0x0002
#define O_CREATE        0x0100
#define O_TRUNC         0x0200

#define CHUNK           4096
#define FILE_SIZE       (300 * 1024)
#define REPORT_EVERY    (20 * 1024)
#define PASSES          2

static const char *const PATH = "/Users/Shared/bigwrite.bin";
static uint8_t g_buf[CHUNK];

static inline int64_t sc3(int64_t n, int64_t a1, int64_t a2, int64_t a3) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return r;
}

/* "[BIGWRITE] <text><value><tail>" on the serial log */
static void say(const char *text, int64_t value, const char *tail) {
    char line[128];
    char digits[21];
    int n = 0, i = 20;
    uint64_t u = value < 0 ? (uint64_t)(-value) : (uint64_t)value;
    digits[i] = '\0';
    do { digits[--i] = (char)('0' + u % 10); u /= 10; } while (u);
    if (value < 0) digits[--i] = '-';
    const char *parts[4] = { "[BIGWRITE] ", text, &digits[i], tail };
    for (int p = 0; p < 4; p++) {
        for (const char *s = parts[p]; *s && n < (int)sizeof(line) - 2; s++) line[n++] = *s;
    }
    line[n++] = '\n';
    line[n] = '\0';
    sc3(SYS_DEBUG_PRINT, (int64_t)line, 0, 0);
}

static void finish(int ok) {
    sc3(SYS_DEBUG_PRINT, (int64_t)(ok ? "[BIGWRITE] RESULT: PASS\n" : "[BIGWRITE] RESULT: FAIL\n"), 0, 0);
    sc3(SYS_EXIT, ok ? 0 : 1, 0, 0);
    for (;;) __asm__ volatile("pause");
}

static void fail(const char *what, int64_t rc) {
    say(what, rc, "");
    finish(0);
}

/* Differs between passes and between clusters, so a lost, repeated or
 * swapped cluster is seen */
static uint8_t pattern(int pass, uint32_t pos) {
    return (uint8_t)(pos ^ (pos >> 8) * 31u ^ (pos >> 16) * 7u ^ (uint32_t)pass * 85u);
}

static void run_pass(int pass) {
    int64_t fd = sc3(SYS_OPEN, (int64_t)PATH, O_WRONLY | O_CREATE | O_TRUNC, 0644);
    if (fd < 0) fail("FAIL: open for writing rc=", fd);
    say("pass ", pass, " start");
    for (uint32_t pos = 0; pos < FILE_SIZE; pos += CHUNK) {
        for (uint32_t i = 0; i < CHUNK; i++) g_buf[i] = pattern(pass, pos + i);
        int64_t w = sc3(SYS_WRITE, fd, (int64_t)g_buf, CHUNK);
        if (w != CHUNK) fail("FAIL: write rc=", w);
        if ((pos + CHUNK) % REPORT_EVERY == 0) say("at ", (pos + CHUNK) / 1024, " KB");
    }
    int64_t rc = sc3(SYS_FSYNC, fd, 0, 0);
    if (rc != 0) fail("FAIL: fsync rc=", rc);
    rc = sc3(SYS_CLOSE, fd, 0, 0);
    if (rc != 0) fail("FAIL: close rc=", rc);
    say("pass ", pass, " written");

    fd = sc3(SYS_OPEN, (int64_t)PATH, O_RDONLY, 0);
    if (fd < 0) fail("FAIL: open for reading rc=", fd);
    uint32_t pos = 0;
    for (;;) {
        int64_t n = sc3(SYS_READ, fd, (int64_t)g_buf, CHUNK);
        if (n < 0) fail("FAIL: read rc=", n);
        if (n == 0) break;
        for (int64_t i = 0; i < n; i++, pos++) {
            if (pos >= FILE_SIZE || g_buf[i] != pattern(pass, pos)) fail("FAIL: wrong byte at ", pos);
        }
    }
    if (pos != FILE_SIZE) fail("FAIL: file is short, bytes=", pos);
    sc3(SYS_CLOSE, fd, 0, 0);
    say("pass ", pass, " verified");

    rc = sc3(SYS_UNLINK, (int64_t)PATH, 0, 0);
    if (rc != 0) fail("FAIL: delete rc=", rc);
    say("pass ", pass, " deleted");
}

void _start(void) {
    for (int pass = 1; pass <= PASSES; pass++) run_pass(pass);
    finish(1);
}
