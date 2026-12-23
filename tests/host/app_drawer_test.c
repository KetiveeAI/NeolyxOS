/*
 * Host test: what the app drawer lists (desktop/shell/app_drawer.c),
 * against a fake kernel with an /apps and an /Applications of any size.
 *
 * The drawer source is included, and unused sections (drawing) are dropped
 * by the linker, so only the scan, paging and keyboard code is needed.
 *
 *   gcc -std=gnu11 -O1 -ffunction-sections -fdata-sections -Wl,--gc-sections \
 *       -DNX_HOST_PREVIEW -Idesktop/include -Idesktop/shell -Isdk/nxpkg -Ikernel/include/core \
 *       tests/host/app_drawer_test.c sdk/nxpkg/nxmanifest.c sdk/nxpkg/nxpkg.c
 *
 * Checks:
 *   - more than 32 programs in /apps are all listed, with their paths, and
 *     so are the built-in apps after them;
 *   - more than 32 entries in /Applications: the last bundle is listed;
 *   - the keyboard reaches and launches the last app, on the last page, and
 *     every page of a full drawer has a page dot;
 *   - a folder that exactly fits the scan gives no warning, one more does;
 *   - a full drawer stops at MAX_APPS and says so.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../desktop/shell/app_drawer.c"

static int g_checks, g_failed;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_failed++; \
    printf("FAIL line %d: %s: ", __LINE__, #c); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- Fake kernel ---- */

static int g_programs;      /* /apps/prog000 ... */
static int g_bundles;       /* /Applications: folders without a manifest ... */
static int g_last_bundle;   /* ... and, when set, a valid Last.app after them */
static char g_log[1 << 16];
static size_t g_log_len;
static char g_launched[256];
static size_t g_manifest_pos;

static const char MANIFEST[] =
    "{\"name\": \"Last\", \"version\": \"1.0.0\", \"bundle_id\": \"com.test.last\", "
    "\"category\": \"Games\", \"binary\": \"bin/last\", \"permissions\": []}";

void serial_puts(const char *s) {
    size_t n = strlen(s);
    if (g_log_len + n < sizeof(g_log)) { memcpy(g_log + g_log_len, s, n + 1); g_log_len += n; }
}

void *nx_malloc(size_t n) { return malloc(n); }
void nx_mfree(void *p) { free(p); }
/* The remove dialog (app_install.c): what the drawer asked for */
static int g_remove_calls;
static char g_remove_bundle[160], g_remove_program[160];
int app_remove_request(const char *bundle, const char *program) {
    g_remove_calls++;
    snprintf(g_remove_bundle, sizeof(g_remove_bundle), "%s", bundle);
    snprintf(g_remove_program, sizeof(g_remove_program), "%s", program);
    return 0;
}

int desktop_spawn_tracked(const char *path, char *const argv[], int disk_app) {
    (void)argv; (void)disk_app;
    snprintf(g_launched, sizeof(g_launched), "%s", path);
    return 7;
}
void nxevent_publish_app(nx_event_type_t type, uint32_t app_id, const char *name, const char *path) {
    (void)type; (void)app_id; (void)path;
    snprintf(g_launched, sizeof(g_launched), "%s", name);
}
nxc_status_t nxc_surface_wrap(nxc_surface_t *s, uint32_t *px, int32_t w, int32_t h, int32_t stride, uint32_t opaque) {
    (void)s; (void)px; (void)w; (void)h; (void)stride; (void)opaque;
    return NXC_OK;
}

/* Like FAT: "." and ".." first, then at most max entries in all */
int64_t nx_host_syscall4(int64_t num, int64_t a1, int64_t a2, int64_t a3, int64_t a4) {
    if (num != SYS_READDIR) return -1;
    const char *path = (const char *)a1;
    nx_dirent_t *out = (nx_dirent_t *)a2;
    int apps = strcmp(path, "/apps") == 0;
    int total = 2 + (apps ? g_programs : g_bundles + g_last_bundle);
    uint32_t n = 0;
    for (int i = 0; i < total && (int64_t)n < a3; i++, n++) {
        nx_dirent_t *e = &out[n];
        memset(e, 0, sizeof(*e));
        e->type = apps && i >= 2 ? NX_DIRENT_FILE : NX_DIRENT_DIR;
        if (i < 2) strcpy(e->name, i ? ".." : ".");
        else if (apps) snprintf(e->name, sizeof(e->name), "prog%03d", i - 2);
        else if (i - 2 < g_bundles) snprintf(e->name, sizeof(e->name), "Broken%03d.app", i - 2);
        else strcpy(e->name, "Last.app");
    }
    *(uint32_t *)a4 = n;
    return 0;
}

int64_t nx_host_syscall(int64_t num, int64_t a1, int64_t a2, int64_t a3) {
    if (num == SYS_OPEN) {
        const char *p = (const char *)a1;
        g_manifest_pos = 0;
        if (!strcmp(p, "/Applications/Last.app/manifest.npa")) return 3;
        if (!strcmp(p, "/Applications/Last.app/bin/last")) return 4;
        return -2;
    }
    if (num == SYS_READ && a1 == 3) {
        size_t left = sizeof(MANIFEST) - 1 - g_manifest_pos;
        size_t n = (size_t)a3 < left ? (size_t)a3 : left;
        memcpy((void *)a2, MANIFEST + g_manifest_pos, n);
        g_manifest_pos += n;
        return (int64_t)n;
    }
    return num == SYS_CLOSE ? 0 : -1;
}

/* ---- Helpers ---- */

static void start(int programs, int bundles, int last) {
    g_programs = programs; g_bundles = bundles; g_last_bundle = last;
    g_log_len = 0; g_log[0] = '\0'; g_launched[0] = '\0';
    app_drawer_init(1280, 800);
}

static const app_entry_t *find(const char *name) {
    for (uint32_t i = 0; i < g_drawer.app_count; i++)
        if (!strcmp(g_drawer.apps[i].name, name)) return &g_drawer.apps[i];
    return NULL;
}

static int logged(const char *s) { return strstr(g_log, s) != NULL; }

int main(void) {
    const int builtin = (int)(sizeof(builtin_apps) / sizeof(builtin_apps[0])) - 1;
    char name[32], path[64];

    /* 50 programs: all listed, then the built-in apps, nothing cut */
    start(50, 0, 0);
    CHECK((int)g_drawer.app_count == 50 + builtin, "%u", g_drawer.app_count);
    for (int i = 0; i < 50; i++) {
        snprintf(name, sizeof(name), "prog%03d", i);
        snprintf(path, sizeof(path), "/apps/%s", name);
        const app_entry_t *a = find(name);
        CHECK(a && !strcmp(a->exec_path, path), "%s", name);
    }
    CHECK(find("Settings") != NULL, "built-in app missing");
    CHECK(!logged("warning"), "see the log");

    /* The keyboard walks to the last program and starts it */
    app_drawer_open();
    for (int i = 0; i < 50; i++) app_drawer_handle_key(0x4D, 1);
    CHECK(g_drawer.selected_index == 49 && g_drawer.current_page == 2, "%d page %u",
          g_drawer.selected_index, g_drawer.current_page);
    app_drawer_handle_key(0x1C, 1);
    CHECK(!strcmp(g_launched, "/apps/prog049"), "%s", g_launched);

    /* A valid bundle behind 60 other folders */
    start(5, 60, 1);
    const app_entry_t *b = find("Last");
    CHECK(b && b->bundle && !strcmp(b->exec_path, "/Applications/Last.app/bin/last"), "see the log");

    /* Only an installed app can be removed: Delete, and a right click */
    app_drawer_open();
    app_drawer_handle_key(0x53, 1);
    int last = (int)g_drawer.filtered_count - 1;
    for (int i = 0; i <= last; i++) {
        g_drawer.selected_index = i;
        if (!g_drawer.filtered[i]->bundle) app_drawer_handle_key(0x53, 1);
    }
    CHECK(g_remove_calls == 0, "%d requests for system apps", g_remove_calls);
    int at = -1;
    for (int i = 0; i <= last; i++) if (g_drawer.filtered[i]->bundle) at = i;
    g_drawer.selected_index = at;
    app_drawer_handle_key(0x53, 0);
    CHECK(at >= 0 && g_remove_calls == 0, "a key release asks");
    app_drawer_handle_key(0x53, 1);
    CHECK(g_remove_calls == 1 && !strcmp(g_remove_bundle, "/Applications/Last.app") &&
          !strcmp(g_remove_program, "/Applications/Last.app/bin/last"), "%s %s", g_remove_bundle, g_remove_program);
    int per_page = APP_DRAWER_COLS * APP_DRAWER_ROWS;
    for (int i = 0; i <= last; i++) {
        g_drawer.current_page = (uint32_t)(i / per_page);
        int32_t cx = (int32_t)g_drawer.grid_x + (i % per_page % APP_DRAWER_COLS) * (APP_DRAWER_ICON_SIZE + APP_DRAWER_ICON_GAP) + 5;
        int32_t cy = (int32_t)g_drawer.grid_y + (i % per_page / APP_DRAWER_COLS) *
                     (APP_DRAWER_ICON_SIZE + APP_DRAWER_LABEL_HEIGHT + APP_DRAWER_ICON_GAP) + 5;
        g_remove_calls = 0;
        g_launched[0] = '\0';
        app_drawer_handle_mouse(cx, cy, 0x02);
        CHECK(g_remove_calls == (i == at) && !g_launched[0] && app_drawer_is_open(), "right click on %s", g_drawer.filtered[i]->name);
    }

    /* The scan limit counts "." and "..": exactly full is not truncated */
    start(1, APP_SCAN_MAX - 2, 0);
    CHECK(!logged("more entries than"), "false warning");
    start(1, APP_SCAN_MAX - 1, 0);
    CHECK(logged("/Applications has more entries than"), "no warning");

    /* A full drawer: stops at MAX_APPS, says so, every page has a dot */
    start(MAX_APPS + 10, 0, 1);
    CHECK(g_drawer.app_count == MAX_APPS, "%u", g_drawer.app_count);
    CHECK(logged("the drawer is full; not listed from /apps/prog"), "no warning");
    CHECK(g_drawer.total_pages <= APP_DRAWER_PAGE_DOTS, "%u pages", g_drawer.total_pages);

    printf("%d checks, %d failed\nRESULT: %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
