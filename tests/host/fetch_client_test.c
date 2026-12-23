/*
 * Host test for how the Store runs its download program
 * (desktop/apps/Store.app/fetch/fetch_client.c), on faked system calls that
 * count programs, pipes and descriptors: whatever order the program's last
 * line and its end arrive in, and whoever stops first, no descriptor is left
 * open and no ended program is left unwaited.
 * What its lines mean: nxfetch_test.c.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <stdio.h>
#include <string.h>
#include "fetch_client.h"
#include "nxsyscall.h"
#include "nxpty.h"

static int checks, failures;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { failures++; printf("[FETCHCLIENT] FAIL (line %d) ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* ============ The kernel ============ */

#define FDS 32
#define KIDS 16
static int fd_open[FDS];               /* 1 = open; 0 to 2 are ours from the start */
static struct { int used, fd, ended, waited, killed; const char *text; } kid[KIDS];
static int kids, bad_calls, no_pipe, no_spawn;

static int new_fd(void) {
    for (int i = 3; i < FDS; i++) if (!fd_open[i]) { fd_open[i] = 1; return i; }
    return -1;
}
static int open_fds(void) {
    int n = 0;
    for (int i = 0; i < FDS; i++) n += fd_open[i];
    return n;
}
static int unwaited(void) {
    int n = 0;
    for (int i = 0; i < kids; i++) n += !kid[i].waited;
    return n;
}

int64_t nx_host_syscall(int64_t num, int64_t a1, int64_t a2, int64_t a3) {
    static int read_end;
    if (num == 16) {
        int32_t *fds = (int32_t *)(intptr_t)a1;
        if (no_pipe) return -24;
        read_end = fds[0] = new_fd();
        fds[1] = new_fd();
        return 0;
    }
    if (num == SYS_SPAWN_EX_NR) {
        if (no_spawn) return -2;
        memset(&kid[kids], 0, sizeof(kid[0]));
        kid[kids].used = 1;
        kid[kids].fd = read_end;
        kid[kids].text = "";
        return 100 + kids++;
    }
    if (num == SYS_FD_CTL_NR) return 0;
    if (num == SYS_CLOSE) {
        if (a1 < 3 || a1 >= FDS || !fd_open[a1]) { bad_calls++; return -9; }
        fd_open[a1] = 0;
        return 0;
    }
    if (num == SYS_READ) {
        for (int i = kids - 1; i >= 0; i--) {
            if (kid[i].fd != a1 || kid[i].waited) continue;
            size_t n = strlen(kid[i].text);
            if (!n) return kid[i].ended ? 0 : -11;
            if (n > (size_t)a3) n = (size_t)a3;
            memcpy((void *)(intptr_t)a2, kid[i].text, n);
            kid[i].text += n;
            return (int64_t)n;
        }
        bad_calls++;
        return -9;
    }
    if (num == 55 || num == SYS_WAIT_EX_NR) {
        int i = (int)a1 - 100;
        if (i < 0 || i >= kids || kid[i].waited) { bad_calls++; return -3; }
        if (num == 55) { kid[i].killed = kid[i].ended = 1; return 0; }
        CHECK(kid[i].ended, "waits for a program that has not ended: the window would hang");
        kid[i].waited = 1;
        return a1;
    }
    bad_calls++;
    return -38;
}
int64_t nx_host_syscall4(int64_t num, int64_t a1, int64_t a2, int64_t a3, int64_t a4) {
    (void)a4;
    return nx_host_syscall(num, a1, a2, a3);
}

/* ============ Tests ============ */

static const char *const ARGS[] = { "keys" };
static fetch_client_t f;

static void begin(void) {
    memset(&f, 0, sizeof(f));
    memset(fd_open, 0, sizeof(fd_open));
    fd_open[0] = fd_open[1] = fd_open[2] = 1;
    kids = bad_calls = no_pipe = no_spawn = 0;
}

static void clean(const char *what, int running) {
    CHECK(open_fds() == 3 + running, "%s: %d descriptors are open", what, open_fds() - 3);
    CHECK(unwaited() == running, "%s: %d programs are left", what, unwaited());
    CHECK(bad_calls == 0, "%s: %d bad calls", what, bad_calls);
}

int main(void) {
    begin();
    CHECK(fetch_start(&f, ARGS, 1) == 0 && fetch_active(&f) && fetch_poll(&f) == 0, "started");
    CHECK(fetch_start(&f, ARGS, 1) == -1, "one at a time");
    clean("running", 1);
    kid[0].text = "progress 1 2\ndone /Users/Shared/Downloads/a.nxpkg\n";
    kid[0].ended = 1;
    CHECK(fetch_poll(&f) == 1 && f.state == FETCH_DONE, "done and ended at once");
    clean("ended", 0);

    /* The last line comes first, the end later: the Store stops polling then */
    static const char *const LAST[] = { "done /Users/Shared/Downloads/a.nxpkg\n", "failed offline\n" };
    for (int i = 0; i < 2; i++) {
        begin();
        for (int round = 0; round < 5; round++) {
            CHECK(fetch_start(&f, ARGS, 1) == 0, "start %d", round);
            clean("only the new one runs", 1);
            kid[round].text = LAST[i];
            CHECK(fetch_poll(&f) == 1 && f.state == (i ? FETCH_FAILED : FETCH_DONE) && !fetch_active(&f), "last line read");
        }
        kid[4].ended = 1;
        CHECK(fetch_poll(&f) == 1 && f.state == (i ? FETCH_FAILED : FETCH_DONE) && fetch_poll(&f) == 0, "polled on: its end is seen, the result stays");
        clean("in the end", 0);
    }

    /* Stopped, before and after its last line */
    for (int i = 0; i < 2; i++) {
        begin();
        CHECK(fetch_start(&f, ARGS, 1) == 0, "start");
        if (i) { kid[0].text = LAST[0]; (void)fetch_poll(&f); }
        fetch_stop(&f);
        CHECK(kid[0].killed && f.state == FETCH_IDLE, "stopped");
        fetch_stop(&f);
        clean("stopped", 0);
    }

    /* It ends without a word; it cannot start; a struct never used */
    begin();
    fetch_stop(&f);
    CHECK(fetch_poll(&f) == 0, "nothing runs");
    clean("never used", 0);
    CHECK(fetch_start(&f, ARGS, 1) == 0, "start");
    kid[0].ended = 1;
    CHECK(fetch_poll(&f) == 1 && f.state == FETCH_FAILED && !strcmp(f.word, "ended"), "ended without a word");
    clean("ended without a word", 0);
    no_spawn = 1;
    CHECK(fetch_start(&f, ARGS, 1) == -1 && f.state == FETCH_FAILED && !strcmp(f.word, "start"), "no program");
    clean("no program", 0);
    no_pipe = 1;
    CHECK(fetch_start(&f, ARGS, 1) == -1 && f.state == FETCH_FAILED, "no pipe");
    clean("no pipe", 0);
    CHECK(fetch_start(&f, ARGS, 0) == -1 && fetch_start(&f, ARGS, FETCH_ARGS_MAX + 1) == -1 && fetch_start(0, ARGS, 1) == -1 &&
          fetch_poll(0) == 0, "bad arguments");

    printf("[FETCHCLIENT] %d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
