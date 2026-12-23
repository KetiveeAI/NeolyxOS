/*
 * NeolyxOS SDK - what a machine knows about the store
 *
 * Holds the accepted key list and catalogue, remembers what may never go
 * back (the highest serials, revoked keys, the newest time seen) and
 * decides from it whether a package may be installed. Design:
 * docs/desktop/proposals/store-client.md, sections 4 to 6; files:
 * System/Library/Specs/nxstore.md.
 *
 * Two programs use it. The desktop owns the state: it opens it writable,
 * and is the only one whose answers count. The Store app opens the same
 * files read-only to show them.
 *
 *   /System/Library/Keys/store/<name>.pub   root keys              (image)
 *   /System/Library/Store/keys.nxk          key list of the image  (image)
 *   /System/Library/Store/minimums          lowest serials, build time (image)
 *   /Library/Store/keys.nxk, catalogue.nxc, state                  (desktop)
 *
 * Files in /Library/Store are replaced by write, flush, rename, flush. The
 * old and the new copy overlap at every moment (<name>.new, <name>.old), and
 * nxstore_load ends what a power cut interrupted, so a cut at any point
 * leaves the old or the new list, never none. The list is saved before the
 * state that remembers its serial.
 *
 * Without a root key the store is not set up: every list is refused, and
 * packages are judged by the keys on the image alone.
 *
 * Freestanding like nxinstall.c; file access, memory and the log come from
 * the caller.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_SDK_NXSTORE_H
#define NEOLYX_SDK_NXSTORE_H

#include <stdint.h>
#include <stddef.h>
#include "nxcatalogue.h"
#include "nxinstall.h"

#define NXSTORE_ROOTS_DIR     "/System/Library/Keys/store"
#define NXSTORE_IMAGE_DIR     "/System/Library/Store"
#define NXSTORE_LIBRARY_DIR   "/Library/Store"
#define NXSTORE_KEYS_NAME      "keys.nxk"
#define NXSTORE_CATALOGUE_NAME "catalogue.nxc"
#define NXSTORE_STATE_NAME     "state"
#define NXSTORE_MINIMUMS_NAME  "minimums"

#define NXSTORE_ROOTS_MAX     4
#define NXSTORE_REVOKED_MAX   256     /* revoked keys remembered for good */
#define NXSTORE_PACKAGE_KEYS_MAX (NXSIGN_MAX_KEYS + NXKEYS_MAX)
#define NXSTORE_KEYS_FILE_CAP (NXKEYS_HEADER_SIZE + NXKEYS_MAX * NXKEYS_RECORD_SIZE + NXSIGN_BLOCK_SIZE)
#define NXSTORE_STATE_CAP     (160 + NXSTORE_REVOKED_MAX * NXSIGN_ID_LEN + 32)

typedef enum {
    NXSTORE_OK = 0,           /* accepted and saved */
    NXSTORE_SAME,             /* this exact file was accepted before */
    NXSTORE_ERR_ARG,
    NXSTORE_ERR_NOT_SET_UP,   /* the image has no store root key */
    NXSTORE_ERR_INVALID,      /* damaged, malformed or not signed as it must be */
    NXSTORE_ERR_NEEDS_KEYS,   /* the catalogue needs a newer key list first, or the one here expired */
    NXSTORE_ERR_OLD,          /* older than what was accepted, or than the image */
    NXSTORE_ERR_FORKED,       /* the same serial as the accepted one, other content */
    NXSTORE_ERR_IO            /* accepted, but the disk could not save it */
} nxstore_result_t;

/* What the store can do now, worst first */
typedef enum {
    NXSTORE_NOT_SET_UP = 0,
    NXSTORE_NO_KEYS,          /* no key list yet */
    NXSTORE_KEYS_EXPIRED,
    NXSTORE_NO_CATALOGUE,     /* none yet, or its key was withdrawn or replaced */
    NXSTORE_CATALOGUE_EXPIRED,
    NXSTORE_READY             /* installs may be offered */
} nxstore_status_t;

typedef struct {
    uint64_t serial;                  /* 0 = nothing accepted yet */
    uint8_t sha256[NXCAT_HASH_LEN];
} nxstore_seen_t;

/* About 14 KiB: keep it static. Fields are for reading only. */
typedef struct {
    const nxinstall_fs_t *fs;
    void *(*alloc)(size_t size);
    void (*release)(void *p);
    const char *library;              /* where the state lives */
    int writable;

    nxsign_key_t roots[NXSTORE_ROOTS_MAX];
    uint32_t root_count;
    uint64_t built;                   /* build time of the image */
    uint64_t min_keys, min_catalogue; /* lowest serials the image allows */

    nxstore_seen_t seen_keys, seen_catalogue;
    uint64_t seen_catalogue_keys;     /* the key list serial that catalogue names */
    uint64_t newest_keys;             /* newest "issued" of a key list */
    uint64_t newest_catalogue;        /* and of a catalogue; 0 once its key is revoked */
    uint8_t newest_signer[NXSIGN_ID_LEN];
    uint32_t revoked_count;
    uint8_t revoked[NXSTORE_REVOKED_MAX][NXSIGN_ID_LEN];

    uint32_t keys_len;                /* 0 = no key list */
    uint8_t keys_file[NXSTORE_KEYS_FILE_CAP];
    nxkeys_t keys;                    /* remembered revocations are applied */
    uint8_t *catalogue_file;          /* from alloc; NULL = no catalogue. It may be
                                       * out of date: see nxstore_status */
    uint32_t catalogue_len;
    nxcat_t catalogue;

    int unsaved;                      /* the disk does not hold all of this yet */
} nxstore_t;

/**
 * nxstore_load - Read root keys, image files and the saved state.
 * @image_dir, @roots_dir, @library_dir: normally the paths above; the strings
 *            must stay valid
 * @writable: 1 in the desktop: leftovers of a power cut are repaired
 * @rtc:      the hardware clock, unix time (0 = unknown)
 * Whatever is missing, damaged or too old is dropped and logged; @st is
 * always usable afterwards. Returns 0, or -1 for a missing callback.
 */
int nxstore_load(nxstore_t *st, const nxinstall_fs_t *fs, void *(*alloc)(size_t), void (*release)(void *),
                 const char *roots_dir, const char *image_dir, const char *library_dir, int writable, uint64_t rtc);

/** nxstore_close - Release the catalogue. */
void nxstore_close(nxstore_t *st);

/**
 * nxstore_now - The time used for every decision: the latest of @rtc, the
 * image's build time and the newest "issued" accepted. A clock that was set
 * back cannot bring an old list back to life. A catalogue moves it at most to
 * the day its key list expires, and only until its key is revoked.
 */
uint64_t nxstore_now(const nxstore_t *st, uint64_t rtc);

nxstore_status_t nxstore_status(const nxstore_t *st, uint64_t rtc);

/**
 * nxstore_accept_keys / nxstore_accept_catalogue - Take a file from the
 * network. It is used only when it is correctly signed and newer; then it is
 * saved. An expired but newer list is taken too: its revocations count, and
 * nxstore_status says that it is out of date.
 * Of two catalogues the one that names the newer key list is newer, then the
 * one with the higher serial: a new key list always ends what a stolen
 * catalogue key did. No new catalogue is taken once the key list has expired.
 * @buf, @len: the bytes, copied when accepted
 * @error:     optional, NXCAT_ERROR_MAX bytes: why it was refused
 */
nxstore_result_t nxstore_accept_keys(nxstore_t *st, const uint8_t *buf, size_t len, uint64_t rtc, char *error);
nxstore_result_t nxstore_accept_catalogue(nxstore_t *st, const uint8_t *buf, size_t len, uint64_t rtc, char *error);

/**
 * nxstore_package_keys - The keys that may sign a package now: those of the
 * image and the list's package keys, without revoked keys and without any
 * key the list names for the catalogue.
 * @out: at least NXSTORE_PACKAGE_KEYS_MAX entries. Returns how many.
 * A retired key is included; nxstore_allow decides about its packages.
 */
size_t nxstore_package_keys(const nxstore_t *st, const nxsign_key_t *image_keys, size_t image_count,
                            nxsign_key_t *out);

/** nxstore_is_revoked - Whether the key with this id was ever revoked. */
int nxstore_is_revoked(const nxstore_t *st, const uint8_t id[NXSIGN_ID_LEN]);

/**
 * nxstore_allow - May this package, whose signature by @key_id was verified,
 * be installed? Refused: a revoked key, a retired key (or one past its
 * not_after) unless the current catalogue lists exactly this file, another
 * signer than the catalogue names for the app, and a version below the
 * catalogue's min_version. The last accepted catalogue counts for the last
 * two also after it expired and after its key was retired, not after its key
 * was revoked.
 * @why: at least NXAPP_ERROR_MAX bytes: one sentence when refused
 * Returns 1 or 0.
 */
int nxstore_allow(const nxstore_t *st, const nxmanifest_t *m, const uint8_t key_id[NXSIGN_ID_LEN],
                  const uint8_t file_sha256[NXCAT_HASH_LEN], uint64_t rtc, char *why);

/**
 * nxstore_withdrawn - Whether this version of an app was withdrawn: its app
 * is flagged, or the version is below min_version. Returns 1 or 0.
 */
int nxstore_withdrawn(const nxstore_t *st, const char *bundle_id, const char *version);

/** nxstore_hash - SHA-256 of a package file, for nxstore_allow. 0 or -1 */
int nxstore_hash(const uint8_t *data, size_t len, uint8_t out[NXCAT_HASH_LEN]);

/** nxstore_strerror - Fixed English text. Never NULL. */
const char *nxstore_strerror(nxstore_result_t r);

#endif /* NEOLYX_SDK_NXSTORE_H */
