/*
 * NeolyxOS Store - starts store-fetch and follows it (see fetch/main.c)
 *
 * One download at a time per fetch_client_t. Nothing here blocks: call
 * fetch_poll from the program's timer. The caller zeroes the struct once.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_STORE_FETCH_CLIENT_H
#define NEOLYX_STORE_FETCH_CLIENT_H

#include <stdint.h>

#define FETCH_PROGRAM   "/bin/store-fetch"
#define FETCH_ARGS_MAX  4            /* kind and its arguments */
#define FETCH_PATH_MAX  256

typedef enum {
    FETCH_IDLE = 0,
    FETCH_RUNNING,
    FETCH_RETRYING,                  /* waiting retry_s seconds, then goes on */
    FETCH_DONE,                      /* path is set */
    FETCH_FAILED                     /* word is set, see nxf_word() */
} fetch_state_t;

typedef struct {
    fetch_state_t state;
    uint64_t done, total;            /* bytes; total 0 = not known */
    uint32_t retry_s;
    char path[FETCH_PATH_MAX];
    char word[16];
    /* private */
    int pid, fd;
    int len, skip;
    char line[FETCH_PATH_MAX + 32];
} fetch_client_t;

/**
 * fetch_start - Start a download, for example { "package", hash, size, name }.
 * @args: @count strings, 1..FETCH_ARGS_MAX
 * Returns 0; -1 when one is running or the program cannot be started (then
 * the state is FETCH_FAILED with the word "start").
 */
int fetch_start(fetch_client_t *f, const char *const *args, int count);

/** fetch_poll - Take what the program said. Returns 1 when something changed.
 * Need not be called again once fetch_active is 0: the next start ends with
 * whatever the last program left. */
int fetch_poll(fetch_client_t *f);

/** fetch_stop - Cancel; what arrived is kept for the next time. */
void fetch_stop(fetch_client_t *f);

/** fetch_active - 1 while a download runs or waits. */
int fetch_active(const fetch_client_t *f);

/** fetch_line - One line of the program, without its line end (for tests). */
void fetch_line(fetch_client_t *f, const char *line);

#endif /* NEOLYX_STORE_FETCH_CLIENT_H */
