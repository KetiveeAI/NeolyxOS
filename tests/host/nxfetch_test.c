/*
 * Host test: the Store's download code (desktop/apps/Store.app/fetch/nxfetch.c)
 * against a server that misbehaves.
 *
 * The real code and the real HTTP client (lib/nxhttp) talk over TCP to a
 * server in this process, which follows a script, one line per connection:
 * it cuts connections at chosen places, lies about lengths and ranges,
 * ignores ranges, redirects, sends other bytes, too many bytes or nothing.
 * Whatever it does, only the exact file may end up under its name.
 *
 * Also here: a disk that is full or fails at every single call, parts that
 * were damaged on the disk, name conflicts, stopping, and the cleaning of
 * old downloads. Waiting times are recorded, not waited for.
 *
 * TLS is not part of this test (plain http, allowed here only); it is
 * covered by tlstest and by the Store's end-to-end run in QEMU.
 *
 * gcc arguments: see scripts/run_host_tests.sh (nxfetch_test).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "nxcrypto/sha2.h"
#include "fetch_client.h"
#include "nxfetch.h"

static int checks, failures;
static const char *scene = "";
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { failures++; printf("[NXFETCH] FAIL %s: ", scene); printf(__VA_ARGS__); printf(" (line %d)\n", __LINE__); } \
} while (0)

/* ============ The file and the server ============ */

#define SIZE 300000u
static uint8_t file[SIZE];

typedef enum {
    WHOLE = 0,       /* 200 or 206, as asked */
    CUT,             /* honest head, connection closed after a body bytes */
    RESET,           /* the same, with a TCP reset */
    HANG,            /* the same, then silence */
    REFUSE,          /* closed before any answer */
    IGNORE_RANGE,    /* 200 with the whole file */
    NO_LENGTH,       /* no Content-Length, a body bytes, closed properly */
    CHUNKED,         /* chunked coding */
    FLIPPED,         /* as asked, one byte wrong at a */
    TOO_LONG,        /* head promises a more bytes and they are sent */
    ENDLESS,         /* no length, never stops */
    SHORT_LENGTH,    /* head promises a fewer bytes */
    BAD_RANGE,       /* 206 for a range moved by a */
    RANGE_NO_HEAD,   /* 206 without Content-Range */
    RANGE_STAR,      /* 206, "bytes x-y" and '*' for the size */
    UNASKED_206,     /* 206 although no range was asked for */
    CODED,           /* Content-Encoding: gzip */
    STATUS,          /* status a with a small page */
    STATUS_BIG,      /* status a with a page larger than the limit */
    REDIRECT,        /* 302 to the same file */
    GARBAGE,         /* not HTTP */
    EMPTY            /* 200 with no body */
} act_t;

typedef struct { act_t act; uint32_t a; } step_t;

static step_t script[16];
static int script_len, served, last_range_seen;
static uint32_t range_start[16];         /* asked for, 0 = no Range */
static int listener;
static uint16_t port;
static volatile int hang_until_closed = 1;

static void out(int s, const void *d, size_t n) {
    const char *p = d;
    while (n) {
        ssize_t r = send(s, p, n, MSG_NOSIGNAL);
        if (r <= 0) return;
        p += r;
        n -= (size_t)r;
    }
}

static void serve(int s, step_t st, int index) {
    char rq[4096], head[512];
    size_t n = 0;
    while (n < sizeof(rq) - 1) {
        ssize_t r = recv(s, rq + n, sizeof(rq) - 1 - n, 0);
        if (r <= 0) return;
        n += (size_t)r;
        rq[n] = '\0';
        if (strstr(rq, "\r\n\r\n")) break;
    }
    const char *rg = strcasestr(rq, "\r\nRange: bytes=");
    uint32_t from = rg ? (uint32_t)strtoul(rg + 15, NULL, 10) : 0;
    range_start[index] = from;
    if (rg) last_range_seen = 1;
    if (st.act == IGNORE_RANGE) { rg = NULL; from = 0; }
    uint32_t left = from < SIZE ? SIZE - from : 0;
    const uint8_t *body = file + (from < SIZE ? from : 0);
    if (rg) snprintf(head, sizeof(head), "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %u-%u/%u\r\n", from, SIZE - 1, SIZE);
    else snprintf(head, sizeof(head), "HTTP/1.1 200 OK\r\n");
    char *end = head + strlen(head);
    size_t cap = sizeof(head) - strlen(head);
    static const char zeros[65536];
    switch (st.act) {
    case WHOLE: case IGNORE_RANGE:
        snprintf(end, cap, "Content-Length: %u\r\n\r\n", left);
        out(s, head, strlen(head));
        out(s, body, left);
        break;
    case CUT: case RESET: case HANG:
        snprintf(end, cap, "Content-Length: %u\r\n\r\n", left);
        out(s, head, strlen(head));
        out(s, body, st.a < left ? st.a : left);
        if (st.act == HANG) {
            struct pollfd p = { s, POLLIN, 0 };
            (void)poll(&p, 1, 5000);
        }
        if (st.act == RESET) {
            usleep(20000);
            struct linger l = { 1, 0 };
            setsockopt(s, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
        }
        break;
    case REFUSE: break;
    case NO_LENGTH:
        snprintf(end, cap, "\r\n");
        out(s, head, strlen(head));
        out(s, body, st.a < left ? st.a : left);
        break;
    case CHUNKED:
        snprintf(end, cap, "Transfer-Encoding: chunked\r\n\r\n");
        out(s, head, strlen(head));
        for (uint32_t at = 0; at < left;) {
            uint32_t k = left - at < 7777 ? left - at : 7777;
            char line[16];
            snprintf(line, sizeof(line), "%x\r\n", k);
            out(s, line, strlen(line));
            out(s, body + at, k);
            out(s, "\r\n", 2);
            at += k;
        }
        out(s, "0\r\n\r\n", 5);
        break;
    case FLIPPED: {
        uint8_t *copy = malloc(left ? left : 1);
        memcpy(copy, body, left);
        if (st.a >= from && st.a < SIZE) copy[st.a - from] ^= 1;
        snprintf(end, cap, "Content-Length: %u\r\n\r\n", left);
        out(s, head, strlen(head));
        out(s, copy, left);
        free(copy);
        break;
    }
    case TOO_LONG:
        snprintf(end, cap, "Content-Length: %u\r\n\r\n", left + st.a);
        out(s, head, strlen(head));
        out(s, body, left);
        out(s, zeros, st.a);
        break;
    case ENDLESS:
        snprintf(end, cap, "\r\n");
        out(s, head, strlen(head));
        out(s, body, left);
        for (int i = 0; i < 2000; i++) {
            if (send(s, zeros, sizeof(zeros), MSG_NOSIGNAL) <= 0) break;
        }
        break;
    case SHORT_LENGTH:
        snprintf(end, cap, "Content-Length: %u\r\n\r\n", left - st.a);
        out(s, head, strlen(head));
        out(s, body, left - st.a);
        break;
    case BAD_RANGE: case RANGE_NO_HEAD: case RANGE_STAR: case UNASKED_206:
        if (st.act == RANGE_NO_HEAD) snprintf(head, sizeof(head), "HTTP/1.1 206 Partial Content\r\n");
        else if (st.act == RANGE_STAR) snprintf(head, sizeof(head), "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %u-%u/*\r\n", from, SIZE - 1);
        else snprintf(head, sizeof(head), "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %u-%u/%u\r\n", from + st.a, SIZE - 1, SIZE);
        snprintf(head + strlen(head), sizeof(head) - strlen(head), "Content-Length: %u\r\n\r\n", left);
        out(s, head, strlen(head));
        out(s, body, left);
        break;
    case CODED:
        snprintf(end, cap, "Content-Encoding: gzip\r\nContent-Length: %u\r\n\r\n", left);
        out(s, head, strlen(head));
        out(s, body, left);
        break;
    case STATUS: case STATUS_BIG:
        snprintf(head, sizeof(head), "HTTP/1.1 %u Whatever\r\nContent-Length: %u\r\n\r\n", st.a, st.act == STATUS ? 4 : SIZE * 2);
        out(s, head, strlen(head));
        out(s, "page", 4);
        break;
    case REDIRECT:
        snprintf(head, sizeof(head), "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:%u/f\r\nContent-Length: 0\r\n\r\n", port);
        out(s, head, strlen(head));
        break;
    case GARBAGE: out(s, "SSH-2.0-nothing\r\n\r\n", 19); break;
    case EMPTY:
        snprintf(head, sizeof(head), "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
        out(s, head, strlen(head));
        break;
    }
}

static void *server(void *arg) {
    (void)arg;
    for (;;) {
        int s = accept(listener, NULL, NULL);
        if (s < 0) return NULL;
        int i = served++;
        /* Past the script the last line repeats, so nothing gets better by itself */
        step_t st = script[i < script_len ? i : script_len - 1];
        serve(s, st, i < 16 ? i : 15);
        shutdown(s, SHUT_WR);
        if (st.act != RESET) {
            char junk[4096];
            struct pollfd p = { s, POLLIN, 0 };
            while (poll(&p, 1, 200) > 0 && recv(s, junk, sizeof(junk), 0) > 0) { }
        }
        close(s);
    }
}

/* ============ nxhttp on POSIX sockets ============ */

static uint64_t p_clock(void *c) {
    (void)c;
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static long p_resolve(void *c, const char *h, uint8_t (*o)[4], uint32_t cap, uint32_t t) {
    (void)c; (void)h; (void)o; (void)cap; (void)t;
    return NXH_ERR_RESOLVE;
}
static long p_connect(void *c, const uint8_t a[4], uint16_t p, uint32_t t) {
    (void)c; (void)t;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(p) };
    memcpy(&sa.sin_addr, a, 4);
    if (connect(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(s); return NXH_ERR_CONNECT; }
    return s;
}
static long p_send(void *c, long s, const uint8_t *d, size_t n, uint32_t t) {
    (void)c; (void)t;
    ssize_t r = send((int)s, d, n, MSG_NOSIGNAL);
    return r > 0 ? r : NXH_ERR_IO;
}
static long p_recv(void *c, long s, uint8_t *b, size_t n, uint32_t t) {
    (void)c;
    struct pollfd p = { (int)s, POLLIN, 0 };
    int r = poll(&p, 1, (int)t);
    if (r == 0) return NXH_ERR_TIMEOUT;
    ssize_t g = recv((int)s, b, n, 0);
    return g >= 0 ? g : NXH_ERR_IO;
}
static void p_close(void *c, long s) { (void)c; close((int)s); }
static int64_t p_unix(void *c) { (void)c; return time(NULL); }
static int p_random(void *c, uint8_t *o, size_t n) { (void)c; memset(o, 7, n); return 0; }

/* ============ Files, with faults ============ */

static char folder[400];
static uint64_t clock_now = 1800000000;
static uint64_t room;               /* 0: not known */
static int64_t disk_left;           /* bytes that still fit, -1: no limit */
static int ops, fail_at, fail_for;  /* fail call number fail_at and the next fail_for - 1 */
static int stop_after;              /* progress calls until "stop", 0: never */
static uint32_t waits[8];
static int nwaits;
static uint64_t biggest_write_total, last_done, last_total;
static int went_back;
static int dirty, unsaved;          /* written since the last flush; a flush failed or was left out */

static int faulty(void) { ops++; return fail_at && ops >= fail_at && ops < fail_at + fail_for; }

static int64_t f_size(void *c, const char *p) {
    (void)c;
    struct stat st;
    if (faulty()) return -2;
    if (lstat(p, &st) != 0) return errno == ENOENT ? -1 : -2;
    return S_ISREG(st.st_mode) ? st.st_size : -2;
}
static int f_open(void *c, const char *p, int mode) {
    (void)c;
    if (faulty()) return -1;
    return open(p, mode == NXF_READ ? O_RDONLY : mode == NXF_APPEND ? O_WRONLY | O_APPEND : O_WRONLY | O_CREAT | O_TRUNC, 0644);
}
static int f_write(void *c, int h, const uint8_t *d, size_t n) {
    (void)c;
    if (faulty()) return NXF_WRITE_FAILED;
    dirty = 1;
    if (disk_left >= 0 && (int64_t)n > disk_left) {
        if (write(h, d, (size_t)disk_left) < 0) return NXF_WRITE_FAILED;
        disk_left = 0;
        return NXF_WRITE_FULL;
    }
    if (disk_left >= 0) disk_left -= (int64_t)n;
    if (write(h, d, n) != (ssize_t)n) return NXF_WRITE_FAILED;
    struct stat st;
    if (fstat(h, &st) == 0 && (uint64_t)st.st_size > biggest_write_total) biggest_write_total = (uint64_t)st.st_size;
    return 0;
}
static long f_read(void *c, int h, uint8_t *b, size_t n) { (void)c; return faulty() ? -1 : read(h, b, n); }
static int f_flush(void *c, int h) {
    (void)c; (void)h;
    if (!faulty()) { dirty = 0; return 0; }
    unsaved = 1;
    return -1;
}
static int f_close(void *c, int h) { (void)c; close(h); return 0; }
static int f_remove(void *c, const char *p) { (void)c; if (faulty()) return -1; return unlink(p) == 0 || errno == ENOENT ? 0 : -1; }
static int f_rename(void *c, const char *a, const char *b) {
    (void)c;
    if (faulty()) return -1;
    if (dirty) unsaved = 1;
    return access(b, F_OK) == 0 ? -1 : rename(a, b);
}
static int f_free(void *c, const char *p, uint64_t *o) { (void)c; (void)p; *o = room; return room ? 0 : -1; }
static int f_find(void *c, const char *dir, uint32_t i, char *name, size_t cap) {
    (void)c;
    struct dirent **l;
    int n = scandir(dir, &l, NULL, alphasort), r = 0;
    if (n < 0) return -1;
    if (i < (uint32_t)n) { snprintf(name, cap, "%s", l[i]->d_name); r = 1; }
    while (n--) free(l[n]);
    free(l);
    return r;
}
static void f_sleep(void *c, uint32_t ms) { (void)c; if (nwaits < 8) waits[nwaits++] = ms; }
static uint64_t f_now(void *c) { (void)c; return clock_now; }
static int f_progress(void *c, uint64_t d, uint64_t t) {
    (void)c;
    if (t && d > t) went_back = 1;
    last_done = d;
    last_total = t;
    return stop_after && --stop_after == 0;
}
static int f_retrying(void *c, uint32_t s) { (void)c; (void)s; return 0; }

static const nxf_env_t E = { NULL, f_size, f_open, f_write, f_read, f_flush, f_close, f_remove, f_rename, f_free,
                             f_find, f_sleep, f_now, f_progress, f_retrying };
static nxh_client client;
static nxf_work_t work;
static nxf_job_t job;
static char url[64], part[600], note[600], final_path[600];

static void write_file(const char *path, const void *d, size_t n) {
    int h = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (h < 0 || write(h, d, n) != (ssize_t)n) { perror(path); exit(1); }
    close(h);
}
static int64_t size_of(const char *path) { struct stat st; return stat(path, &st) == 0 ? st.st_size : -1; }
static int is_the_file(const char *path) {
    static uint8_t b[SIZE + 1];
    int h = open(path, O_RDONLY);
    if (h < 0) return 0;
    ssize_t n = read(h, b, sizeof(b));
    close(h);
    return n == SIZE && memcmp(b, file, SIZE) == 0;
}
static int entries(void) {
    struct dirent **l;
    int n = scandir(folder, &l, NULL, alphasort), r = n - 2;
    while (n > 0) free(l[--n]);
    free(l);
    return r;
}
static void wipe(void) {
    struct dirent **l;
    int n = scandir(folder, &l, NULL, alphasort);
    while (n > 0) {
        char p[700];
        snprintf(p, sizeof(p), "%s/%s", folder, l[--n]->d_name);
        if (l[n]->d_name[0] != '.' || strlen(l[n]->d_name) > 2) unlink(p);
        free(l[n]);
    }
    free(l);
}

static void begin(const char *name, int n, const step_t *steps) {
    scene = name;
    script_len = n;
    memcpy(script, steps, (size_t)n * sizeof(*steps));
    served = 0;
    last_range_seen = 0;
    memset(range_start, 0, sizeof(range_start));
    nwaits = 0;
    ops = fail_at = fail_for = stop_after = 0;
    disk_left = -1;
    room = 0;
    biggest_write_total = 0;
    went_back = dirty = unsaved = 0;
}
static nxf_result_t go(void) { return nxf_run(&job, &E, &client, &work); }
#define BEGIN(name, ...) do { const step_t s_[] = { __VA_ARGS__ }; begin(name, (int)(sizeof(s_) / sizeof(s_[0])), s_); } while (0)

/* The file arrived, exactly, and the server was asked n times */
static void expect_file(nxf_result_t r, int requests) {
    CHECK(r == NXF_OK, "%s (http %s, status %d)", nxf_strerror(r), nxh_err_str(work.http_rc), work.status);
    CHECK(is_the_file(final_path) && !strcmp(work.path, final_path), "the file is not there or not the file: %s", work.path);
    CHECK(size_of(part) == -1 && !unsaved, "a part is left, or the file was not saved before it got its name");
    CHECK(served == requests, "%d requests, not %d", served, requests);
    CHECK(biggest_write_total <= SIZE && !went_back, "more was written than the file has");
    CHECK(last_done == SIZE && last_total == SIZE, "progress ends at the end");
}
/* No file. kept: whether a part must still be there */
static void expect_error(nxf_result_t r, nxf_result_t want, int requests, int kept) {
    CHECK(r == want, "%s, not %s", nxf_word(r), nxf_word(want));
    CHECK(size_of(final_path) == -1 && work.path[0] == '\0', "a file has the name");
    CHECK(kept ? size_of(part) > 0 : size_of(part) == -1, "part of %lld bytes", (long long)size_of(part));
    CHECK(requests < 0 || served == requests, "%d requests, not %d", served, requests);
    CHECK(biggest_write_total <= SIZE, "more was written than the file has");
}

static void test_transfers(void) {
    BEGIN("plain", { WHOLE, 0 });
    expect_file(go(), 1);
    CHECK(!last_range_seen && nwaits == 0, "no range, no waiting");
    CHECK(go() == NXF_OK && served == 1, "the finished file is not fetched again");
    wipe();
    BEGIN("chunked", { CHUNKED, 0 });
    expect_file(go(), 1);
    wipe();
    BEGIN("no length", { NO_LENGTH, SIZE });
    expect_file(go(), 1);
    wipe();

    /* Cut at many places: every byte that arrived is used again */
    static const uint32_t cuts[] = { 1, 1000, 65535, 65536, 65537, 131072, 200001, SIZE - 1 };
    for (size_t i = 0; i < sizeof(cuts) / sizeof(cuts[0]); i++) {
        BEGIN("cut once", { CUT, cuts[i] }, { WHOLE, 0 });
        expect_file(go(), 2);
        CHECK(range_start[1] == cuts[i] && nwaits == 1 && waits[0] == 2000, "goes on at %u after %u ms", range_start[1], waits[0]);
        wipe();
    }
    BEGIN("cut three times", { CUT, 100000 }, { CUT, 50000 }, { REFUSE, 0 }, { WHOLE, 0 });
    expect_file(go(), 4);
    CHECK(range_start[2] == 150000 && range_start[3] == 150000, "goes on");
    CHECK(nwaits == 3 && waits[0] == 2000 && waits[1] == 8000 && waits[2] == 30000, "waits 2, 8 and 30 seconds");
    wipe();
    BEGIN("reset", { RESET, 90000 }, { WHOLE, 0 });
    expect_file(go(), 2);
    wipe();
    BEGIN("silence", { HANG, 70000 }, { WHOLE, 0 });
    expect_file(go(), 2);
    CHECK(range_start[1] == 70000, "goes on at %u", range_start[1]);
    wipe();
    BEGIN("cut that looks like the end", { NO_LENGTH, 123456 }, { WHOLE, 0 });
    expect_file(go(), 2);
    CHECK(range_start[1] == 123456, "goes on at %u", range_start[1]);
    wipe();

    BEGIN("always cut", { CUT, 10000 });
    expect_error(go(), NXF_ERR_OFFLINE, 4, 1);
    CHECK(size_of(part) == 40000, "keeps what arrived: %lld", (long long)size_of(part));
    BEGIN("the next day", { WHOLE, 0 });
    expect_file(go(), 1);
    CHECK(range_start[0] == 40000, "goes on at %u", range_start[0]);
    wipe();
    BEGIN("never answers", { REFUSE, 0 });
    expect_error(go(), NXF_ERR_OFFLINE, 4, 0);
    wipe();
    BEGIN("nobody there", { WHOLE, 0 });
    job.url = "http://127.0.0.1:1/f";
    expect_error(go(), NXF_ERR_OFFLINE, 0, 0);
    job.url = "http://store.invalid/f";
    expect_error(go(), NXF_ERR_OFFLINE, 0, 0);
    job.url = url;
    wipe();
}

static void test_ranges(void) {
    BEGIN("range ignored", { CUT, 100000 }, { IGNORE_RANGE, 0 });
    expect_file(go(), 2);
    wipe();
    BEGIN("range ignored and cut", { CUT, 200000 }, { NO_LENGTH, 5000 }, { WHOLE, 0 });
    script[1].act = IGNORE_RANGE;
    expect_file(go(), 2);
    wipe();
    static const step_t bad[] = { { BAD_RANGE, 1 }, { BAD_RANGE, 100000 }, { RANGE_NO_HEAD, 0 }, { RANGE_STAR, 0 },
                                  { STATUS, 416 }, { CODED, 0 }, { TOO_LONG, 5 }, { SHORT_LENGTH, 5 }, { ENDLESS, 0 } };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        BEGIN("wrong range answer", { CUT, 100000 }, bad[i], { WHOLE, 0 });
        expect_file(go(), 3);
        CHECK(range_start[2] == 0, "starts again from zero, not %u (case %zu)", range_start[2], i);
        wipe();
        BEGIN("wrong range answer, then never right", { CUT, 100000 }, bad[i], { CODED, 0 });
        expect_error(go(), NXF_ERR_DAMAGED, 3, 0);
        CHECK(entries() == 0, "nothing is left");
        wipe();
    }
    BEGIN("206 without a range", { UNASKED_206, 0 }, { WHOLE, 0 });
    expect_file(go(), 2);
    wipe();
}

static void test_lies(void) {
    static const step_t lies[] = { { TOO_LONG, 1 }, { TOO_LONG, 60000 }, { ENDLESS, 0 }, { SHORT_LENGTH, 1 },
                                   { SHORT_LENGTH, 299999 }, { CODED, 0 }, { FLIPPED, 0 }, { FLIPPED, SIZE - 1 }, { EMPTY, 0 } };
    for (size_t i = 0; i < sizeof(lies) / sizeof(lies[0]); i++) {
        BEGIN("lie, then the file", lies[i], { WHOLE, 0 });
        expect_file(go(), 2);
        wipe();
        BEGIN("always the lie", lies[i]);
        expect_error(go(), NXF_ERR_DAMAGED, 2, 0);
        CHECK(entries() == 0, "nothing is left (case %zu)", i);
        wipe();
    }
    /* A wrong byte in the first piece is found at the end */
    BEGIN("wrong byte, cut, rest right", { FLIPPED, 10 }, { WHOLE, 0 });
    expect_file(go(), 2);
    wipe();

    static const uint32_t final_codes[] = { 301, 400, 401, 403, 404, 410, 418, 204, 304 };
    for (size_t i = 0; i < sizeof(final_codes) / sizeof(final_codes[0]); i++) {
        BEGIN("error page", { STATUS, final_codes[i] });
        expect_error(go(), NXF_ERR_SERVER, 1, 0);
        CHECK(work.status == (int)final_codes[i], "status %d", work.status);
        BEGIN("large error page", { STATUS_BIG, final_codes[i] });
        expect_error(go(), NXF_ERR_SERVER, 1, 0);
        wipe();
    }
    BEGIN("redirect", { REDIRECT, 0 }, { WHOLE, 0 });
    expect_error(go(), NXF_ERR_SERVER, 1, 0);
    wipe();
    BEGIN("not HTTP", { GARBAGE, 0 });
    expect_error(go(), NXF_ERR_SERVER, 1, 0);
    wipe();
    static const uint32_t later[] = { 408, 429, 500, 502, 503 };
    for (size_t i = 0; i < sizeof(later) / sizeof(later[0]); i++) {
        BEGIN("busy", { CUT, 80000 }, { STATUS, later[i] }, { WHOLE, 0 });
        expect_file(go(), 3);
        CHECK(range_start[2] == 80000, "keeps the part");
        wipe();
        BEGIN("busy for good", { STATUS_BIG, later[i] });
        expect_error(go(), NXF_ERR_SERVER, 4, 0);
        wipe();
    }
    BEGIN("gone in between", { CUT, 80000 }, { STATUS, 404 });
    expect_error(go(), NXF_ERR_SERVER, 2, 1);
    wipe();
}

static void test_disk(void) {
    static uint8_t junk[SIZE + 10];
    BEGIN("part damaged on the disk", { CUT, 10000 });
    (void)go();
    memcpy(junk, file, SIZE);
    junk[77777] ^= 0x40;
    write_file(part, junk, 160000);
    BEGIN("part damaged on the disk", { WHOLE, 0 });
    expect_file(go(), 2);
    CHECK(range_start[0] == 160000 && range_start[1] == 0, "from zero after the hash was wrong");
    wipe();
    write_file(part, junk, SIZE);
    BEGIN("whole part, damaged", { WHOLE, 0 });
    expect_file(go(), 1);
    wipe();
    write_file(part, junk, SIZE + 10);
    BEGIN("part too long", { WHOLE, 0 });
    expect_file(go(), 1);
    wipe();
    write_file(part, file, SIZE);
    BEGIN("part complete", { REFUSE, 0 });
    expect_file(go(), 0);
    wipe();

    BEGIN("no room", { WHOLE, 0 });
    job.extra_space = SIZE;
    room = 2 * SIZE + NXF_RESERVE - 1;
    expect_error(go(), NXF_ERR_FULL, 0, 0);
    room++;
    expect_file(go(), 1);
    job.extra_space = 0;
    wipe();
    static const int64_t fits[] = { 0, 10, 100, 65536, 200000, SIZE - 1 };
    for (size_t i = 0; i < sizeof(fits) / sizeof(fits[0]); i++) {
        BEGIN("disk fills up", { WHOLE, 0 });
        disk_left = fits[i];
        expect_error(go(), NXF_ERR_FULL, -1, 0);
        CHECK(entries() == 0, "nothing is left");
        wipe();
    }

    /* Every call to the disk fails once, or from there on */
    BEGIN("count", { CUT, 100000 }, { WHOLE, 0 });
    CHECK(go() == NXF_OK, "works");
    int all = ops;
    CHECK(all > 20, "%d disk calls", all);
    wipe();
    for (int n = 1; n <= all + 1; n++) {
        for (int forever = 0; forever < 2; forever++) {
            BEGIN("failing disk", { CUT, 100000 }, { WHOLE, 0 });
            fail_at = n;
            fail_for = forever ? 100000 : 1;
            nxf_result_t r = go();
            fail_at = 0;
            if (r == NXF_OK) CHECK(is_the_file(work.path) && !unsaved, "call %d: reported done, but it is not", n);
            else CHECK(r == NXF_ERR_DISK, "call %d: %s", n, nxf_word(r));
            CHECK(size_of(final_path) == -1 || is_the_file(final_path), "call %d: a wrong file has the name", n);
            BEGIN("after a failing disk", { WHOLE, 0 });
            CHECK(go() == NXF_OK && is_the_file(work.path), "call %d: works again", n);
            wipe();
        }
    }
}

static void test_names(void) {
    char p2[700], p3[700];
    snprintf(p2, sizeof(p2), "%s/App-1.0.0-2.nxpkg", folder);
    snprintf(p3, sizeof(p3), "%s/App-1.0.0-3.nxpkg", folder);
    write_file(final_path, "the user's own file", 19);
    write_file(p2, "another", 7);
    BEGIN("name taken", { WHOLE, 0 });
    CHECK(go() == NXF_OK && !strcmp(work.path, p3) && is_the_file(p3), "%s", work.path);
    CHECK(size_of(final_path) == 19 && size_of(p2) == 7, "the others are untouched");
    BEGIN("name taken, again", { WHOLE, 0 });
    CHECK(go() == NXF_OK && !strcmp(work.path, p3) && size_of(part) == -1, "the same file is found again: %s", work.path);
    wipe();
    for (int i = 0; i < 9; i++) {
        char p[700];
        if (i == 0) snprintf(p, sizeof(p), "%s", final_path);
        else snprintf(p, sizeof(p), "%s/App-1.0.0-%d.nxpkg", folder, i + 1);
        write_file(p, "x", 1);
    }
    BEGIN("all names taken", { WHOLE, 0 });
    CHECK(go() == NXF_ERR_DISK && entries() == 9, "gives up, %d files", entries());
    wipe();

    static const char *const bad[] = { "", ".", "..", ".hidden", "a/b", "../x", " a", "a ", "a.", "a\nb", "a\\b", "\xc3\xa9", "a:b" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) CHECK(!nxf_name_ok(bad[i]), "name %zu", i);
    char longest[102];
    memset(longest, 'a', 101);
    longest[101] = 0;
    CHECK(!nxf_name_ok(longest) && nxf_name_ok(longest + 1) && !nxf_name_ok(NULL) && nxf_name_ok(".store-keys.nxk") &&
          nxf_name_ok("Archive Pie-1.0.0.nxpkg"), "names");
    BEGIN("bad arguments", { WHOLE, 0 });
    nxf_job_t j = job;
    j.name = "../x";
    CHECK(nxf_run(&j, &E, &client, &work) == NXF_ERR_ARG, "name");
    j = job; j.url = "ftp://127.0.0.1/f";
    CHECK(nxf_run(&j, &E, &client, &work) == NXF_ERR_ARG, "address");
    j = job; j.allow_http = 0;
    CHECK(nxf_run(&j, &E, &client, &work) == NXF_ERR_ARG, "http is refused outside this test");
    j = job; j.size = 0;
    CHECK(nxf_run(&j, &E, &client, &work) == NXF_ERR_ARG, "no size");
    j = job; j.size = NXF_SIZE_MAX + 1ull;
    CHECK(nxf_run(&j, &E, &client, &work) == NXF_ERR_ARG, "too large");
    j = job; j.folder = "relative";
    CHECK(nxf_run(&j, &E, &client, &work) == NXF_ERR_ARG && nxf_run(NULL, &E, &client, &work) == NXF_ERR_ARG &&
          nxf_run(&job, NULL, &client, &work) == NXF_ERR_ARG && nxf_run(&job, &E, NULL, &work) == NXF_ERR_ARG &&
          nxf_run(&job, &E, &client, NULL) == NXF_ERR_ARG, "the rest");
    CHECK(served == 0 && entries() == 0, "nothing happened");
}

static void test_stop(void) {
    for (int n = 1; n < 8; n++) {
        BEGIN("stopped", { WHOLE, 0 });
        stop_after = n;
        nxf_result_t r = go();
        CHECK(r == NXF_ERR_STOPPED || (r == NXF_OK && is_the_file(final_path)), "stop %d: %s", n, nxf_word(r));
        int64_t had = size_of(part);
        BEGIN("after a stop", { WHOLE, 0 });
        CHECK(go() == NXF_OK && is_the_file(final_path), "goes on");
        CHECK(had <= 0 || range_start[0] == (uint32_t)had, "from where it was");
        wipe();
    }
}

static void test_unhashed(void) {
    nxf_job_t keep = job;
    char p[600], pp[600];
    snprintf(p, sizeof(p), "%s/.store-keys.nxk", folder);
    snprintf(pp, sizeof(pp), "%s/.store-keys.nxk.part", folder);
    job.hashed = 0;
    job.name = ".store-keys.nxk";
    job.max_size = SIZE;
    BEGIN("list", { WHOLE, 0 });
    CHECK(go() == NXF_OK && is_the_file(p) && entries() == 1, "%s", nxf_word(NXF_OK));
    write_file(p, "old", 3);
    write_file(pp, "rest of an old one", 18);
    BEGIN("list replaced", { CUT, 1000 }, { WHOLE, 0 });
    CHECK(go() == NXF_OK && is_the_file(p) && !last_range_seen && size_of(pp) == -1, "from zero, no range");
    write_file(p, "old", 3);
    job.max_size = SIZE - 1;
    BEGIN("list too large", { WHOLE, 0 });
    CHECK(go() == NXF_ERR_DAMAGED && size_of(p) == 3 && entries() == 1, "refused, the old one stays");
    BEGIN("list endless", { ENDLESS, 0 });
    CHECK(go() == NXF_ERR_DAMAGED && biggest_write_total <= SIZE - 1 && size_of(p) == 3, "refused at the limit");
    BEGIN("list missing", { STATUS, 404 });
    CHECK(go() == NXF_ERR_SERVER && size_of(p) == 3 && entries() == 1, "the old one stays");
    BEGIN("list empty", { EMPTY, 0 });
    CHECK(go() == NXF_ERR_DAMAGED && size_of(p) == 3, "the old one stays");
    wipe();
    job = keep;
}

static void test_clean(void) {
    char p[700];
    BEGIN("clean", { CUT, 1000 });
    (void)go();
    CHECK(size_of(part) == 4000 && size_of(note) > 0, "a part and its note");
    snprintf(p, sizeof(p), "%s/holiday.jpg", folder);
    write_file(p, "mine", 4);
    snprintf(p, sizeof(p), "%s/.store-notes", folder);
    write_file(p, "not ours", 8);
    snprintf(p, sizeof(p), "%s/.store-0123456789abcdeF.part", folder);
    write_file(p, "not ours", 8);
    uint64_t t = clock_now;
    clock_now = t + NXF_KEEP_SECONDS;
    CHECK(nxf_clean(folder, &E, &work) == 0 && size_of(part) == 4000, "7 days: kept");
    clock_now = 0;
    CHECK(nxf_clean(folder, &E, &work) == 0 && size_of(part) == 4000, "no clock: kept");
    clock_now = t + NXF_KEEP_SECONDS + 1;
    CHECK(nxf_clean(folder, &E, &work) == 1 && size_of(part) == -1 && size_of(note) == -1 && entries() == 3, "older: gone, others stay");

    clock_now = t;
    BEGIN("clean finished", { WHOLE, 0 });
    CHECK(go() == NXF_OK && size_of(note) > 0, "downloaded");
    clock_now = t + NXF_KEEP_SECONDS + 1;
    CHECK(nxf_clean(folder, &E, &work) == 1 && size_of(final_path) == -1 && entries() == 3, "an unused download goes too");
    clock_now = t;
    CHECK(go() == NXF_OK, "downloaded");
    write_file(final_path, "changed by the user", 19);
    clock_now = t + NXF_KEEP_SECONDS + 1;
    CHECK(nxf_clean(folder, &E, &work) == 0 && size_of(final_path) == 19 && size_of(note) == -1, "a changed file stays");
    clock_now = t;
    wipe();

    /* A clock that was far ahead must not keep a part for ever */
    write_file(part, "abc", 3);
    write_file(note, "store-download 1\nstarted 99999999999\nfile App-1.0.0.nxpkg\n", 58);
    CHECK(nxf_clean(folder, &E, &work) == 1 && entries() == 0, "a date far in the future");
    /* Notes someone else wrote */
    static const char *const notes[] = { "", "x", "store-download 1\nstarted \nfile a\n", "store-download 1\nstarted 5\nfile ../../x\n",
        "store-download 1\nstarted 5\nfile a", "store-download 1\nstarted 99999999999999999999\nfile a\n", "store-download 1\nstarted 5\nfile a\nmore\n" };
    snprintf(p, sizeof(p), "%s/a", folder);
    for (size_t i = 0; i < sizeof(notes) / sizeof(notes[0]); i++) {
        write_file(p, "mine", 4);
        write_file(note, notes[i], strlen(notes[i]));
        CHECK(nxf_clean(folder, &E, &work) == 0 && size_of(note) == -1 && size_of(p) == 4, "note %zu", i);
    }
    wipe();
    write_file(part, "abc", 3);
    CHECK(nxf_clean(folder, &E, &work) == 1 && entries() == 0, "a part without a note");
    CHECK(nxf_clean("relative", &E, &work) == -1 && nxf_clean(folder, NULL, &work) == -1, "arguments");
}

/* The lines the Store reads from the program */
static void test_lines(void) {
    static const char *const ignored[] = { "", "progress", "progress ", "progress 5", "progress 5 ", "progress x 5", "progress 5 4", "progress 5 6 7",
        "progress 9999999999999999999 1", "retry", "retry x", "retry 99999", "done", "done ", "done relative", "hello", "Progress 1 2", " progress 1 2" };
    fetch_client_t f;
    scene = "lines";
    memset(&f, 0, sizeof(f));
    fetch_line(&f, "progress 1 2");
    CHECK(f.state == FETCH_IDLE && !fetch_active(&f), "nothing runs");
    f.state = FETCH_RUNNING;
    for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++) {
        fetch_line(&f, ignored[i]);
        CHECK(f.state == FETCH_RUNNING && !f.done && !f.total && !f.path[0], "'%s'", ignored[i]);
    }
    fetch_line(&f, "progress 5 10");
    CHECK(f.done == 5 && f.total == 10, "progress");
    fetch_line(&f, "progress 7 0");
    CHECK(f.done == 7 && f.total == 0, "size not known");
    fetch_line(&f, "retry 8");
    CHECK(f.state == FETCH_RETRYING && f.retry_s == 8 && fetch_active(&f), "retry");
    fetch_line(&f, "progress 9 10");
    CHECK(f.state == FETCH_RUNNING, "goes on");
    fetch_line(&f, "done /Users/Shared/Downloads/Archive Pie-1.0.0.nxpkg");
    CHECK(f.state == FETCH_DONE && !strcmp(f.path, "/Users/Shared/Downloads/Archive Pie-1.0.0.nxpkg"), "%s", f.path);
    fetch_line(&f, "failed offline");
    CHECK(f.state == FETCH_DONE, "nothing after the end");
    f.state = FETCH_RUNNING;
    fetch_line(&f, "failed offline");
    CHECK(f.state == FETCH_FAILED && !strcmp(f.word, "offline") && !f.path[0], "%s", f.word);
    f.state = FETCH_RUNNING;
    fetch_line(&f, "failed a-word-that-is-much-too-long");
    CHECK(f.state == FETCH_FAILED && !strcmp(f.word, "unknown"), "%s", f.word);
    char big[400] = "done /";
    memset(big + 6, 'a', 300);
    f.state = FETCH_RUNNING;
    fetch_line(&f, big);
    CHECK(f.state == FETCH_FAILED && !f.path[0], "a path that does not fit");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *tmp = getenv("TMPDIR");
    snprintf(folder, sizeof(folder), "%s/nxf.XXXXXX", tmp && tmp[0] ? tmp : "/tmp");
    if (!mkdtemp(folder) || strlen(folder) > 150) {
        printf("cannot make a folder with a short path\nRESULT: FAIL\n");
        return 1;
    }
    uint32_t x = 12345;
    for (uint32_t i = 0; i < SIZE; i++) { x = x * 1103515245u + 12345u; file[i] = (uint8_t)(x >> 16); }
    listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t sl = sizeof(sa);
    pthread_t th;
    if (listener < 0 || bind(listener, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(listener, 8) != 0 ||
        getsockname(listener, (struct sockaddr *)&sa, &sl) != 0 || pthread_create(&th, NULL, server, NULL) != 0) {
        printf("cannot start the server\nRESULT: FAIL\n");
        return 1;
    }
    port = ntohs(sa.sin_port);
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/f", port);
    nxh_platform plat = { NULL, p_resolve, p_connect, p_send, p_recv, p_close, p_clock, p_unix, p_random };
    if (nxh_client_init(&client, &plat) != NXH_OK) return 1;

    job.url = url;
    job.folder = folder;
    job.name = "App-1.0.0.nxpkg";
    job.hashed = 1;
    job.size = SIZE;
    job.total_ms = 20000;
    job.allow_http = 1;
    job.io_timeout_ms = 400;
    nxc_sha256(file, SIZE, job.sha256);
    char hex[17];
    for (int i = 0; i < 8; i++) snprintf(hex + 2 * i, 3, "%02x", job.sha256[i]);
    snprintf(part, sizeof(part), "%s/.store-%s.part", folder, hex);
    snprintf(note, sizeof(note), "%s/.store-%s.note", folder, hex);
    snprintf(final_path, sizeof(final_path), "%s/App-1.0.0.nxpkg", folder);

    test_transfers();
    test_ranges();
    test_lies();
    test_disk();
    test_names();
    test_stop();
    test_unhashed();
    test_clean();
    test_lines();

    wipe();
    rmdir(folder);
    printf("[NXFETCH] %d checks, %d failures\nRESULT: %s\n", checks, failures, failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
