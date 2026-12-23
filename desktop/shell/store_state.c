/*
 * NeolyxOS Desktop - the store's key list and catalogue (see store_state.h)
 *
 * All rules are in sdk/nxpkg/nxstore.c. This file gives it the desktop's
 * file system, clock and memory, and limits how often apps may call.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "../include/store_state.h"
#include "../include/app_install.h"
#include "../include/nxsyscall.h"
#include "../include/nxpath_relay.h"

static nxstore_t g_store;

/* When a program last called a verb; at = 0: free */
static struct {
    char app[NXRELAY_PATH_MAX];
    uint64_t at;
    store_file_t what;
} g_callers[STORE_VERB_CALLERS];

static void *st_alloc(size_t size) { return nx_malloc(size); }
static void st_free(void *p) { nx_mfree(p); }

static int st_same(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

void store_state_init(void) {
    static const char *const words[] = {
        "not set up", "no key list yet", "key list out of date", "no catalogue yet", "catalogue out of date", "ready"
    };
    const nxinstall_fs_t *fs = app_install_fs();
    if (nxstore_load(&g_store, fs, st_alloc, st_free, NXSTORE_ROOTS_DIR, NXSTORE_IMAGE_DIR, NXSTORE_LIBRARY_DIR, 1,
                     nx_rtc_unix()) != 0) {
        nx_debug_print("[STORE] cannot start: a callback is missing\n");
        return;
    }
    nx_debug_print("[STORE] ");
    nx_debug_print(words[nxstore_status(&g_store, nx_rtc_unix())]);
    nx_debug_print("\n");
}

const nxstore_t *store_state(void) { return &g_store; }

/* 1 when this caller may use the verb now. Unknown callers share one entry */
static int st_may_call(store_file_t what, const char *caller) {
    uint64_t now = nx_gettime();
    int slot = -1;
    if (!caller) caller = "";
    for (int i = 0; i < STORE_VERB_CALLERS; i++) {
        int recent = g_callers[i].at != 0 && now - g_callers[i].at < STORE_VERB_INTERVAL_MS;
        if (!recent) slot = i;
        else if (g_callers[i].what == what && st_same(g_callers[i].app, caller)) return 0;
    }
    if (slot < 0) return 0;
    int n = 0;
    while (caller[n] && n < (int)sizeof(g_callers[0].app) - 1) { g_callers[slot].app[n] = caller[n]; n++; }
    g_callers[slot].app[n] = '\0';
    g_callers[slot].what = what;
    g_callers[slot].at = now ? now : 1;
    return 1;
}

int store_state_take(store_file_t what, const char *path, const char *caller) {
    char canon[NXRELAY_PATH_MAX];
    static const char k_users[] = "/Users/";
    if (what != STORE_FILE_KEYS && what != STORE_FILE_CATALOGUE) return -22;
    if (!st_may_call(what, caller)) return -11;
    if (g_store.root_count == 0) return -8;
    if (!path || nxrelay_normalize(path, canon, (int)sizeof(canon)) != NXRELAY_OK) return -22;
    for (int i = 0; k_users[i]; i++) if (canon[i] != k_users[i]) return -22;

    uint32_t cap = what == STORE_FILE_KEYS ? NXKEYS_FILE_MAX : NXCAT_FILE_MAX;
    nxrelay_kind_t kind;
    uint64_t size = 0;
    if (nxrelay_stat(canon, &kind, &size) != NXRELAY_OK || kind != NXRELAY_KIND_FILE) return -2;
    if (size == 0 || size > cap) return -90;
    uint8_t *buf = nx_malloc(size);
    if (!buf) return -12;
    /* Read once; everything after works on this copy */
    const nxinstall_fs_t *fs = app_install_fs();
    long got = fs->read_file(fs->ctx, canon, buf, (uint32_t)size);
    nxstore_result_t r = NXSTORE_ERR_INVALID;
    if (got > 0) {
        r = what == STORE_FILE_KEYS ? nxstore_accept_keys(&g_store, buf, (size_t)got, nx_rtc_unix(), 0)
                                    : nxstore_accept_catalogue(&g_store, buf, (size_t)got, nx_rtc_unix(), 0);
    }
    nx_mfree(buf);
    if (r == NXSTORE_OK && what == STORE_FILE_CATALOGUE) app_install_warn_withdrawn();
    switch (r) {
    case NXSTORE_OK:
    case NXSTORE_SAME:           return 0;
    case NXSTORE_ERR_NOT_SET_UP: return -8;
    case NXSTORE_ERR_IO:         return -12;
    default:                     return -1;
    }
}
