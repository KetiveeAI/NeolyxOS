/*
 * NeolyxOS SDK - application manifest (manifest.npa) reader and checker
 *
 * manifest.npa is the JSON file at the top of every application bundle.
 * This reader checks that the whole file is well-formed JSON and that the
 * fields the system relies on are present and valid. Fields it does not
 * know (menu, requirements, author, ...) are accepted and ignored.
 *
 * Required fields:
 *   name         1-63 characters: letters, digits, space, '.', '_', '-'
 *   version      MAJOR.MINOR.PATCH, digits only
 *   bundle_id    reverse-DNS, at least three parts of [a-z0-9-]
 *   category     one of nxmanifest_categories[]
 *   binary       safe relative path of the program inside the bundle
 *   permissions  array of names from nxmanifest_permissions[] (may be empty)
 * Optional fields that are checked when present:
 *   icon         safe relative path
 *   language     1-15 characters of [a-z0-9+#-]
 *
 * Freestanding like nxpkg.c: no libc, no allocation, no I/O.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_SDK_NXMANIFEST_H
#define NEOLYX_SDK_NXMANIFEST_H

#include <stdint.h>
#include <stddef.h>
#include "nxpkg.h"

#define NXMANIFEST_NAME_MAX         64
#define NXMANIFEST_VERSION_MAX      32
#define NXMANIFEST_BUNDLE_ID_MAX    128
#define NXMANIFEST_CATEGORY_MAX     32
#define NXMANIFEST_LANGUAGE_MAX     16
#define NXMANIFEST_PERMISSION_MAX   48
#define NXMANIFEST_MAX_PERMISSIONS  32
#define NXMANIFEST_MAX_DEPTH        32
#define NXMANIFEST_ERROR_MAX        160

typedef enum {
    NXMANIFEST_OK = 0,
    NXMANIFEST_ERR_ARG,       /* NULL pointer, empty or oversized input */
    NXMANIFEST_ERR_SYNTAX,    /* not well-formed JSON */
    NXMANIFEST_ERR_MISSING,   /* a required field is absent */
    NXMANIFEST_ERR_FIELD      /* a field has the wrong type or value */
} nxmanifest_status_t;

typedef struct {
    char name[NXMANIFEST_NAME_MAX];
    char version[NXMANIFEST_VERSION_MAX];
    char bundle_id[NXMANIFEST_BUNDLE_ID_MAX];
    char category[NXMANIFEST_CATEGORY_MAX];
    char binary[NXPKG_PATH_MAX];
    char icon[NXPKG_PATH_MAX];              /* "" when absent */
    char language[NXMANIFEST_LANGUAGE_MAX]; /* "" when absent */
    uint32_t permission_count;
    char permissions[NXMANIFEST_MAX_PERMISSIONS][NXMANIFEST_PERMISSION_MAX];
} nxmanifest_t;

/* NULL-terminated lists of the accepted category and permission names */
extern const char *const nxmanifest_categories[];
extern const char *const nxmanifest_permissions[];

/**
 * nxmanifest_parse - Check a manifest and extract its system fields.
 * @json, @len: the file contents (need not be NUL-terminated)
 * @out:        filled on success
 * @error:      optional buffer of at least NXMANIFEST_ERROR_MAX bytes; on
 *              failure it receives one English sentence naming the problem
 */
nxmanifest_status_t nxmanifest_parse(const char *json, size_t len,
                                     nxmanifest_t *out, char *error);

/**
 * The rules of single fields, for other files that name an app (the store's
 * catalogue). Each returns 1 when @s is valid, 0 when not or NULL.
 */
int nxmanifest_name_ok(const char *s);
int nxmanifest_version_ok(const char *s);
int nxmanifest_bundle_id_ok(const char *s);
int nxmanifest_category_ok(const char *s);

/**
 * nxmanifest_version_compare - Order two MAJOR.MINOR.PATCH versions.
 * The three parts compare as numbers of any length ("1.10.0" is newer than
 * "1.9.0", "01.0.0" equals "1.0.0").
 * @order: receives -1, 0 or 1 when @a is older than, equal to or newer
 *         than @b
 * Returns 0, or -1 when a pointer is NULL or either text is not a version;
 * @order is then 0 and must not be used.
 */
int nxmanifest_version_compare(const char *a, const char *b, int *order);

#endif /* NEOLYX_SDK_NXMANIFEST_H */
