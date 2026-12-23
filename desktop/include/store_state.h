/*
 * NeolyxOS Desktop - the store's key list and catalogue
 *
 * The desktop keeps what this machine knows about the store in
 * /Library/Store (sdk/nxpkg/nxstore.h) and applies it to every install. It
 * never uses the network: an app downloads the two files and hands them over
 * with INVOKE "store-keys" or "store-catalogue" and a path
 * (docs/desktop/proposals/store-client.md, section 6). Any app may; only a
 * correctly signed, newer file changes anything.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_STORE_STATE_H
#define NEOLYX_STORE_STATE_H

#include <stdint.h>
#include "nxstore.h"

#define STORE_VERB_INTERVAL_MS 10000u   /* per verb and calling program */
#define STORE_VERB_CALLERS     16       /* callers remembered for that */

/*
 * store_state_init - Load it, and end a save that a power cut interrupted.
 * Call once at start, right after app_install_recover().
 */
void store_state_init(void);

/* The state (never NULL; nothing is set up before store_state_init). */
const nxstore_t *store_state(void);

typedef enum { STORE_FILE_KEYS = 0, STORE_FILE_CATALOGUE } store_file_t;

/*
 * store_state_take - Check a downloaded file and keep it.
 * @path:   absolute path under /Users
 * @caller: app id of the calling app, NULL when it is not known
 * Returns 0 when it is in use now (or was already), else a negative errno:
 * -11 called again too soon, -2 no such file, -22 bad path, -90 too large,
 * -12 out of memory or the disk could not save it, -8 this system has no
 * store, -1 not signed as it must be, older, or needing a newer key list
 */
int store_state_take(store_file_t what, const char *path, const char *caller);

#endif /* NEOLYX_STORE_STATE_H */
