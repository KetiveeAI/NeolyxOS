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
 *   3. What an interrupted install of the same app left is repaired
 *      (nxinstall_recover does the same for every app at each start).
 *   4. Every file is written into a hidden staging folder
 *      <root>/.staging-<name>.app, and the volume is flushed.
 *   5. If <root>/<name>.app exists, its manifest.npa must carry the same
 *      bundle_id; otherwise the package is refused before step 4 (one app
 *      can never replace another that happens to share its name), and its
 *      version must not be higher than the package's: an old signed package
 *      with a known hole must not replace a fixed one. The same version may
 *      be installed again. A higher version of the same bundle_id under
 *      another name refuses the package too. There is no override. The old
 *      bundle is renamed to <root>/.previous-<name>.app and flushed.
 *   6. The staging folder is renamed to <root>/<name>.app and flushed. If
 *      either fails the new bundle is taken out and the previous one
 *      renamed back.
 *   7. The previous bundle is removed.
 *
 * Power cuts: <name>.app only ever names a whole, flushed bundle, and
 * after a cut at any point nxinstall_recover() finds the old version, the
 * new version or no app. It needs these rules from the volume: rename
 * leaves the old name, the new name or both, never neither; flush puts
 * everything before it on the media. The kernel's FAT driver keeps them
 * (kernel/src/fs/fat.c, tests/host/install_powercut_test.c); NXFS has not
 * been checked and is not a volume apps are installed on.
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
#define NXINSTALL_APPS_MAX   1024    /* entries of the install folder that are looked at */
#define NXINSTALL_RECOVER_MAX 256    /* leftovers handled in one nxinstall_recover */
#define NXINSTALL_MANIFEST_READ_MAX NXPKG_MAX_MANIFEST

typedef enum {
    NXINSTALL_OK = 0,
    NXINSTALL_ERR_ARG,        /* NULL pointer, missing callback or bad root */
    NXINSTALL_ERR_INVALID,    /* the package failed nxapp_check_package */
    NXINSTALL_ERR_SIGNATURE,  /* unsigned, unknown signer or bad signature */
    NXINSTALL_ERR_NAME,       /* the app name cannot be a folder name */
    NXINSTALL_ERR_CONFLICT,   /* another app (other bundle_id) has that name */
    NXINSTALL_ERR_IO,         /* a file system call failed */
    NXINSTALL_ERR_OLDER,      /* a newer version of the app is installed */
    NXINSTALL_ERR_POLICY,     /* the caller's policy refused the package */
    NXINSTALL_ERR_MISSING     /* the app to remove is not installed */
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
    /* Create @path (must not exist) with exactly these bytes. They need not
     * be on the media until flush. A partial file is removed on failure.
     * @executable is 1 for the program. */
    int (*write_file)(void *ctx, const char *path, const uint8_t *data,
                      uint32_t size, int executable);
    /* Read at most @cap bytes of a file; returns the size read (a file
     * larger than @cap is an error) */
    long (*read_file)(void *ctx, const char *path, uint8_t *buf, uint32_t cap);
    /* Rename within one volume; @to must not exist */
    int (*rename)(void *ctx, const char *from, const char *to);
    /* Remove a file or a whole folder tree. A missing path is success.
     * After a rename that was cut half way two names can share one folder:
     * then only this name may go, not the content. On NeolyxOS that means
     * trying rmdir first and emptying the folder only when the kernel
     * answers "not empty". */
    int (*remove_tree)(void *ctx, const char *path);
    /* Put everything written to the volume of @path (an existing file or
     * folder) on the media, names and drive write cache included */
    int (*flush)(void *ctx, const char *path);
    /* Find an entry of folder @dir whose name starts with @prefix, after
     * passing over @skip such entries. 1 = its name is in @name (capacity
     * @cap; a name that does not fit is passed over), 0 = no more, < 0 =
     * error. */
    int (*find)(void *ctx, const char *dir, const char *prefix, uint32_t skip,
                char *name, uint32_t cap);
    /* One line for the install log (no newline). May be NULL. */
    void (*log)(void *ctx, const char *line);
} nxinstall_fs_t;

typedef struct {
    nxmanifest_t manifest;               /* valid when the package passed step 1 */
    char bundle_path[NXINSTALL_PATH_MAX]; /* <root>/<name>.app on success */
    int replaced;                         /* 1 when an older copy was replaced */
    int changed;                          /* 1 when the installed apps may differ from before:
                                           * always on success; on failure only when
                                           * the swap could not be undone */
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

/*
 * A rule of the caller about who may sign what (the desktop: the store's key
 * states, nxstore_allow). Asked once, after the signature was verified and
 * before anything is written.
 */
typedef struct {
    void *ctx;
    /* @key_id:      id of the key whose signature was verified
     * @file_sha256: SHA-256 of the whole package file
     * @why:         NXAPP_ERROR_MAX bytes; the reason when refused
     * Returns 1 to go on, anything else refuses the package. */
    int (*allow)(void *ctx, const nxmanifest_t *m, const uint8_t key_id[NXSIGN_ID_LEN],
                 const uint8_t file_sha256[32], char *why);
} nxinstall_policy_t;

/**
 * nxinstall_package_with - nxinstall_package with a policy. NULL: none.
 */
nxinstall_status_t nxinstall_package_with(const uint8_t *buf, size_t len, const char *root,
                                          const nxsign_key_t *keys, size_t key_count,
                                          const nxinstall_policy_t *policy,
                                          const nxinstall_fs_t *fs, uint8_t *scratch,
                                          nxinstall_result_t *out, char *error);

/**
 * nxinstall_check_installed - The rules of step 5 on their own: may the app
 * described by @m be installed next to what is in @root? nxinstall_package
 * applies the same function, so a caller that asks the user first can refuse
 * early and say what an update changes. Reads only.
 * @root, @fs, @scratch, @error: as for nxinstall_package
 * @m:         the manifest of the package
 * @installed: receives the manifest of the copy that would be replaced
 * @replacing: receives 1 when there is such a copy, else 0
 * Returns NXINSTALL_OK, or why it is refused: NXINSTALL_ERR_CONFLICT,
 * NXINSTALL_ERR_OLDER, NXINSTALL_ERR_NAME, NXINSTALL_ERR_IO or
 * NXINSTALL_ERR_ARG.
 */
nxinstall_status_t nxinstall_check_installed(const char *root, const nxmanifest_t *m,
                                             const nxinstall_fs_t *fs, uint8_t *scratch,
                                             nxmanifest_t *installed, int *replacing, char *error);

/**
 * nxinstall_is_gone - Whether <root>/<folder> ("Name.app") is not installed
 * and no interrupted update can bring it back.
 * Returns 1 = gone, 0 = there or coming back, -1 = cannot tell.
 */
int nxinstall_is_gone(const char *root, const char *folder, const nxinstall_fs_t *fs);

/**
 * nxinstall_remove - Remove an installed app.
 * @name:      its manifest name (the folder is <root>/<name>.app)
 * @bundle_id: must match the installed manifest, so that what goes is what
 *             the user was asked about
 * @changed:   receives 1 when the app is no longer usable, also when the
 *             function then failed
 * The rest as for nxinstall_package. The folder is renamed to
 * <root>/.removing-<name>.app and the volume flushed; from then on the app is
 * gone. A power cut leaves the whole app or none; nxinstall_recover deletes
 * what is left of the folder. A previous copy an install could not delete
 * goes first, or the next start would bring it back.
 * Returns NXINSTALL_OK (left files are a logged warning), NXINSTALL_ERR_ARG,
 * NXINSTALL_ERR_NAME, NXINSTALL_ERR_MISSING, NXINSTALL_ERR_CONFLICT (another
 * app, or no valid manifest) or NXINSTALL_ERR_IO.
 */
nxinstall_status_t nxinstall_remove(const char *root, const char *name, const char *bundle_id,
                                    const nxinstall_fs_t *fs, uint8_t *scratch, int *changed, char *error);

/**
 * nxinstall_recover - Repair what interrupted installs left in @root: the
 * previous copy is put back when the app itself is missing, and staging
 * folders, spare copies and half removed apps are removed. Call it once at start, before
 * anything lists or runs the apps in @root. Every step is logged.
 * @root, @fs, @scratch: as for nxinstall_package
 * @repaired: optional, number of apps repaired
 * @failed:   optional, number of problems left (tried again next time)
 * Returns NXINSTALL_OK, NXINSTALL_ERR_ARG or NXINSTALL_ERR_IO (something
 * is left; the bundles that are whole can still be used).
 */
nxinstall_status_t nxinstall_recover(const char *root, const nxinstall_fs_t *fs, uint8_t *scratch,
                                     uint32_t *repaired, uint32_t *failed);

/**
 * nxinstall_name_ok - Whether a manifest name can be a bundle folder name.
 * (The manifest checker already limits the characters.) Returns 1 or 0.
 */
int nxinstall_name_ok(const char *name);

/** nxinstall_strerror - Fixed English text for a status. Never NULL. */
const char *nxinstall_strerror(nxinstall_status_t status);

#endif /* NEOLYX_SDK_NXINSTALL_H */
