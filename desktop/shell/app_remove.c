/*
 * NeolyxOS Desktop - an installed app and its permissions (see app_remove.h)
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include "../include/app_remove.h"
#include "../include/nxpolicy.h"

#define AR_FOLDER_MAX (NXINSTALL_NAME_MAX + 8)     /* "Name.app" */

typedef struct {
    const char *root;
    const nxinstall_fs_t *fs;
} ar_ctx_t;

/* Whether the app with this id ("<root>/Name.app/bin/name") is gone. Only a
 * clear yes counts; any other id is not ours to judge. */
static int ar_gone(void *ctx, const char *id) {
    const ar_ctx_t *c = (const ar_ctx_t *)ctx;
    char folder[AR_FOLDER_MAX];
    int i = 0, n = 0;
    for (; c->root[i]; i++) if (id[i] != c->root[i]) return 0;
    if (id[i++] != '/') return 0;
    for (; id[i] && id[i] != '/'; i++) {
        if (n >= AR_FOLDER_MAX - 1) return 0;
        folder[n++] = id[i];
    }
    folder[n] = '\0';
    if (id[i] != '/' || n < 5 || folder[0] == '.' || folder[n - 4] != '.' || folder[n - 3] != 'a' ||
        folder[n - 2] != 'p' || folder[n - 1] != 'p') return 0;
    return nxinstall_is_gone(c->root, folder, c->fs) == 1;
}

int app_permissions_tidy(const char *root, const nxinstall_fs_t *fs) {
    if (!root || !fs) return -1;
    ar_ctx_t c = { root, fs };
    return nxpolicy_forget_apps(ar_gone, &c) == NXPOLICY_OK ? 0 : -1;
}

int app_permissions_ready(const char *root, const char *name, const nxinstall_fs_t *fs) {
    if (!root || !name || !fs) return -1;
    if (app_permissions_tidy(root, fs) == 0) return 0;
    char folder[AR_FOLDER_MAX];
    int n = 0;
    while (name[n] && n < NXINSTALL_NAME_MAX) { folder[n] = name[n]; n++; }
    if (name[n]) return -1;
    for (int i = 0; i < 5; i++) folder[n + i] = ".app"[i];
    /* An update keeps the rules of the app that is there */
    return nxinstall_is_gone(root, folder, fs) == 0 ? 0 : -1;
}

nxinstall_status_t app_remove_run(const char *root, const char *name, const char *bundle_id, const nxinstall_fs_t *fs,
                                  uint8_t *scratch, int *changed, char *error) {
    nxinstall_status_t st = nxinstall_remove(root, name, bundle_id, fs, scratch, changed, error);
    if (st != NXINSTALL_OK) return st;
    if (app_permissions_tidy(root, fs) != 0 && fs->log)
        fs->log(fs->ctx, "warning: the disk could not save that the removed app's permissions are forgotten; "
                         "done before the next install or at the next start");
    return st;
}
