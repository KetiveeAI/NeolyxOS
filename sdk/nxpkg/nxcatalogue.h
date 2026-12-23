/*
 * NeolyxOS SDK - the store's signed files: key list and catalogue
 *
 * Design: docs/desktop/proposals/store-client.md (approved 2026-12-23).
 * Exact layout: System/Library/Specs/nxstore.md. In short, both files are
 * fixed-size little-endian records followed by a signature block of
 * nxsign.h:
 *
 *   key list    keys.nxk       signed by a root key       magic "NXKL"/"NXKS"
 *   catalogue   catalogue.nxc  signed by a catalogue key  magic "NXCT"/"NXCS"
 *
 * Both files come from the network, so a reader trusts nothing: the size
 * and the signature are checked before any record is looked at, then every
 * field. It is all or nothing; a file with one bad byte is refused.
 *
 * What these functions do not decide: whether a file is older than one seen
 * before, or expired. Both need state and a clock, which only the desktop
 * keeps (docs/desktop/proposals/store-client.md, section 4). They do tell
 * the times and serials, and refuse a file that claims to be valid for
 * longer than the owner decided.
 *
 * Freestanding like nxpkg.c: no libc, no allocation, no I/O. Needs
 * nxsign.c, nxmanifest.c and lib/nxcrypto.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_SDK_NXCATALOGUE_H
#define NEOLYX_SDK_NXCATALOGUE_H

#include <stdint.h>
#include <stddef.h>
#include "nxsign.h"

#define NXCAT_ERROR_MAX       192

/* ============ Key list ============ */

#define NXKEYS_HEADER_SIZE    40
#define NXKEYS_RECORD_SIZE    80
#define NXKEYS_MAX            NXSIGN_MAX_KEYS
#define NXKEYS_FILE_MAX       (64u * 1024u)
#define NXKEYS_NAME_MAX       32
#define NXKEYS_VALID_MAX      (90ull * 86400ull)     /* seconds from issued to expires */

#define NXKEYS_ROLE_CATALOGUE 1
#define NXKEYS_ROLE_PACKAGE   2

#define NXKEYS_ACTIVE         1   /* trusted for its role */
#define NXKEYS_RETIRED        2   /* signs nothing new; see nxkeys_state in the spec */
#define NXKEYS_REVOKED        3   /* nothing it signed is accepted, for good */

typedef enum {
    NXCAT_OK = 0,
    NXCAT_ERR_ARG,          /* NULL pointer or a buffer that is too small */
    NXCAT_ERR_FORMAT,       /* damaged, malformed or too large */
    NXCAT_ERR_SIGNATURE,    /* not signed by a key that may sign this file */
    NXCAT_ERR_NEEDS_KEYS    /* the catalogue needs a newer key list */
} nxcat_status_t;

typedef struct {
    nxsign_key_t key;       /* public key, id and name */
    uint8_t role;           /* NXKEYS_ROLE_* */
    uint8_t state;          /* NXKEYS_ACTIVE, RETIRED or REVOKED */
    uint64_t not_after;     /* unix time after which it is not used; 0 = none */
} nxkeys_entry_t;

typedef struct {
    uint64_t serial;
    uint64_t issued;        /* unix time */
    uint64_t expires;
    uint32_t count;
    nxkeys_entry_t keys[NXKEYS_MAX];
} nxkeys_t;

/**
 * nxkeys_open - Check a key list and read it.
 * @buf, @len: the whole file
 * @roots, @root_count: the root keys (from the image only)
 * @out:       filled on NXCAT_OK, cleared otherwise; holds no pointer to @buf
 * @error:     optional, NXCAT_ERROR_MAX bytes: one English sentence
 */
nxcat_status_t nxkeys_open(const uint8_t *buf, size_t len, const nxsign_key_t *roots, size_t root_count,
                           nxkeys_t *out, char *error);

/** nxkeys_find - The entry with this key id, or NULL. */
const nxkeys_entry_t *nxkeys_find(const nxkeys_t *list, const uint8_t id[NXSIGN_ID_LEN]);

/**
 * nxkeys_write - Make a signed key list from @list (its key ids are computed
 * here). @out needs NXKEYS_HEADER_SIZE + count * NXKEYS_RECORD_SIZE +
 * NXSIGN_BLOCK_SIZE bytes. The result was read back with nxkeys_open.
 */
nxcat_status_t nxkeys_write(const nxkeys_t *list, const uint8_t root_seed[NXSIGN_KEY_LEN],
                            uint8_t *out, size_t cap, size_t *out_len, char *error);

/* ============ Catalogue ============ */

#define NXCAT_HEADER_SIZE     96
#define NXCAT_RECORD_SIZE     640
#define NXCAT_FILE_MAX        (4u * 1024u * 1024u)
#define NXCAT_MAX_APPS        2048u
#define NXCAT_ICONS_MAX       (8u * 1024u * 1024u)
#define NXCAT_PACKAGE_MAX     (32u * 1024u * 1024u)   /* the desktop's limit for one package */
#define NXCAT_VALID_MAX       (14ull * 86400ull)      /* seconds from issued to expires */
#define NXCAT_HASH_LEN        32

#define NXCAT_FLAG_WITHDRAWN  1u  /* the app is no longer offered */

/* One app. The text pointers are NUL-terminated and point into the file;
 * the description is not terminated (see description_len). */
typedef struct {
    const char *bundle_id;
    const char *name;
    const char *version;
    const char *category;
    const char *min_version;    /* versions below this are withdrawn */
    const char *developer;
    const char *summary;
    const char *description;    /* UTF-8, description_len bytes */
    uint32_t description_len;
    uint8_t package_sha256[NXCAT_HASH_LEN];
    uint8_t signer[NXSIGN_ID_LEN];
    uint32_t package_size;
    uint32_t flags;
    uint32_t min_abi;           /* major << 16 | minor */
    uint32_t icon_off;          /* inside the icon file */
    uint32_t icon_size;         /* 0 = no icon */
} nxcat_app_t;

typedef struct {
    const uint8_t *base;
    uint32_t total_size;        /* without the signature block */
    uint64_t serial;
    uint64_t issued;            /* unix time */
    uint64_t expires;
    uint32_t keys_serial;       /* oldest key list it may be used with */
    uint32_t count;
    uint32_t text_off, text_size;
    uint32_t icons_size;
    uint8_t icons_sha256[NXCAT_HASH_LEN];
    uint8_t signer[NXSIGN_ID_LEN];   /* the catalogue key that signed it */
} nxcat_t;

/**
 * nxcat_open - Check a whole catalogue: size, signature, header, every record.
 * @buf, @len: the whole file; must stay in place while @out is used
 * @keys:      an accepted key list. Only its active catalogue keys whose
 *             not_after is not before @now count.
 * @now:       unix time, for not_after
 * @out:       filled on NXCAT_OK, cleared otherwise
 * @error:     optional, NXCAT_ERROR_MAX bytes
 * Returns NXCAT_ERR_NEEDS_KEYS for a well signed catalogue whose keys_serial
 * is above the key list's serial.
 */
nxcat_status_t nxcat_open(const uint8_t *buf, size_t len, const nxkeys_t *keys, uint64_t now,
                          nxcat_t *out, char *error);

/** nxcat_app - Record @i of an opened catalogue. Returns 0, or -1. */
int nxcat_app(const nxcat_t *cat, uint32_t i, nxcat_app_t *out);

/** nxcat_find - The app with this bundle id. Returns 0, or -1 (none). */
int nxcat_find(const nxcat_t *cat, const char *bundle_id, nxcat_app_t *out);

/**
 * nxcat_write - Make a signed catalogue.
 * @head:  serial, issued, expires, keys_serial, icons_size and icons_sha256
 *         are used
 * @apps:  sorted by bundle_id; icon_off must follow the order of the apps
 *         without gaps
 * @out:   at least nxcat_size() bytes
 * The result was read back with nxcat_open.
 */
nxcat_status_t nxcat_write(const nxcat_t *head, const nxcat_app_t *apps, uint32_t count,
                           const uint8_t catalogue_seed[NXSIGN_KEY_LEN],
                           uint8_t *out, size_t cap, size_t *out_len, char *error);

/** nxcat_size - Bytes nxcat_write needs, or 0 when the catalogue is too large. */
size_t nxcat_size(const nxcat_app_t *apps, uint32_t count);

/** nxcat_text_ok - Valid UTF-8 without control or text-direction characters. */
int nxcat_text_ok(const uint8_t *s, size_t len);

/** nxcat_strerror - Fixed English text for a status. Never NULL. */
const char *nxcat_strerror(nxcat_status_t status);

#endif /* NEOLYX_SDK_NXCATALOGUE_H */
