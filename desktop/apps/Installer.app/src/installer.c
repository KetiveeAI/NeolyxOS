/*
 * NeolyxOS Installer - lists app packages and asks the desktop to install them
 *
 * Apps cannot write to /Applications (System Integrity Protection lets only
 * system processes write there), so this program never installs anything
 * itself. It:
 *
 *   1. lists the .nxpkg files in INST_FOLDERS (at most INST_MAX), reads
 *      each one (at most INST_MAX_BYTES) and checks it with the same SDK
 *      code the desktop uses (sdk/nxpkg, nxapp_check_package), so the user
 *      sees the app name and version, or why the package is damaged;
 *   2. when the user clicks Install, sends INVOKE "install" with the
 *      package path over NXBus (docs/desktop/proposals/nxbus.md). The
 *      desktop reads the file again, verifies it and its signature, and
 *      asks the user in a dialog this program cannot click. A damaged
 *      package is still sent when asked: the desktop refuses it and logs
 *      the refusal, which is how a tampered package is shown to fail.
 *
 * Everything is logged to the serial log with the "[Installer]" prefix.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "nxsyscall.h"
#include "nxui.h"
#include "nxbus.h"
#include "nxapp.h"

#define INST_MAX         8                       /* packages listed */
#define INST_MAX_BYTES   (32u * 1024u * 1024u)    /* same limit as the desktop */
#define INST_PATH_MAX    256
#define INST_TEXT_MAX    160
#define INST_DIR_BATCH   32

static const char *const INST_FOLDERS[] = { "/Users/Shared", "/Users/Shared/Downloads" };
#define INST_FOLDER_COUNT (sizeof(INST_FOLDERS) / sizeof(INST_FOLDERS[0]))

typedef struct {
    char path[INST_PATH_MAX];
    char text[INST_TEXT_MAX];   /* "Name 1.0  (file.nxpkg)" or why it is damaged */
    char name[NXMANIFEST_NAME_MAX];
    int  ok;                    /* passed nxapp_check_package here */
} inst_pkg_t;

static inst_pkg_t g_pkgs[INST_MAX];
static int g_count;
static nxui_handle_t g_status;
static char g_status_text[INST_TEXT_MAX + INST_PATH_MAX];
static nxbus_conn_t g_bus;      /* large: keep it off the stack */
static int g_bus_open;
static nx_dirent_t g_dir[INST_DIR_BATCH];

/* ---- small string helpers (no libc) ---- */

static int s_len(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void s_copy(char *dst, int cap, const char *src) {
    int n = 0;
    while (src && src[n] && n < cap - 1) { dst[n] = src[n]; n++; }
    dst[n] = '\0';
}

static void s_cat(char *dst, int cap, const char *src) {
    int n = s_len(dst);
    for (int i = 0; src && src[i] && n < cap - 1; i++) dst[n++] = src[i];
    dst[n] = '\0';
}

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

static int ends_with_ci(const char *s, const char *suffix) {
    int a = s_len(s), b = s_len(suffix);
    if (a <= b) return 0;
    for (int i = 0; i < b; i++) {
        if (lower(s[a - b + i]) != lower(suffix[i])) return 0;
    }
    return 1;
}

static void inst_log(const char *a, const char *b) {
    char line[INST_TEXT_MAX + INST_PATH_MAX];
    s_copy(line, (int)sizeof(line), "[Installer] ");
    s_cat(line, (int)sizeof(line), a);
    s_cat(line, (int)sizeof(line), b);
    s_cat(line, (int)sizeof(line), "\n");
    nx_debug_print(line);
}

static void set_status(const char *a, const char *b) {
    s_copy(g_status_text, (int)sizeof(g_status_text), a);
    s_cat(g_status_text, (int)sizeof(g_status_text), b);
    if (g_status > 0) nxui_label_set_text(g_status, g_status_text);
    inst_log(g_status_text, "");
}

/* ---- reading and checking one package ---- */

/* Read the whole file into a new buffer; returns its length or < 0 */
static int64_t read_file(const char *path, uint64_t size, uint8_t **out) {
    *out = 0;
    if (size == 0 || size > INST_MAX_BYTES) return -1;
    uint8_t *buf = (uint8_t *)nx_malloc(size);
    if (!buf) return -2;
    int fd = nx_open(path, 0);
    if (fd < 0) { nx_mfree(buf); return -3; }
    uint64_t got = 0;
    while (got < size) {
        int64_t r = nx_read(fd, buf + got, size - got);
        if (r <= 0) break;
        got += (uint64_t)r;
    }
    nx_close(fd);
    if (got != size) { nx_mfree(buf); return -4; }
    *out = buf;
    return (int64_t)got;
}

static void check_one(inst_pkg_t *p, const char *file, uint64_t size) {
    p->ok = 0;
    p->name[0] = '\0';
    uint8_t *buf = 0;
    int64_t len = read_file(p->path, size, &buf);
    if (len < 0) {
        s_copy(p->text, (int)sizeof(p->text), file);
        s_cat(p->text, (int)sizeof(p->text), len == -1 ? ": empty or larger than 32 MB" : ": cannot be read");
        inst_log("cannot read ", p->path);
        return;
    }
    nxpkg_t pkg;
    nxmanifest_t m;
    char why[NXAPP_ERROR_MAX];
    if (nxapp_check_package(buf, (size_t)len, &pkg, &m, why) != NXAPP_OK) {
        s_copy(p->text, (int)sizeof(p->text), file);
        s_cat(p->text, (int)sizeof(p->text), ": damaged (");
        s_cat(p->text, (int)sizeof(p->text), why);
        s_cat(p->text, (int)sizeof(p->text), ")");
        inst_log("damaged package: ", p->path);
        inst_log("  ", why);
    } else {
        p->ok = 1;
        s_copy(p->name, (int)sizeof(p->name), m.name);
        s_copy(p->text, (int)sizeof(p->text), m.name);
        s_cat(p->text, (int)sizeof(p->text), " ");
        s_cat(p->text, (int)sizeof(p->text), m.version);
        s_cat(p->text, (int)sizeof(p->text), (pkg.flags & NXPKG_FLAG_SIGNED) ? ", signed  (" : ", unsigned  (");
        s_cat(p->text, (int)sizeof(p->text), file);
        s_cat(p->text, (int)sizeof(p->text), ")");
        inst_log("found ", p->text);
    }
    nx_mfree(buf);
}

static void scan(void) {
    g_count = 0;
    for (size_t f = 0; f < INST_FOLDER_COUNT && g_count < INST_MAX; f++) {
        uint32_t n = 0;
        if (nx_readdir(INST_FOLDERS[f], g_dir, INST_DIR_BATCH, &n) != 0) continue;
        if (n > INST_DIR_BATCH) n = INST_DIR_BATCH;
        for (uint32_t i = 0; i < n && g_count < INST_MAX; i++) {
            const nx_dirent_t *e = &g_dir[i];
            if (e->type != NX_DIRENT_FILE || e->name[0] == '.' || !ends_with_ci(e->name, ".nxpkg")) continue;
            inst_pkg_t *p = &g_pkgs[g_count];
            if (s_len(INST_FOLDERS[f]) + 1 + s_len(e->name) >= INST_PATH_MAX) continue;
            s_copy(p->path, INST_PATH_MAX, INST_FOLDERS[f]);
            s_cat(p->path, INST_PATH_MAX, "/");
            s_cat(p->path, INST_PATH_MAX, e->name);
            check_one(p, e->name, e->size);
            g_count++;
        }
    }
}

/* ---- asking the desktop ---- */

static const char *bus_error(int r) {
    switch (-r) {
    case NXB_EAGAIN: return "another install is waiting for an answer. Finish it first.";
    case NXB_EPERM:  return "the desktop refused it. Its dialog says why; the refusal is in /Library/Logs/install.log.";
    case NXB_ENOENT: return "the package file is gone.";
    case NXB_EPIPE:  return "the connection to the desktop was lost.";
    default:         return "the desktop refused the request.";
    }
}

/* Called by NxUI when a button with an action id is clicked */
void rx_ui_on_action(int64_t action) {
    if (action < 1 || action > g_count) return;
    inst_pkg_t *p = &g_pkgs[action - 1];
    inst_log("asking the desktop to install ", p->path);
    if (!g_bus_open) {
        int r = nxbus_open(&g_bus);
        if (r != 0) {
            set_status("Cannot reach the desktop (NXBus is not running).", "");
            return;
        }
        g_bus_open = 1;
    }
    int r = nxbus_invoke(&g_bus, NXB_VERB_INSTALL, 0, p->path);
    if (r == (int)NXB_INVOKED_SYSTEM) {
        set_status("The desktop is asking you to confirm: ", p->ok ? p->name : p->path);
    } else if (r < 0) {
        if (r == -NXB_EPIPE) { nxbus_close(&g_bus); g_bus_open = 0; }
        set_status("Not installed: ", bus_error(r));
    } else {
        set_status("Unexpected answer from the desktop; nothing was installed.", "");
    }
}

void rx_ui_on_key(int64_t key) { (void)key; }

int main(void) {
    inst_log("started", "");
    scan();

    nxui_handle_t win = nxui_window_create("Installer", 620, 120 + (g_count ? g_count : 1) * 52);
    if (win <= 0) {
        inst_log("cannot create the window", "");
        return 1;
    }
    nxui_handle_t root = nxui_vstack(10);
    nxui_widget_set_background(root, 0x1C2230);

    nxui_handle_t title = nxui_label_create("Install an App");
    nxui_label_set_font_size(title, 18);
    nxui_label_set_color(title, 0xF0F0F0);
    nxui_add(root, title);

    nxui_handle_t info = nxui_label_create(
        "Packages in /Users/Shared. The desktop checks the signature and asks you first.");
    nxui_label_set_color(info, 0xB0B8C8);
    nxui_add(root, info);

    if (g_count == 0) {
        nxui_handle_t none = nxui_label_create("No .nxpkg packages found.");
        nxui_label_set_color(none, 0xE0C080);
        nxui_add(root, none);
    }
    for (int i = 0; i < g_count; i++) {
        nxui_handle_t row = nxui_hstack(12);
        nxui_handle_t b = nxui_button_create("Install");
        nxui_button_set_action(b, i + 1);
        nxui_button_set_colors(b, g_pkgs[i].ok ? 0x2F6FD0 : 0x5A4A4A, 0xFFFFFF);
        nxui_handle_t l = nxui_label_create(g_pkgs[i].text);
        nxui_label_set_color(l, g_pkgs[i].ok ? 0xE8ECF4 : 0xF0A0A0);
        nxui_add(row, b);
        nxui_add(row, l);
        nxui_add(root, row);
    }

    g_status = nxui_label_create("Choose a package.");
    nxui_label_set_color(g_status, 0x9FD0FF);
    nxui_add(root, g_status);

    nxui_window_set_root(win, root);
    nxui_window_set_background(win, 0x1C2230);
    int64_t errors = nxui_run(win);
    if (g_bus_open) nxbus_close(&g_bus);
    inst_log("closed", "");
    return errors == 0 ? 0 : 1;
}
