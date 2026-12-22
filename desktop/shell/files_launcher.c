/*
 * NeolyxOS - Files (Path) and Notes launchers, desktop side
 *
 * Path and Notes run as their own processes (/apps/Path and /apps/Notes,
 * desktop/viewhost). The desktop keeps the entry points other parts of the
 * shell call:
 *
 *   path_view_open_at(path)       desktop icons, Notes "Show in Path": show
 *                                 a folder in the open Path window (window
 *                                 protocol 1.1 OPEN_PATH), or start Path
 *                                 there (argv[1])
 *   notes_view_open_file(path)    a text file: the same for Notes
 *   desktop_shell_open_path(path) SHELL_OPEN from an app (nxserver), NXBus
 *                                 "open": a folder opens in Path, a text
 *                                 file in Notes
 *
 * Paths are normalized and checked against the file system here; an app's
 * path is never used as given.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "app_view.h"
#include "nxpath_relay.h"
#include "nxserver/nxserver.h"
#include "../../sdk/nxwindow/nxwin_proto.h"
#include "nxsyscall.h"
#include "fs/log_path.h"

static void fl_log(const char *a, const char *b) {
    nx_debug_print("[FILES] ");
    nx_debug_print(a);
    if (b) { nx_debug_print(" "); nx_debug_print(b); }
    nx_debug_print("\n");
}

/* A path, without personal file names. */
static void fl_log_path(const char *a, const char *path) {
    char shown[LOG_PATH_MAX];
    fl_log(a, log_path_format(path, shown, (int)sizeof(shown)));
}

static int fl_streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* The open window of a built-in app program (title "Path" or "Notes")
 * whose process the shell started from that app's program. The title alone
 * is not enough: any app can call its window "Notes", and must not be sent
 * the paths the user opens. */
static uint32_t fl_app_window(const char *app) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        const desktop_window_t *w = desktop_window_slot(i);
        if (!w || !w->id || !fl_streq(w->title, app)) continue;
        uint32_t pid = nxserver_window_pid(w->id);
        if (pid && desktop_app_started_pid(app, pid)) return w->id;
    }
    return 0;
}

/* Show canon (already normalized) in the app's open window, or start the
 * app with canon as argv[1]. 0 when sent or started. */
static int fl_open_in(const char *app, const char *canon) {
    uint32_t id = fl_app_window(app);
    if (id) {
        int r = nxserver_open_path(id, canon);
        if (r == 0) {
            desktop_activate_window(id);
            return 0;
        }
        fl_log(app, "cannot take the path now; starting a new window");
    }
    int r = desktop_start_app_with(app, canon);
    if (r != 0) fl_log_path("could not start the app for", canon);
    return r == 0 ? 0 : -1;
}

int path_view_open_at(const char *path) {
    char canon[NXRELAY_PATH_MAX];
    if (!path || nxrelay_normalize(path, canon, (int)sizeof(canon)) != NXRELAY_OK) {
        fl_log_path("open_at: rejected", path);
        return -1;
    }
    return fl_open_in("Path", canon);
}

int notes_view_open_file(const char *path) {
    char canon[NXRELAY_PATH_MAX];
    if (!path || nxrelay_normalize(path, canon, (int)sizeof(canon)) != NXRELAY_OK ||
        !nxrelay_is_text_name(canon)) {
        fl_log_path("notes: rejected", path);
        return -1;
    }
    return fl_open_in("Notes", canon);
}

int desktop_shell_open_path(const char *path) {
    char canon[NXRELAY_PATH_MAX];
    if (!path || nxrelay_normalize(path, canon, (int)sizeof(canon)) != NXRELAY_OK) return -NXW_EINVAL;
    nxrelay_kind_t kind;
    if (nxrelay_stat(canon, &kind, 0) != NXRELAY_OK) return -NXW_ENOENT_PATH;
    if (kind == NXRELAY_KIND_FOLDER) return path_view_open_at(canon) == 0 ? 0 : -NXW_EINVAL;
    if (kind == NXRELAY_KIND_FILE && nxrelay_is_text_name(canon)) {
        return notes_view_open_file(canon) == 0 ? 0 : -NXW_EINVAL;
    }
    fl_log_path("no app opens", canon);
    return -NXW_ENOEXEC;
}
