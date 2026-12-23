/*
 * NeolyxOS Desktop - what the install dialog says (see app_install_text.h)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "../include/app_install_text.h"

typedef struct {
    char *s;
    int cap;
    int n;
} text_t;

static void put(text_t *t, const char *s) {
    for (int i = 0; s && s[i] && t->n < t->cap - 1; i++) t->s[t->n++] = s[i];
    t->s[t->n] = '\0';
}

static int same(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static uint32_t permission_count(const nxmanifest_t *m) {
    return m->permission_count < NXMANIFEST_MAX_PERMISSIONS ? m->permission_count : NXMANIFEST_MAX_PERMISSIONS;
}

static int has_permission(const nxmanifest_t *m, const char *name) {
    for (uint32_t i = 0; i < permission_count(m); i++) {
        if (same(m->permissions[i], name)) return 1;
    }
    return 0;
}

/* "@label a, b." with the permissions of @m that @old has (@want 1) or does
 * not have (@want 0). Nothing when there are none. Returns how many. */
static int put_permissions(text_t *t, const char *label, const nxmanifest_t *m, const nxmanifest_t *old, int want) {
    int n = 0;
    for (uint32_t i = 0; i < permission_count(m); i++) {
        if ((old && has_permission(old, m->permissions[i])) != want) continue;
        put(t, n++ ? ", " : label);
        put(t, m->permissions[i]);
    }
    if (n) put(t, ". ");
    return n;
}

/* -1, 0, 1 as @m is older than, the same as or newer than @installed */
static int order_of(const nxmanifest_t *m, const nxmanifest_t *installed) {
    int order = 0;
    (void)nxmanifest_version_compare(m->version, installed->version, &order);
    return order;
}

void app_install_title(char *out, int cap, const nxmanifest_t *m, const nxmanifest_t *installed) {
    if (!out || cap <= 0) return;
    out[0] = '\0';
    if (!m) return;
    text_t t = { out, cap, 0 };
    put(&t, !installed ? "Install " : order_of(m, installed) == 0 ? "Reinstall " : "Update ");
    put(&t, m->name);
    put(&t, "?");
}

void app_install_describe(char *out, int cap, const nxmanifest_t *m, const nxmanifest_t *installed,
                          const char *signer, const char *requester) {
    if (!out || cap <= 0) return;
    out[0] = '\0';
    if (!m) return;
    text_t t = { out, cap, 0 };
    if (!installed) {
        put(&t, "Version ");
        put(&t, m->version);
    } else if (order_of(m, installed) == 0) {
        put(&t, "Version ");
        put(&t, m->version);
        put(&t, " is already installed and will be replaced by this copy");
    } else {
        put(&t, "Update from ");
        put(&t, installed->version);
        put(&t, " to ");
        put(&t, m->version);
    }
    put(&t, ", signed by ");
    put(&t, signer && signer[0] ? signer : "?");
    put(&t, ". ");
    if (!installed) {
        if (!put_permissions(&t, "It asks for: ", m, 0, 0)) put(&t, "It asks for no permissions. ");
    } else {
        if (!put_permissions(&t, "New permissions: ", m, installed, 0)) put(&t, "No new permissions. ");
        (void)put_permissions(&t, "It already has: ", m, installed, 1);
    }
    put(&t, "Asked by ");
    put(&t, requester && requester[0] ? requester : "an unidentified app");
    put(&t, " (");
    put(&t, m->bundle_id);
    put(&t, ").");
}

void app_remove_title(char *out, int cap, const nxmanifest_t *m) {
    if (!out || cap <= 0) return;
    out[0] = '\0';
    if (!m) return;
    text_t t = { out, cap, 0 };
    put(&t, "Remove ");
    put(&t, m->name);
    put(&t, "?");
}

void app_remove_describe(char *out, int cap, const nxmanifest_t *m, int withdrawn) {
    if (!out || cap <= 0) return;
    out[0] = '\0';
    if (!m) return;
    text_t t = { out, cap, 0 };
    if (withdrawn) put(&t, "The store has withdrawn this version. ");
    put(&t, "Version ");
    put(&t, m->version);
    put(&t, " will be deleted from this computer, and the permissions you gave it are forgotten. "
            "Files you saved with it stay. (");
    put(&t, m->bundle_id);
    put(&t, ")");
}
