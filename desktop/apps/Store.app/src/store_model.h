/*
 * NeolyxOS Store - what it knows and does, without a window
 *
 * The Store has no rights of its own. It reads the lists the desktop has
 * accepted (/Library/Store, checked again here), compares them with the
 * installed apps on this machine, starts /bin/store-fetch for every download
 * and hands files to the desktop with NXBus INVOKE. The desktop decides about
 * lists and packages, and asks the user before it installs.
 *
 * store_tick moves everything forward and never blocks for long; the window
 * (store_view.c) calls it from its redraw timer. All effects go through
 * store_ops_t, so tests/host/store_model_test.c can play the system.
 *
 * It contacts the server only from store_check (when the Store opens and when
 * the user asks) and store_get. Searches never leave the machine.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NEOLYX_STORE_MODEL_H
#define NEOLYX_STORE_MODEL_H

#include <stdint.h>
#include <stddef.h>
#include "nxstore.h"
#include "fetch_client.h"

#define STORE_APPS_DIR        "/Applications"
#define STORE_DOWNLOADS       "/Users/Shared/Downloads"
#define STORE_INSTALLED_MAX   256
#define STORE_SEARCH_MAX      40
#define STORE_TEXT_MAX        200
#define STORE_CATEGORIES_MAX  16
#define STORE_INVOKE_GAP_MS   600u      /* the bus takes one request per 500 ms */
#define STORE_VERB_GAP_MS     10500u    /* the desktop takes each list once per 10 s */
#define STORE_CONFIRM_MS      600000u   /* how long an install is watched for */

typedef struct {
    void *ctx;
    const nxinstall_fs_t *fs;           /* read_file, find and kind are used */
    void *(*alloc)(size_t size);
    void (*release)(void *p);
    uint64_t (*now_ms)(void *ctx);      /* steady clock */
    uint64_t (*rtc)(void *ctx);         /* unix time, 0 = unknown */
    int (*fetch_start)(fetch_client_t *f, const char *const *args, int count);
    int (*fetch_poll)(fetch_client_t *f);
    void (*fetch_stop)(fetch_client_t *f);
    /* NXBus INVOKE: NXB_INVOKED_* or a negative errno */
    int (*invoke)(void *ctx, const char *verb, const char *path);
    void (*remove_file)(void *ctx, const char *path);
    uint32_t abi;                       /* of the running system, major << 16 | minor */
} store_ops_t;

typedef struct {
    char bundle_id[NXMANIFEST_BUNDLE_ID_MAX];
    char name[NXMANIFEST_NAME_MAX];
    char version[NXMANIFEST_VERSION_MAX];
} store_installed_t;

/* What the button of an app does */
typedef enum {
    STORE_ACT_NONE = 0,       /* cannot be installed now: the lists are out of date */
    STORE_ACT_INSTALL,
    STORE_ACT_UPDATE,
    STORE_ACT_INSTALLED,      /* nothing newer; it is started from the app drawer */
    STORE_ACT_NEEDS_OS,       /* made for a newer NeolyxOS */
    STORE_ACT_BUSY            /* this app is being downloaded */
} store_action_t;

typedef struct {
    nxcat_app_t app;          /* points into the catalogue: until the next store_tick */
    const store_installed_t *installed;   /* NULL when it is not */
    store_action_t action;
    int withdrawn;            /* the installed version was withdrawn */
} store_row_t;

typedef enum {
    STORE_IDLE = 0,
    STORE_GET_KEYS, STORE_GIVE_KEYS,
    STORE_GET_CATALOGUE, STORE_GIVE_CATALOGUE,
    STORE_GET_ICONS,
    STORE_GET_PACKAGE, STORE_GIVE_PACKAGE
} store_step_t;

typedef enum { STORE_NOTE_NONE = 0, STORE_NOTE_INFO, STORE_NOTE_WARNING } store_note_t;

/* About 150 KiB: keep it static. Fields are for reading only. */
typedef struct {
    const store_ops_t *ops;
    nxstore_t lists;
    nxstore_status_t status;
    int lists_open;

    store_installed_t installed[STORE_INSTALLED_MAX];
    int installed_count;

    uint8_t *icons;                       /* NULL until they are here and right */
    uint32_t icons_len;
    uint32_t icons_version;               /* changes when icons does */

    /* What is shown: catalogue records, by category and name */
    uint16_t shown[NXCAT_MAX_APPS];
    int shown_count;
    char search[STORE_SEARCH_MAX + 1];
    char category[NXMANIFEST_CATEGORY_MAX];   /* "" = all */
    int updates_only;
    const char *categories[STORE_CATEGORIES_MAX];
    int category_count;
    int updates;                          /* apps with an update or a warning */

    store_step_t step;
    fetch_client_t fetch;
    uint64_t next_ms, last_invoke_ms;
    int tries;
    char refresh_word[16];                /* why the last check failed, "" = it did not */
    int refused;                          /* the desktop refused a list of the last check */

    char get_id[NXMANIFEST_BUNDLE_ID_MAX];     /* the app being fetched */
    char get_name[NXMANIFEST_NAME_MAX];
    char get_version[NXMANIFEST_VERSION_MAX];
    uint32_t get_size;

    char wait_id[NXMANIFEST_BUNDLE_ID_MAX];    /* the desktop asks about this one */
    char wait_name[NXMANIFEST_NAME_MAX];
    char wait_version[NXMANIFEST_VERSION_MAX];
    char wait_path[FETCH_PATH_MAX];
    uint64_t wait_until, wait_next;

    store_note_t note_kind;               /* result of the last thing the user did */
    char note[STORE_TEXT_MAX];
} store_model_t;

/** store_init - Read the lists and the installed apps. Contacts nobody. */
int store_init(store_model_t *m, const store_ops_t *ops);
void store_close(store_model_t *m);

/** store_check - Ask the server for newer lists. -1 while something runs. */
int store_check(store_model_t *m);

/** store_get - Download an app and hand it to the desktop. -1 when it cannot. */
int store_get(store_model_t *m, const char *bundle_id);

/** store_cancel - Stop the download of an app; it goes on from there later. */
void store_cancel(store_model_t *m);

/** store_tick - Move on. Returns 1 when something to show has changed. */
int store_tick(store_model_t *m);

/** store_tick_in - Milliseconds until store_tick has work, or 0: none. */
uint32_t store_tick_in(const store_model_t *m);

/** store_rescan - Look at the installed apps again. */
void store_rescan(store_model_t *m);

void store_set_search(store_model_t *m, const char *text);
/** store_set_category - @category NULL: all. @updates_only: the Updates page. */
void store_set_category(store_model_t *m, const char *category, int updates_only);

/** store_row - The app at place @i of what is shown. 0 or -1 */
int store_row(const store_model_t *m, int i, store_row_t *out);
/** store_find - The app with this bundle id. 0 or -1 */
int store_find(const store_model_t *m, const char *bundle_id, store_row_t *out);
/** store_icon - The app's icon file (NXIB), or NULL. */
const uint8_t *store_icon(const store_model_t *m, const nxcat_app_t *app, uint32_t *size);

int store_checking(const store_model_t *m);     /* 1 while the lists are fetched */
int store_getting(const store_model_t *m);      /* 1 while an app is fetched */

/** store_banner - The state of the store in a title and one sentence; both
 * STORE_TEXT_MAX. STORE_NOTE_NONE: nothing to say. */
store_note_t store_banner(const store_model_t *m, char *title, char *text);

/** store_signer - Name of the key the catalogue names for this app, or "". */
const char *store_signer(const store_model_t *m, const nxcat_app_t *app);

/* "12 December 2026", and "1.4 MB" */
void store_date(uint64_t unix_time, char *out, int cap);
void store_size(uint64_t bytes, char *out, int cap);

/** store_icon_pixels - Decode a 128 x 128 NXIB icon to premultiplied ARGB.
 * @out: 128 * 128 pixels. 0, or -1 when it is not one. */
#define STORE_ICON_DIM 128
int store_icon_pixels(const uint8_t *file, uint32_t size, uint32_t *out);

#endif /* NEOLYX_STORE_MODEL_H */
