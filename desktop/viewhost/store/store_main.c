/*
 * NeolyxOS - Store as its own process (/apps/Store)
 *
 * The view and the logic are in desktop/apps/Store.app/src; this file gives
 * them files, time, NXBus and the download program. It is an ordinary user
 * process without any grant: it reads /Library/Store and /Applications,
 * writes nothing there, and every request to the desktop goes through the
 * bus, where App Permissions apply ("Talk to other apps").
 *
 * It does not start apps: a program the desktop did not start itself has no
 * app id, so the user's permissions for it would not apply
 * (desktop_spawn_tracked). Apps are started from the app drawer.
 *
 * The serial log gets results, never the name of an app.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../viewhost.h"
#include "app_view.h"
#include "nxbus.h"
#include "nxpath_relay.h"
#include "nxsyscall.h"
#include "store_view.h"

#define DIR_MAX 512
#define SYS_UNLINK_NR 27

static store_model_t g_model;
static nxbus_conn_t g_bus;
static int g_bus_open;

static void st_log(const char *a, const char *b) {
    nx_debug_print("[Store] ");
    nx_debug_print(a);
    nx_debug_print(b);
    nx_debug_print("\n");
}

/* ============ Files (read only) ============ */

static int fs_kind(void *ctx, const char *path) {
    (void)ctx;
    nxrelay_kind_t kind;
    int r = nxrelay_stat(path, &kind, 0);
    if (r == NXRELAY_ERR_NOT_FOUND) return NXINSTALL_KIND_NONE;
    if (r != NXRELAY_OK) return -1;
    return kind == NXRELAY_KIND_FOLDER ? NXINSTALL_KIND_DIR : NXINSTALL_KIND_FILE;
}

static long fs_read(void *ctx, const char *path, uint8_t *buf, uint32_t cap) {
    (void)ctx;
    int fd = nx_open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint32_t got = 0;
    long rc = 0;
    while (rc == 0) {
        uint8_t extra;
        int64_t r = got == cap ? nx_read(fd, &extra, 1) : nx_read(fd, buf + got, cap - got);
        if (r == 0) break;
        if (r < 0 || got == cap) rc = -1;           /* unreadable, or larger than cap */
        else got += (uint32_t)r;
    }
    (void)nx_close(fd);
    return rc < 0 ? -1 : (long)got;
}

static int fs_find(void *ctx, const char *dir, const char *prefix, uint32_t skip, char *name, uint32_t cap) {
    (void)ctx;
    static nx_dirent_t ents[DIR_MAX];
    static uint32_t count;
    /* One listing serves a whole pass, which starts with skip 0 */
    if (skip == 0 && nx_readdir(dir, ents, DIR_MAX, &count) != 0) { count = 0; return -1; }
    if (count > DIR_MAX) count = DIR_MAX;
    for (uint32_t i = 0; i < count; i++) {
        nx_dirent_t *e = &ents[i];
        uint32_t k = 0, n = 0;
        e->name[NX_DIRENT_NAME_MAX] = '\0';
        while (e->name[n]) n++;
        while (prefix[k] && e->name[k] == prefix[k]) k++;
        if (prefix[k] || n >= cap) continue;
        if (skip > 0) { skip--; continue; }
        for (k = 0; k <= n; k++) name[k] = e->name[k];
        return 1;
    }
    return 0;
}

static const nxinstall_fs_t k_fs = { .kind = fs_kind, .read_file = fs_read, .find = fs_find };

/* ============ The rest of the system ============ */

static void *op_alloc(size_t n) { return nx_malloc(n); }
static void op_release(void *p) { nx_mfree(p); }
static uint64_t op_now(void *ctx) { (void)ctx; return nx_gettime(); }
static uint64_t op_rtc(void *ctx) { (void)ctx; return nx_rtc_unix(); }
static void op_remove(void *ctx, const char *path) { (void)ctx; (void)syscall1(SYS_UNLINK_NR, (int64_t)path); }

static int op_invoke(void *ctx, const char *verb, const char *path) {
    (void)ctx;
    for (int again = 0; again < 2; again++) {
        if (!g_bus_open) {
            int r = nxbus_open(&g_bus);
            if (r != 0) { st_log("the desktop's message bus cannot be reached", ""); return r; }
            g_bus_open = 1;
        }
        int r = nxbus_invoke(&g_bus, verb, 0, path);
        if (r != -NXB_EPIPE) {
            st_log(verb, r == (int)NXB_INVOKED_SYSTEM ? ": accepted" : r == -NXB_EAGAIN ? ": later" : ": refused");
            return r;
        }
        nxbus_close(&g_bus);                        /* the connection was old: once more */
        g_bus_open = 0;
    }
    return -NXB_EPIPE;
}

static store_ops_t g_ops = {
    .fs = &k_fs, .alloc = op_alloc, .release = op_release, .now_ms = op_now, .rtc = op_rtc,
    .fetch_start = fetch_start, .fetch_poll = fetch_poll, .fetch_stop = fetch_stop,
    .invoke = op_invoke, .remove_file = op_remove,
};

static const viewhost_app_t k_store = {
    .title     = "Store",
    .width     = 900,
    .height    = 600,
    .resizable = 1,
    .open      = store_view_open,
    .render    = store_view_render,
    .key       = store_view_key,
    .mouse     = store_view_mouse,
    .scroll    = store_view_scroll,
    .close     = store_view_close,
};

/* Entry: RDI = argc, RSI = argv (kernel/src/core/process.c). The kernel
 * enters with RSP 16-byte aligned and no return address, so realign. */
__attribute__((force_align_arg_pointer, noreturn))
void _start(int argc, char **argv) {
    nx_abi_info_t abi;
    int status = 1;
    if (nx_abi_query(&abi) == 0) g_ops.abi = (uint32_t)abi.major << 16 | abi.minor;
    if (store_init(&g_model, &g_ops) != 0) st_log("the store's lists could not be read", "");
    if (g_model.ops) {
        store_view_setup(&g_model);
        status = viewhost_run(&k_store, argc, argv);
        store_close(&g_model);
    }
    if (g_bus_open) nxbus_close(&g_bus);
    nx_exit(status);
    for (;;) __asm__ volatile("pause");
}
