/*
 * NeolyxOS fswork - file work for scripts/qemu_fs_cut_test.py
 *
 * Reads /Users/Shared/fswork.mode when it starts:
 *   c<digit>  work without end: write whole files, replace a settings file,
 *             append to a log, rename, move between folders, delete, make and
 *             remove folders. Every step is reported on the serial log before
 *             it starts and once it is on the disk (fsync), so the script that
 *             cuts the power knows what must be there afterwards. The digit
 *             is part of each file's number: a new one for every start.
 *   b         timed work: a large file written, read and copied, and many
 *             small files. The uptime clock stands still inside a system
 *             call, so the script times the lines from outside the machine.
 *
 * The first 8 bytes of a file are its number and its size (32 bits each); the
 * rest follows from the number (pattern()).
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>

#define SYS_EXIT        1
#define SYS_SLEEP       2
#define SYS_OPEN        20
#define SYS_CLOSE       21
#define SYS_READ        22
#define SYS_WRITE       23
#define SYS_UNLINK      27
#define SYS_MKDIR       31
#define SYS_RMDIR       32
#define SYS_RENAME      35
#define SYS_FSYNC       36
#define SYS_DEBUG_PRINT 127

#define O_RDONLY        0x0001
#define O_WRONLY        0x0002
#define O_CREATE        0x0100
#define O_TRUNC         0x0200
#define O_APPEND        0x0400

#define ROOT            "/Users/Shared/fswork"
#define EEXIST          17
#define KEEP            24              /* files there at one time */
#define BIG             (8u * 1024 * 1024)

static uint8_t g_buf[64 * 1024];

static inline int64_t sc3(int64_t n, int64_t a1, int64_t a2, int64_t a3) {
    int64_t r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a1), "S"(a2), "d"(a3) : "rcx", "r11", "memory");
    return r;
}

/* Appends @s at out[n] */
static int put(char *out, int n, const char *s) {
    while (*s) out[n++] = *s++;
    out[n] = '\0';
    return n;
}

static int put_num(char *out, int n, uint32_t v) {
    char d[11];
    int i = 10;
    d[i] = '\0';
    do { d[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    return put(out, n, d + i);
}

/* "[FSWORK] <what> <a> <b>" */
static void say(const char *what, uint32_t a, uint32_t b) {
    char line[96];
    int n = put(line, 0, "[FSWORK] ");
    n = put(line, n, what);
    n = put(line, n, " ");
    n = put_num(line, n, a);
    n = put(line, n, " ");
    n = put_num(line, n, b);
    put(line, n, "\n");
    sc3(SYS_DEBUG_PRINT, (int64_t)line, 0, 0);
}

static void finish(int ok) {
    sc3(SYS_DEBUG_PRINT, (int64_t)(ok ? "[FSWORK] RESULT: PASS\n" : "[FSWORK] RESULT: FAIL\n"), 0, 0);
    sc3(SYS_EXIT, ok ? 0 : 1, 0, 0);
    for (;;) __asm__ volatile("pause");
}

/* Ends the program when @rc is an error */
static int64_t need(int64_t rc, const char *what) {
    if (rc >= 0) return rc;
    say(what, (uint32_t)-rc, 0);
    finish(0);
    return rc;
}

static uint8_t pattern(uint32_t number, uint32_t pos) {
    return (uint8_t)(pos ^ (pos >> 8) * 31u ^ (pos >> 16) * 7u ^ number * 85u ^ (number >> 8) * 13u);
}

static void fill(uint32_t number, uint32_t size, uint32_t pos, uint32_t count) {
    uint32_t head[2] = { number, size };
    for (uint32_t i = 0; i < count; i++) {
        g_buf[i] = pos + i < 8 ? ((uint8_t *)head)[pos + i] : pattern(number, pos + i);
    }
}

static void write_file(const char *path, uint32_t number, uint32_t size, uint32_t chunk, int sync) {
    int64_t fd = need(sc3(SYS_OPEN, (int64_t)path, O_WRONLY | O_CREATE | O_TRUNC, 0644), "FAIL open");
    for (uint32_t pos = 0; pos < size; ) {
        uint32_t n = size - pos < chunk ? size - pos : chunk;
        fill(number, size, pos, n);
        if (sc3(SYS_WRITE, fd, (int64_t)g_buf, n) != (int64_t)n) need(-1, "FAIL write");
        pos += n;
    }
    if (sync) need(sc3(SYS_FSYNC, fd, 0, 0), "FAIL fsync");
    need(sc3(SYS_CLOSE, fd, 0, 0), "FAIL close");
}

/* What was done before is on the disk when this returns */
static void sync_all(void) {
    int64_t fd = need(sc3(SYS_OPEN, (int64_t)ROOT, O_RDONLY, 0), "FAIL open folder");
    need(sc3(SYS_FSYNC, fd, 0, 0), "FAIL fsync folder");
    need(sc3(SYS_CLOSE, fd, 0, 0), "FAIL close folder");
}

static const char *name(char *out, const char *folder, uint32_t number) {
    int n = put(out, 0, ROOT);
    n = put(out, n, folder);
    put_num(out, n, number);
    return out;
}

static void make_dir(const char *path) {
    int64_t r = sc3(SYS_MKDIR, (int64_t)path, 0755, 0);
    if (r != -EEXIST) need(r, "FAIL mkdir");
}

static uint32_t rng;
static uint32_t rnd(uint32_t below) {
    rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
    return rng % below;
}

/* ============ Work without end ============ */

static void work(uint32_t start) {
    char p[128], q[128];
    uint32_t have[KEEP], where[KEEP], count = 0, number = start * 100000 + 1;
    static const char *const folder[2] = { "/a/", "/b/" };
    rng = 77777 + start * 1000003;
    make_dir(ROOT);
    make_dir(ROOT "/a");
    make_dir(ROOT "/b");
    for (;; number++) {
        /* A new file: 100 bytes to 200 KB, in 4 KB or 64 KB calls */
        uint32_t side = rnd(2), size = rnd(3) ? 100 + rnd(20000) : 100 + rnd(200000);
        say("write", number, size);
        write_file(name(p, folder[side], number), number, size, rnd(2) ? 4096 : 65536, 1);
        say("written", number, side);
        have[count] = number;
        where[count++] = side;

        /* The settings file, replaced as the desktop does it: a whole new
         * file, then the old one aside, the new one in, the old one deleted */
        say("set", number, 0);
        write_file(ROOT "/set.new", number, 600, 4096, 1);
        (void)sc3(SYS_UNLINK, (int64_t)(ROOT "/set.old"), 0, 0);
        (void)sc3(SYS_RENAME, (int64_t)(ROOT "/set"), (int64_t)(ROOT "/set.old"), 0);
        need(sc3(SYS_RENAME, (int64_t)(ROOT "/set.new"), (int64_t)(ROOT "/set"), 0), "FAIL rename set");
        sync_all();
        say("set-done", number, 0);
        (void)sc3(SYS_UNLINK, (int64_t)(ROOT "/set.old"), 0, 0);

        /* A log that only grows */
        int64_t fd = need(sc3(SYS_OPEN, (int64_t)(ROOT "/log"), O_WRONLY | O_CREATE | O_APPEND, 0644), "FAIL open log");
        int n = put_num(p, 0, number);
        n = put(p, n, "\n");
        if (sc3(SYS_WRITE, fd, (int64_t)p, n) != n) need(-1, "FAIL append");
        need(sc3(SYS_CLOSE, fd, 0, 0), "FAIL close log");

        /* A move to the other folder */
        if (rnd(2)) {
            uint32_t i = rnd(count);
            say("move", have[i], where[i]);
            need(sc3(SYS_RENAME, (int64_t)name(p, folder[where[i]], have[i]),
                     (int64_t)name(q, folder[!where[i]], have[i]), 0), "FAIL move");
            sync_all();
            where[i] = !where[i];
            say("moved", have[i], where[i]);
        }

        /* A folder that comes and goes */
        if (rnd(4) == 0) {
            need(sc3(SYS_MKDIR, (int64_t)(ROOT "/a/A folder with a long name"), 0755, 0), "FAIL mkdir");
            need(sc3(SYS_RMDIR, (int64_t)(ROOT "/a/A folder with a long name"), 0, 0), "FAIL rmdir");
        }

        while (count > KEEP - 4 || (count && rnd(4) == 0)) {
            uint32_t i = rnd(count);
            say("delete", have[i], where[i]);
            need(sc3(SYS_UNLINK, (int64_t)name(p, folder[where[i]], have[i]), 0, 0), "FAIL delete");
            sync_all();
            say("deleted", have[i], 0);
            count--;
            have[i] = have[count];
            where[i] = where[count];
        }
    }
}

/* ============ Timed work ============ */

static void timed(void) {
    char p[128];
    make_dir(ROOT);
    make_dir(ROOT "/many");
    sc3(SYS_SLEEP, 5000, 0, 0);        /* the script places the pointer */
    for (int round = 0; round < 2; round++) {
        uint32_t chunk = round ? 65536 : 4096;
        say("begin write", chunk, BIG);
        write_file(ROOT "/big", 1, BIG, chunk, 1);
        say("end write", chunk, BIG);
        int64_t fd = need(sc3(SYS_OPEN, (int64_t)(ROOT "/big"), O_RDONLY, 0), "FAIL open big");
        uint32_t total = 0;
        say("begin read", chunk, BIG);
        for (int64_t r; (r = need(sc3(SYS_READ, fd, (int64_t)g_buf, chunk), "FAIL read")) > 0; ) total += (uint32_t)r;
        say("end read", chunk, total);
        need(sc3(SYS_CLOSE, fd, 0, 0), "FAIL close big");
        if (total != BIG) need(-1, "FAIL short read");
        if (round == 0) need(sc3(SYS_UNLINK, (int64_t)(ROOT "/big"), 0, 0), "FAIL delete big");
        sc3(SYS_SLEEP, 300, 0, 0);
    }
    /* As cp does (16 KB at a time), three times over: long enough to watch the pointer */
    say("begin copy", 16384, 3 * BIG);
    for (int k = 0; k < 3; k++) {
        int64_t in = need(sc3(SYS_OPEN, (int64_t)(ROOT "/big"), O_RDONLY, 0), "FAIL open big");
        int64_t out = need(sc3(SYS_OPEN, (int64_t)(ROOT "/copy"), O_WRONLY | O_CREATE | O_TRUNC, 0644), "FAIL open copy");
        for (int64_t r; (r = need(sc3(SYS_READ, in, (int64_t)g_buf, 16384), "FAIL read")) > 0; ) {
            if (sc3(SYS_WRITE, out, (int64_t)g_buf, r) != r) need(-1, "FAIL write copy");
        }
        need(sc3(SYS_FSYNC, out, 0, 0), "FAIL fsync copy");
        need(sc3(SYS_CLOSE, out, 0, 0), "FAIL close copy");
        need(sc3(SYS_CLOSE, in, 0, 0), "FAIL close big");
    }
    say("end copy", 16384, 3 * BIG);
    sc3(SYS_SLEEP, 300, 0, 0);

    say("begin small", 200, 2000);
    for (uint32_t i = 0; i < 200; i++) write_file(name(p, "/many/", i), i, 2000, 4096, 0);
    sync_all();
    say("end small", 200, 2000);
    say("begin delete", 200, 0);
    for (uint32_t i = 0; i < 200; i++) need(sc3(SYS_UNLINK, (int64_t)name(p, "/many/", i), 0, 0), "FAIL delete");
    sync_all();
    say("end delete", 200, 0);
    say("begin delete-big", BIG, 0);
    need(sc3(SYS_UNLINK, (int64_t)(ROOT "/big"), 0, 0), "FAIL delete big");
    need(sc3(SYS_UNLINK, (int64_t)(ROOT "/copy"), 0, 0), "FAIL delete copy");
    say("end delete-big", BIG, 0);
    finish(1);
}

void _start(void) {
    char mode[2] = { 0, 0 };
    int64_t fd = need(sc3(SYS_OPEN, (int64_t)"/Users/Shared/fswork.mode", O_RDONLY, 0), "FAIL no mode file");
    need(sc3(SYS_READ, fd, (int64_t)mode, 2), "FAIL mode");
    need(sc3(SYS_CLOSE, fd, 0, 0), "FAIL close mode");
    if (mode[0] == 'c') work(mode[1] >= '0' ? (uint32_t)(mode[1] - '0') : 0);
    timed();
}
