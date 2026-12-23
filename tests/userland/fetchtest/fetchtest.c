/*
 * fetchtest - runs /bin/store-fetch the way the Store does (/apps/fetchtest)
 *
 * It uses the Store's own code to start and follow the program
 * (desktop/apps/Store.app/fetch/fetch_client.c) and works through
 * /Users/Shared/fetchtest.txt, one download per line:
 *
 *   ok      ARGS...          must finish
 *   <word>  ARGS...          must fail with this word ("damaged", "server", ...)
 *   stop    ARGS...          is stopped after the first 256 KiB
 *
 * ARGS are store-fetch's arguments. scripts/qemu_store_test.py writes the
 * file and plays the server. Without the file there is nothing to test.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include <nx/sys.h>

#include "fetch_client.h"

#define PLAN      "/Users/Shared/fetchtest.txt"
#define LIMIT_MS  90000u

static char plan[4096];
static fetch_client_t f;

static void say(const char *text) {
    char line[400];
    snprintf(line, sizeof(line), "[fetchtest] %s\n", text);
    nxsys_debug_print(line);
}

static int run(char *line) {
    char *word[1 + FETCH_ARGS_MAX], text[300];
    int n = 0;
    for (char *w = strtok(line, " "); w && n < 1 + FETCH_ARGS_MAX; w = strtok(NULL, " ")) word[n++] = w;
    if (n < 2) return 0;
    uint64_t t0 = nxsys_time();
    int retries = 0, polls = 0;
    if (fetch_start(&f, (const char *const *)word + 1, n - 1) != 0) { say("FAIL: store-fetch did not start"); return -1; }
    while (fetch_active(&f)) {
        fetch_state_t was = f.state;
        if (!fetch_poll(&f)) nxsys_sleep(20);
        polls++;
        if (f.state == FETCH_RETRYING && was != FETCH_RETRYING) retries++;
        if (strcmp(word[0], "stop") == 0 && f.done >= 256 * 1024) { fetch_stop(&f); break; }
        if (nxsys_time() - t0 > LIMIT_MS) { fetch_stop(&f); say("FAIL: takes too long"); return -1; }
    }
    int ok = f.state == FETCH_DONE ? strcmp(word[0], "ok") == 0
           : f.state == FETCH_FAILED ? strcmp(word[0], f.word) == 0
           : f.state == FETCH_IDLE && strcmp(word[0], "stop") == 0;
    snprintf(text, sizeof(text), "%s %s: wanted %s, got %s, %llu of %llu bytes, %d retries, %llu ms", ok ? "ok  " : "FAIL:",
             word[1], word[0], f.state == FETCH_DONE ? "ok" : f.state == FETCH_IDLE ? "stop" : f.word,
             (unsigned long long)f.done, (unsigned long long)f.total, retries, (unsigned long long)(nxsys_time() - t0));
    say(text);
    /* Take the end of the pipe, so the program is collected */
    while (f.pid) if (!fetch_poll(&f)) nxsys_sleep(5);
    return ok ? 0 : -1;
}

int main(void) {
    int fd = (int)nxsys_open(PLAN, NXSYS_O_RDONLY, 0);
    long n = fd >= 0 ? nxsys_read(fd, plan, sizeof(plan) - 1) : -1;
    if (fd >= 0) nxsys_close(fd);
    if (n <= 0) {
        say("SKIP: no " PLAN " (see scripts/qemu_store_test.py)");
        say("RESULT: PASS");
        return 0;
    }
    plan[n] = '\0';
    int bad = 0;
    for (char *p = plan; *p;) {
        char *e = p + strcspn(p, "\n"), *next = *e ? e + 1 : e;
        *e = '\0';
        if (*p && run(p) != 0) bad++;
        p = next;
    }
    say(bad ? "RESULT: FAIL" : "RESULT: PASS");
    return bad ? 1 : 0;
}
