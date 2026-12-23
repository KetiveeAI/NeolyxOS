/*
 * NXBus broker - the desktop's hooks (identity, policy, "open" fallback)
 *
 * Identity: the PID's app id is the program path the shell started for it
 * (desktop_app_id_for_pid); the bus connection holds a claim on that
 * identity until it closes, as a window-server connection does.
 *
 * Policy: the broker's built-in rules first (namespaces, public services,
 * the "sys." table), then the user's App Permissions (nxpolicy):
 *   REGISTER, HANDLE              "Offer a service to other apps"
 *   CONNECT, PUBLISH, INVOKE      "Talk to other apps"
 *   LOOKUP, SUBSCRIBE             built-in rules only (reading, no effect on others)
 * A refusal is recorded by nxpolicy and listed in System Settings.
 *
 * "install": always the desktop's installer (app_install.c), which
 * verifies the package and asks the user. "store-keys", "store-catalogue":
 * always the desktop's store state (store_state.c). No app may HANDLE them.
 *
 * "open" with no handler: the same rules as the window protocol's
 * SHELL_OPEN: the caller must have the focused window and the
 * "Open other apps and files" permission.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxbus_desktop.h"
#include "nxbus_broker.h"
#include "../../include/desktop_shell.h"
#include "../../include/nxpolicy.h"
#include "../nxserver/nxserver.h"
#include "../../include/app_install.h"
#include "../../include/store_state.h"

extern void serial_puts(const char *s);

static int nd_strlen(const char *s, int cap) {
    int n = 0;
    while (n < cap && s[n]) n++;
    return n;
}

static void nd_resolve(nxbus_peer_t *peer, void *ctx) {
    (void)ctx;
    if (!peer) return;
    desktop_app_claim_pid(peer->pid);           /* released in nd_closed */
    const char *id = desktop_app_id_for_pid(peer->pid);
    if (!id) return;
    int n = nd_strlen(id, NXB_APPID_MAX);
    if (n == 0 || n >= NXB_APPID_MAX) {
        serial_puts("[NXBUS] app id too long for the bus; connection not identified\n");
        return;
    }
    for (int i = 0; i < n; i++) peer->app_id[i] = id[i];
    peer->app_id[n] = '\0';
    peer->flags |= NXB_PEER_IDENTIFIED;
}

static void nd_closed(const nxbus_peer_t *peer, void *ctx) {
    (void)ctx;
    if (peer) desktop_app_release_pid(peer->pid);
}

static const char *nd_app_id(const nxbus_peer_t *caller) {
    return (caller->flags & NXB_PEER_IDENTIFIED) ? caller->app_id : 0;
}

static int nd_allow(const nxbus_peer_t *caller, int op, const char *target, void *ctx) {
    (void)ctx;
    if (!caller || !target) return 0;
    if (!nxbus_broker_default_allow(caller, op, target)) return 0;
    if (caller->flags & NXB_PEER_SYSTEM) return 1;
    switch (op) {
    case NXB_OP_REGISTER:
    case NXB_OP_HANDLE:
        return nxpolicy_check(nd_app_id(caller), NXPERM_BUS_SERVICE);
    case NXB_OP_CONNECT:
    case NXB_OP_PUBLISH:
    case NXB_OP_INVOKE:
        return nxpolicy_check(nd_app_id(caller), NXPERM_BUS_TALK);
    case NXB_OP_LOOKUP:
    case NXB_OP_SUBSCRIBE:
        return 1;
    default:
        return 0;
    }
}

static int nd_open_path(const nxbus_peer_t *caller, const char *path, void *ctx) {
    (void)ctx;
    if (!caller || !path) return -NXB_EINVAL;
    if (caller->pid == 0 || nxserver_focused_pid() != caller->pid) {
        serial_puts("[NXBUS] open refused: the caller does not have the focused window\n");
        return -NXB_EPERM;
    }
    if (!nxpolicy_check(nd_app_id(caller), NXPERM_SHELL_OPEN)) {
        serial_puts("[NXBUS] open refused: app policy\n");
        return -NXB_EPERM;
    }
    return desktop_shell_open_path(path) == 0 ? 0 : -NXB_ENOENT;
}

/*
 * The system's verbs. "store-keys" and "store-catalogue" hand over a file of
 * the store (store_state.c); its codes are the broker's.
 *
 * "install": App Permissions ("Talk to other apps") were checked by
 * nd_allow like any INVOKE; the desktop then verifies the package and asks
 * the user (app_install.c). The broker's own error codes are errno values,
 * as app_install_request returns.
 */
static int nd_verb_is(const char *verb, const char *name) {
    while (*verb && *verb == *name) { verb++; name++; }
    return *verb == *name;
}

static int nd_system_verb(const nxbus_peer_t *caller, const char *verb, const char *path, void *ctx) {
    (void)ctx;
    if (!caller || !verb || !path) return -NXB_EINVAL;
    if (nd_verb_is(verb, NXB_VERB_STORE_KEYS)) return store_state_take(STORE_FILE_KEYS, path, nd_app_id(caller));
    if (nd_verb_is(verb, NXB_VERB_STORE_CATALOGUE))
        return store_state_take(STORE_FILE_CATALOGUE, path, nd_app_id(caller));
    if (!nd_verb_is(verb, NXB_VERB_INSTALL)) return -NXB_ENOEXEC;
    int r = app_install_request(path, nd_app_id(caller));
    if (r == 0) return 0;
    if (r == -16) return -NXB_EAGAIN;
    if (r == -2) return -NXB_ENOENT;
    if (r == -1) return -NXB_EPERM;
    return -NXB_EINVAL;
}

int nxbus_desktop_init(void) {
    nxbus_broker_hooks_t hooks;
    hooks.resolve = nd_resolve;
    hooks.allow = nd_allow;
    hooks.open_path = nd_open_path;
    hooks.system_verb = nd_system_verb;
    hooks.closed = nd_closed;
    hooks.ctx = 0;
    int r = nxbus_broker_init(&hooks);
    if (r == 0) nxpolicy_bus_attached(1);
    return r;
}
