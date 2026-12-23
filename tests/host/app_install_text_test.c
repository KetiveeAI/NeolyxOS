/*
 * Host unit test for the text of the install dialog
 * (desktop/shell/app_install_text.c): an update names both versions and
 * lists the permissions it adds before the ones the app already has, every
 * permission is always in the text, and nothing is written past the buffer.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdio.h>
#include <string.h>
#include "app_install_text.h"

static int checks = 0, failures = 0;
#define CHECK(cond, what) do { \
    checks++; \
    if (!(cond)) { failures++; printf("[INSTALLTEXT] FAIL %s (line %d): %s\n", what, __LINE__, out); } \
} while (0)

static char out[APP_INSTALL_TEXT_MAX];

static nxmanifest_t app(const char *version, int permissions, const char *const *names) {
    nxmanifest_t m;
    memset(&m, 0, sizeof(m));
    strcpy(m.name, "Paint");
    strcpy(m.version, version);
    strcpy(m.bundle_id, "org.neolyx.paint");
    for (int i = 0; i < permissions; i++) strcpy(m.permissions[m.permission_count++], names[i]);
    return m;
}

int main(void) {
    static const char *const old_p[] = { "network", "clipboard" };
    static const char *const new_p[] = { "clipboard", "camera", "network", "microphone" };
    nxmanifest_t old = app("1.2.0", 2, old_p), neu = app("1.3.0", 4, new_p), none = app("1.3.0", 0, 0);

    app_install_title(out, sizeof(out), &neu, NULL);
    CHECK(!strcmp(out, "Install Paint?"), "title of an install");
    app_install_title(out, sizeof(out), &neu, &old);
    CHECK(!strcmp(out, "Update Paint?"), "title of an update");
    app_install_title(out, sizeof(out), &old, &old);
    CHECK(!strcmp(out, "Reinstall Paint?"), "title of the same version");

    app_install_describe(out, sizeof(out), &neu, NULL, "neolyx-release", "/apps/Installer");
    CHECK(!strcmp(out, "Version 1.3.0, signed by neolyx-release. It asks for: clipboard, camera, network, microphone. "
                       "Asked by /apps/Installer (org.neolyx.paint)."), "an install");
    app_install_describe(out, sizeof(out), &neu, &old, "neolyx-release", "/apps/Installer");
    CHECK(!strcmp(out, "Update from 1.2.0 to 1.3.0, signed by neolyx-release. New permissions: camera, microphone. "
                       "It already has: clipboard, network. Asked by /apps/Installer (org.neolyx.paint)."), "an update");
    app_install_describe(out, sizeof(out), &none, &old, "k", "");
    CHECK(!strcmp(out, "Update from 1.2.0 to 1.3.0, signed by k. No new permissions. "
                       "Asked by an unidentified app (org.neolyx.paint)."), "an update that drops permissions");
    app_install_describe(out, sizeof(out), &old, &old, NULL, NULL);
    CHECK(strstr(out, "Version 1.2.0 is already installed and will be replaced by this copy, signed by ?.") == out, "the same version");
    app_install_describe(out, sizeof(out), &none, NULL, "k", "x");
    CHECK(strstr(out, "It asks for no permissions.") != NULL, "no permissions");

    /* Every permission there is fits, with the longest names and versions */
    int total = 0;
    while (nxmanifest_permissions[total]) total++;
    nxmanifest_t big = app("1.0.0", total, nxmanifest_permissions);
    memset(big.name, 'N', sizeof(big.name) - 1);
    memset(big.bundle_id, 'b', sizeof(big.bundle_id) - 1);
    memcpy(big.version, "999999999.999999999.999999999", 30);
    char signer[48], who[64];
    memset(signer, 's', sizeof(signer)); signer[47] = '\0';
    memset(who, 'w', sizeof(who)); who[63] = '\0';
    app_install_describe(out, sizeof(out), &big, &old, signer, who);
    int all = 1;
    for (int i = 0; i < total; i++) all &= strstr(out, nxmanifest_permissions[i]) != NULL;
    CHECK(all && out[strlen(out) - 1] == '.', "the longest text fits");
    big.permission_count = 0xFFFFFFFFu;            /* a damaged count stays inside the array */
    app_install_describe(out, sizeof(out), &big, NULL, signer, who);
    CHECK(strlen(out) < sizeof(out), "a wrong permission count is bounded");

    /* Small buffers: cut, ended, nothing past the end */
    int bounded = 1;
    for (int cap = 0; cap < 200; cap++) {
        char small[202];
        memset(small, 'Z', sizeof(small));
        app_install_describe(small, cap, &neu, &old, "k", "x");
        if (cap && !memchr(small, '\0', (size_t)cap)) bounded = 0;
        for (int i = cap; i < 202; i++) if (small[i] != 'Z') bounded = 0;
    }
    CHECK(bounded, "never writes past the buffer");
    app_install_describe(out, sizeof(out), NULL, NULL, NULL, NULL);
    CHECK(out[0] == '\0', "no manifest: empty text");
    app_install_describe(NULL, 10, &neu, NULL, NULL, NULL);
    app_install_title(NULL, 10, &neu, NULL);

    app_remove_title(out, sizeof(out), &neu);
    CHECK(strncmp(out, "Remove ", 7) == 0 && strstr(out, neu.name) && out[strlen(out) - 1] == '?', "remove title");
    app_remove_describe(out, sizeof(out), &neu, 0);
    CHECK(strstr(out, neu.version) && strstr(out, neu.bundle_id) && strstr(out, "stay") && !strstr(out, "withdrawn"), "what goes and what stays");
    app_remove_describe(out, sizeof(out), &big, 1);
    CHECK(strstr(out, "The store has withdrawn") == out && out[strlen(out) - 1] == ')', "withdrawn comes first, the longest fits");
    for (int cap = 0; cap < 200; cap++) {
        char small[202];
        memset(small, 'Z', sizeof(small));
        app_remove_describe(small, cap, &neu, 1);
        if (cap && !memchr(small, '\0', (size_t)cap)) bounded = 0;
        for (int i = cap; i < 202; i++) if (small[i] != 'Z') bounded = 0;
    }
    CHECK(bounded, "remove text never writes past the buffer");
    app_remove_describe(out, sizeof(out), NULL, 0);
    CHECK(out[0] == '\0', "no manifest: empty text");
    app_remove_title(NULL, 5, &neu);

    printf("[INSTALLTEXT] %d checks, %d failures\nRESULT: %s\n", checks, failures, failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
