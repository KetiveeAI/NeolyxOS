/*
 * NeolyxOS Store - download one store file and check it
 *
 * The rules of docs/desktop/proposals/store-client.md, section 7. A file
 * whose hash is known (package, icons) is written to
 * "<folder>/.store-<first 16 hash digits>.part", resumed where it stopped,
 * read back from the disk, compared with its hash and only then given its
 * name. The key list and the catalogue have no hash; they are fetched whole
 * and their signature is checked by whoever reads them.
 *
 * The server is not trusted: status, length, range and coding of every
 * answer are checked before its first byte is written, no redirect is
 * followed and nothing is ever written past the expected size.
 *
 * Nothing here is a security decision about a package: the desktop checks
 * signature and version itself before it installs anything.
 *
 * Uses lib/nxhttp for the network; files, time and messages come from the
 * caller, so tests/host/nxfetch_test.c runs this code against a server that
 * misbehaves. Needs the C library's string.h only.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_STORE_NXFETCH_H
#define NEOLYX_STORE_NXFETCH_H

#include <stddef.h>
#include <stdint.h>

#include "nxhttp/http.h"

#define NXF_PATH_MAX      256
#define NXF_URL_MAX       512
#define NXF_HASH_LEN      32
#define NXF_BUFFER        65536u                 /* bytes collected per disk write */
#define NXF_FLUSH_EVERY   (4u * 1024u * 1024u)
#define NXF_SIZE_MAX      (32u * 1024u * 1024u)  /* largest file with a hash */
#define NXF_RESERVE       (8u * 1024u * 1024u)   /* disk space left free */
#define NXF_KEEP_SECONDS  (7ull * 86400ull)      /* unfinished or unused downloads */
#define NXF_TRIES         3                      /* new tries, after 2, 8 and 30 s */

typedef enum {
    NXF_OK = 0,
    NXF_ERR_ARG,           /* wrong caller input */
    NXF_ERR_OFFLINE,       /* no answer, or the connection kept breaking */
    NXF_ERR_CERTIFICATE,   /* the server's certificate is not trusted, or the date is wrong */
    NXF_ERR_SERVER,        /* the server answered with an error or a redirect */
    NXF_ERR_DAMAGED,       /* twice not the file that was asked for */
    NXF_ERR_FULL,          /* not enough disk space */
    NXF_ERR_DISK,          /* the disk could not read or save it */
    NXF_ERR_STOPPED        /* the caller asked to stop; a part is kept */
} nxf_result_t;

enum { NXF_READ = 0, NXF_APPEND, NXF_FRESH };     /* fs.open: read, add at the end, start empty */
enum { NXF_WRITE_FAILED = -1, NXF_WRITE_FULL = -2 };

/* All paths are absolute. 0 or a value >= 0 means success unless stated. */
typedef struct {
    void *ctx;
    int64_t (*size)(void *ctx, const char *path);            /* -1: no such file, -2: error */
    int (*open)(void *ctx, const char *path, int mode);      /* a handle, or < 0 */
    int (*write)(void *ctx, int h, const uint8_t *d, size_t n);   /* all of it, or NXF_WRITE_* */
    long (*read)(void *ctx, int h, uint8_t *buf, size_t n);  /* 0 at the end */
    int (*flush)(void *ctx, int h);                          /* onto the device */
    int (*close)(void *ctx, int h);
    int (*remove)(void *ctx, const char *path);              /* 0 also when there is none */
    int (*rename)(void *ctx, const char *from, const char *to);   /* @to does not exist */
    int (*free_bytes)(void *ctx, const char *folder, uint64_t *out);   /* < 0: not known */
    int (*find)(void *ctx, const char *folder, uint32_t index, char *name, size_t cap);  /* 1, 0 end, < 0 */
    void (*sleep)(void *ctx, uint32_t ms);
    uint64_t (*now)(void *ctx);                              /* unix time, 0 = not known */
    /* Return non-zero to stop */
    int (*progress)(void *ctx, uint64_t done, uint64_t total);   /* total 0 = not known */
    int (*retrying)(void *ctx, uint32_t seconds);
} nxf_env_t;

typedef struct {
    const char *url;                /* https */
    const char *folder;             /* exists, no '/' at the end */
    const char *name;               /* final file name, NXF_NAME rules below */
    int hashed;                     /* 1: sha256 and size are known */
    uint8_t sha256[NXF_HASH_LEN];
    uint64_t size;                  /* hashed: the exact size, 1..NXF_SIZE_MAX */
    uint64_t max_size;              /* not hashed: the largest size taken */
    uint64_t extra_space;           /* free space needed besides the file itself */
    uint32_t total_ms;              /* time limit for one request */
    const nxt_trust_store *roots;
    /* For tests only; the program never sets them */
    int allow_http;
    uint32_t io_timeout_ms;         /* 0 = nxhttp's default */
} nxf_job_t;

/* About 100 KiB, plus the client: keep it static */
typedef struct {
    uint8_t buf[NXF_BUFFER];
    nxh_response resp;
    int http_rc;                    /* last nxh_err_t, for the log */
    int status;                     /* last HTTP status, for the log */
    char path[NXF_PATH_MAX];        /* the finished file, after NXF_OK */
} nxf_work_t;

/**
 * nxf_name_ok - A final file name: 1 to 100 letters, digits, spaces and
 * "._-", or a leading ".store-" for the store's own files; no other leading
 * '.', no space at an end.
 */
int nxf_name_ok(const char *name);

/**
 * nxf_run - Download @job.
 * @client: set up with nxh_client_init
 * A hashed file that is already complete is not fetched again. If another
 * file has the name, "-2" to "-9" is added before the extension; nothing
 * that is not ours is overwritten. A file without a hash replaces the one
 * with its name.
 * After NXF_ERR_OFFLINE, SERVER, CERTIFICATE and STOPPED the part stays, and
 * the next run goes on from there. After FULL, DISK and DAMAGED it is gone.
 */
nxf_result_t nxf_run(const nxf_job_t *job, const nxf_env_t *env, nxh_client *client, nxf_work_t *w);

/**
 * nxf_clean - Delete what is older than NXF_KEEP_SECONDS: parts, and finished
 * downloads that are still exactly the bytes that were downloaded. Files of
 * others are never touched. Returns how many files were deleted, or -1.
 */
int nxf_clean(const char *folder, const nxf_env_t *env, nxf_work_t *w);

/** nxf_word / nxf_strerror - One word for programs, a sentence for the log. Never NULL. */
const char *nxf_word(nxf_result_t r);
const char *nxf_strerror(nxf_result_t r);

#endif /* NEOLYX_STORE_NXFETCH_H */
