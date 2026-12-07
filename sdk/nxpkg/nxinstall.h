/*
 * NeolyxOS SDK - install an .nxpkg application package
 *
 * The one install engine of the system. It works on a package held in
 * memory and reaches the file system only through the callbacks in
 * nxinstall_fs_t, so the same code runs in the NeolyxOS process that
 * installs and in host tests against a temporary folder.
 *
 * What nxinstall_package() does, in order; any failure stops it, removes
 * what it created and leaves an existing installation as it was:
 *
 *   1. nxapp_check_package(): container, every CRC-32, manifest, program
 *      (a NeolyxOS program), icon; then nxsign_verify() against the
 *      trusted keys the caller passes. An unsigned package, one signed by
 *      an unknown key or one whose signature does not match is refused.
 *      Nothing is written before both pass.
 *   2. The folder name is the manifest "name" plus ".app". A name that
 *      starts with '.', ends with '.' or ' ', or is longer than
 *      NXINSTALL_NAME_MAX is refused.
 *   3. Every file is written into a hidden staging folder
 *      <root>/.staging-<name>.app (a leftover one from an interrupted
 *      install is removed first).
 *   4. If <root>/<name>.app exists, its manifest.npa must carry the same
 *      bundle_id; otherwise the package is refused (one app can never
 *      replace another that happens to share its name). The old bundle is
 *      renamed to <root>/.previous-<name>.app.
 *   5. The staging folder is renamed to <root>/<name>.app. If that fails
 *      the previous bundle is renamed back.
 *   6. The previous bundle is removed.
 *
 * Every refusal, failure and success is reported through fs->log as one
 * line ("nxinstall: ..."), which the caller appends to its install log.
 *
 * Freestanding like nxpkg.c: no libc, no allocation, no I/O of its own.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_SDK_NXINSTALL_H
#define NEOLYX_SDK_NXINSTALL_H

#include <stdint.h>
#include <stddef.h>
#include "nxpkg.h"
#include "nxmanifest.h"
#include "nxapp.h"
#include "nxsign.h"

#define NXINSTALL_PATH_MAX   512     /* any path the engine builds, with NUL */
#define NXINSTALL_NAME_MAX   63      /* bundle folder name without ".app" */
#define NXINSTALL_LOG_MAX    384     /* one log line, with NUL */
#define NXINSTALL_MANIFEST_READ_MAX NXPKG_MAX_MANIFEST

typedef enum {
    NXINSTALL_OK = 0,
    NXINSTALL_ERR_ARG,        /* NULL pointer, missing callback or bad root */
    NXINSTALL_ERR_INVALID,    /* the package failed nxapp_check_package */
    NXINSTALL_ERR_SIGNATURE,  /* unsigned, unknown signer or bad signature */
    NXINSTALL_ERR_NAME,       /* the app name cannot be a folder name */
    NXINSTALL_ERR_CONFLICT,   /* another app (other bundle_id) has that name */
    NXINSTALL_ERR_IO          /* a file system call failed */
} nxinstall_status_t;

/* What a path is, as fs->kind reports it */
#define NXINSTALL_KIND_NONE  0
#define NXINSTALL_KIND_FILE  1
#define NXINSTALL_KIND_DIR   2

/*
 * File system callbacks. Paths are absolute (for the host tests: rooted
 * in the test folder) and NUL-terminated. Each returns 0 on success and a
 * negative value on failure unless noted.
 */
typedef struct {
    void *ctx;
    /* NXINSTALL_KIND_* for @path, or < 0 on an I/O error */
    int (*kind)(void *ctx, const char *path);
    /* Create one folder; its parent exists. An existing folder is an error. */
    int (*mkdir)(void *ctx, const char *path);
    /* Create @path (must not exist) with exactly these bytes, durably.
     * @executable is 1 for the program. */
    int (*write_file)(void *ctx, const char *path, const uint8_t *data,
                      uint32_t size, int executable);
    /* Read at most @cap bytes of a file; returns the size read (a file
     * larger than @cap is an error) */
    long (*read_file)(void *ctx, const char *path, uint8_t *buf, uint32_t cap);
    /* Rename within one volume; @to must not exist */
    int (*rename)(void *ctx, const char *from, const char *to);
    /* Remove a file or a whole folder tree. A missing path is success. */
    int (*remove_tree)(void *ctx, const char *path);
    /* One line for the install log (no newline). May be NULL. */
    void (*log)(void *ctx, const char *line);
} nxinstall_fs_t;

typedef struct {
    nxmanifest_t manifest;               /* valid when the package passed step 1 */
    char bundle_path[NXINSTALL_PATH_MAX]; /* <root>/<name>.app on success */
    int replaced;                         /* 1 when an older copy was replaced */
    uint32_t file_count;
    uint32_t total_size;                  /* package size in bytes */
    char signer[NXSIGN_NAME_MAX];         /* name of the trusted key that signed it */
} nxinstall_result_t;

/**
 * nxinstall_package - Verify and install one package (see the top of this file).
 * @buf, @len:  the whole .nxpkg file, already read into memory
 * @root:       the folder that holds bundles, e.g. "/Applications";
 *              absolute, no trailing '/', no "." or ".." part
 * @keys, @key_count: the trusted signing keys (none: every package is refused)
 * @fs:         file system callbacks
 * @scratch:    caller buffer of at least NXINSTALL_MANIFEST_READ_MAX bytes,
 *              used to read an installed manifest
 * @out:        filled as far as the install got
 * @error:      optional, NXAPP_ERROR_MAX bytes; why it failed
 */
nxinstall_status_t nxinstall_package(const uint8_t *buf, size_t len, const char *root,
                                     const nxsign_key_t *keys, size_t key_count,
                                     const nxinstall_fs_t *fs, uint8_t *scratch,
                                     nxinstall_result_t *out, char *error);

/**
 * nxinstall_name_ok - Whether a manifest name can be a bundle folder name.
 * (The manifest checker already limits the characters.) Returns 1 or 0.
 */
int nxinstall_name_ok(const char *name);

/** nxinstall_strerror - Fixed English text for a status. Never NULL. */
const char *nxinstall_strerror(nxinstall_status_t status);

#endif /* NEOLYX_SDK_NXINSTALL_H */
