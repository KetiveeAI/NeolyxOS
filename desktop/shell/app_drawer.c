/*
 * NeolyxOS App Drawer Implementation
 * 
 * Android-style app drawer/launcher showing all installed applications
 * in a grid view. Opens with NX key press.
 * 
 * Copyright (c) 2025 KetiveeAI
 */

#include "../include/app_drawer.h"
#include "../include/nxui.h"
#include "../include/nxevent.h"
#include "../include/desktop_shell.h"
#include "../include/app_install.h"
#include <string.h>
#include "../include/nxsyscall.h"
#include "../include/nxicons.h"
#include "nxmanifest.h"

extern void serial_puts(const char *s);

/* ============ External Desktop Functions ============ */

extern void desktop_fill_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color);
extern void desktop_draw_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color);
extern void desktop_draw_text(int32_t x, int32_t y, const char *text, uint32_t color);
extern void fill_rounded_rect(int32_t x, int32_t y, uint32_t w, uint32_t h, int32_t r, uint32_t color);
extern void fill_circle(int32_t cx, int32_t cy, int32_t r, uint32_t color);
extern void fill_rect_alpha(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t color);

/* ============ Static State ============ */

static app_drawer_state_t g_drawer;
static uint32_t g_screen_width;
static uint32_t g_screen_height;

/* Animation constants */
#define ANIMATION_DURATION_MS   250
#define DRAWER_MARGIN           40

/* ============ String Helpers ============ */

static int drawer_strlen(const char *s) {
    int len = 0;
    while (s && s[len]) len++;
    return len;
}

static void drawer_strcpy(char *dst, const char *src, int max) {
    int i = 0;
    while (src && src[i] && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

/* 1 when a program file name names a built-in app: the same letters, case
 * and spaces ignored ("TaskManager" is "Task Manager"; image paths have no
 * spaces). */
static int drawer_same_app(const char *file, const char *app) {
    for (;;) {
        while (*file == ' ') file++;
        while (*app == ' ') app++;
        char ca = (*file >= 'A' && *file <= 'Z') ? (char)(*file + 32) : *file;
        char cb = (*app >= 'A' && *app <= 'Z') ? (char)(*app + 32) : *app;
        if (ca != cb) return 0;
        if (!ca) return 1;
        file++; app++;
    }
}

static int drawer_strstr(const char *haystack, const char *needle) {
    if (!needle[0]) return 1;
    for (int i = 0; haystack[i]; i++) {
        int j;
        for (j = 0; needle[j]; j++) {
            char h = (haystack[i+j] >= 'A' && haystack[i+j] <= 'Z') ? haystack[i+j] + 32 : haystack[i+j];
            char n = (needle[j] >= 'A' && needle[j] <= 'Z') ? needle[j] + 32 : needle[j];
            if (h != n) break;
        }
        if (!needle[j]) return 1;
    }
    return 0;
}

/* ============ App Discovery ============ */

/* Built-in apps - these are registered automatically */
static const struct {
    const char *name;
    const char *path;
    app_category_t category;
} builtin_apps[] = {
    { "Settings",       "/Applications/Settings.app",       APP_CAT_SYSTEM },
    { "Path",           "/Applications/Path.app",           APP_CAT_SYSTEM },
    { "Shell",          "/Applications/Shell.app",          APP_CAT_SYSTEM },
    { "Notes",          "/Applications/Notes.app",          APP_CAT_PRODUCTIVITY },
    { "Task Manager",   "/Applications/TaskManager.app",    APP_CAT_SYSTEM },
    { "FontManager",    "/Applications/FontManager.app",    APP_CAT_SYSTEM },
    { "Calculator",     "/Applications/Calculator.app",     APP_CAT_UTILITIES },
    { "Calendar",       "/Applications/Calendar.app",       APP_CAT_UTILITIES },
    { "Clock",          "/Applications/Clock.app",          APP_CAT_UTILITIES },
    { "RoleCut",        "/Applications/RoleCut.app",        APP_CAT_MEDIA },
    { "Rivee",          "/Applications/Rivee.app",          APP_CAT_MEDIA },
    { "ReoLab",         "/Applications/reolab.app",         APP_CAT_DEVELOPMENT },
    { NULL, NULL, 0 }
};

/* Every page of a full drawer has a dot, so the pointer can reach it */
_Static_assert(MAX_APPS <= APP_DRAWER_COLS * APP_DRAWER_ROWS * APP_DRAWER_PAGE_DOTS,
               "MAX_APPS needs more page dots than the drawer draws");

/* Folder listing shared by the two scans, which run one after the other.
 * One entry more than is used, to tell a full folder from a longer one. */
static nx_dirent_t g_scan[APP_SCAN_MAX + 1];

/* List @dir into g_scan. Returns the number of entries to use (at most
 * APP_SCAN_MAX; a longer folder is logged), or -1 when it cannot be read. */
static int drawer_list_dir(const char *dir) {
    uint32_t count = 0;
    if (nx_readdir(dir, g_scan, APP_SCAN_MAX + 1, &count) != 0) return -1;
    if (count > APP_SCAN_MAX) {
        serial_puts("[DRAWER] warning: ");
        serial_puts(dir);
        serial_puts(" has more entries than the drawer reads; some apps are not listed\n");
        count = APP_SCAN_MAX;
    }
    return (int)count;
}

static void drawer_log_full(const char *path) {
    serial_puts("[DRAWER] warning: the drawer is full; not listed from ");
    serial_puts(path);
    serial_puts(" on\n");
}

int app_drawer_init(uint32_t screen_width, uint32_t screen_height) {
    memset(&g_drawer, 0, sizeof(app_drawer_state_t));
    
    g_screen_width = screen_width;
    g_screen_height = screen_height;
    
    /* Calculate drawer dimensions */
    g_drawer.drawer_width = screen_width - (DRAWER_MARGIN * 2);
    g_drawer.drawer_height = screen_height - (DRAWER_MARGIN * 2) - (MENUBAR_HEIGHT + DOCK_HEIGHT);
    g_drawer.drawer_x = DRAWER_MARGIN;
    g_drawer.drawer_y = MENUBAR_HEIGHT + DRAWER_MARGIN;
    
    /* Grid position inside drawer */
    g_drawer.grid_x = g_drawer.drawer_x + 40;
    g_drawer.grid_y = g_drawer.drawer_y + APP_DRAWER_SEARCH_HEIGHT + 60;
    
    g_drawer.selected_index = -1;
    g_drawer.hover_index = -1;
    g_drawer.current_category = APP_CAT_ALL;
    
    /* Register built-in apps */
    app_drawer_scan_apps();
    
    return 0;
}

/*
 * List programs installed on disk (APP_DISK_DIR) and register each one with
 * an executable path, so launching it starts a real process. Returns the
 * number registered (0 when the directory is missing or empty).
 */
static int app_drawer_scan_disk_apps(void) {
    int count = drawer_list_dir(APP_DISK_DIR);
    if (count < 0) {
        serial_puts("[DRAWER] No " APP_DISK_DIR " directory on disk\n");
        return 0;
    }
    
    int added = 0;
    for (int i = 0; i < count; i++) {
        nx_dirent_t *e = &g_scan[i];
        e->name[NX_DIRENT_NAME_MAX] = '\0';
        if (e->type != NX_DIRENT_FILE || e->name[0] == '\0' || e->name[0] == '.') continue;
        
        /* exec path = APP_DISK_DIR "/" name, bounded */
        char exec_path[APP_PATH_MAX];
        int n = 0;
        const char *dir = APP_DISK_DIR;
        while (*dir && n < APP_PATH_MAX - 1) exec_path[n++] = *dir++;
        if (n < APP_PATH_MAX - 1) exec_path[n++] = '/';
        const char *nm = e->name;
        while (*nm && n < APP_PATH_MAX - 1) exec_path[n++] = *nm++;
        if (*nm) continue;  /* Name too long for an app path: skip */
        exec_path[n] = '\0';
        
        if (app_drawer_register_app(e->name, exec_path, NULL, APP_CAT_UTILITIES) != 0) {
            drawer_log_full(exec_path);
            break;
        }
        drawer_strcpy(g_drawer.apps[g_drawer.app_count - 1].exec_path, exec_path, APP_PATH_MAX);
        added++;
        
        serial_puts("[DRAWER] Found program ");
        serial_puts(exec_path);
        serial_puts("\n");
    }
    return added;
}

/* ============ Installed bundles (/Applications/Name.app) ============ */

/*
 * Bundle icons: the bundle's own 128x128 NXIB file (as rendered by
 * tools/build_bundle_icons.py), converted once to a premultiplied surface.
 * A bundle without a readable NXIB icon gets the generic app icon, never
 * a system app's icon chosen by name, so an installed app cannot dress up
 * as a built-in one.
 */
#define BUNDLE_ICON_DIM   128u
#define BUNDLE_ICON_BYTES (10u + BUNDLE_ICON_DIM * BUNDLE_ICON_DIM * 4u)
static nxc_surface_t g_bundle_icons[APP_BUNDLE_ICONS_MAX];
static int g_bundle_icon_count = 0;

static void bundle_icons_free(void) {
    for (int i = 0; i < g_bundle_icon_count; i++) {
        if (g_bundle_icons[i].pixels) nx_mfree(g_bundle_icons[i].pixels);
        g_bundle_icons[i].pixels = 0;
    }
    g_bundle_icon_count = 0;
}

/* Read up to cap bytes of a file; returns the size, or -1 (also when larger) */
static int64_t drawer_read_file(const char *path, uint8_t *buf, uint32_t cap) {
    int fd = nx_open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint32_t got = 0;
    int64_t rc = 0;
    for (;;) {
        if (got == cap) {
            uint8_t extra;
            if (nx_read(fd, &extra, 1) != 0) rc = -1;
            break;
        }
        int64_t r = nx_read(fd, buf + got, cap - got);
        if (r < 0) { rc = -1; break; }
        if (r == 0) break;
        got += (uint32_t)r;
    }
    nx_close(fd);
    return rc < 0 ? -1 : (int64_t)got;
}

/* Load @path as a bundle icon; returns its slot or -1 */
static int bundle_icon_load(const char *path) {
    if (g_bundle_icon_count >= APP_BUNDLE_ICONS_MAX) return -1;
    uint8_t *raw = (uint8_t *)nx_malloc(BUNDLE_ICON_BYTES);
    if (!raw) return -1;
    int64_t n = drawer_read_file(path, raw, BUNDLE_ICON_BYTES);
    int ok = n == (int64_t)BUNDLE_ICON_BYTES &&
             raw[0] == 'N' && raw[1] == 'X' && raw[2] == 'I' && raw[3] == 'B' && raw[4] == 1 &&
             (raw[5] | (raw[6] << 8)) == (int)BUNDLE_ICON_DIM &&
             (raw[7] | (raw[8] << 8)) == (int)BUNDLE_ICON_DIM && raw[9] == 0;
    uint32_t *px = ok ? (uint32_t *)nx_malloc(BUNDLE_ICON_DIM * BUNDLE_ICON_DIM * 4u) : 0;
    if (!px) {
        nx_mfree(raw);
        return -1;
    }
    const uint8_t *s = raw + 10;
    for (uint32_t i = 0; i < BUNDLE_ICON_DIM * BUNDLE_ICON_DIM; i++, s += 4) {
        uint32_t a = s[3];
        uint32_t r = (s[0] * a + 127) / 255, g = (s[1] * a + 127) / 255, b = (s[2] * a + 127) / 255;
        px[i] = (a << 24) | (r << 16) | (g << 8) | b;
    }
    nx_mfree(raw);
    int slot = g_bundle_icon_count;
    if (nxc_surface_wrap(&g_bundle_icons[slot], px, (int32_t)BUNDLE_ICON_DIM, (int32_t)BUNDLE_ICON_DIM,
                         (int32_t)BUNDLE_ICON_DIM, 0) != NXC_OK) {
        nx_mfree(px);
        return -1;
    }
    g_bundle_icon_count++;
    return slot;
}

/* 1 when a and b are the same text, ASCII case ignored (manifest categories) */
static int drawer_eq_ci(const char *a, const char *b) {
    if (!a || !b) return 0;
    for (;; a++, b++) {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) return 0;
        if (!ca) return 1;
    }
}

static app_category_t drawer_category(const char *c) {
    if (drawer_eq_ci(c, "System")) return APP_CAT_SYSTEM;
    if (drawer_eq_ci(c, "Productivity")) return APP_CAT_PRODUCTIVITY;
    if (drawer_eq_ci(c, "Media") || drawer_eq_ci(c, "Graphics")) return APP_CAT_MEDIA;
    if (drawer_eq_ci(c, "Development")) return APP_CAT_DEVELOPMENT;
    if (drawer_eq_ci(c, "Games")) return APP_CAT_GAMES;
    return APP_CAT_UTILITIES;
}

/* dst = a + b + c, bounded; returns 0 or -1 when it does not fit */
static int drawer_join3(char *dst, int cap, const char *a, const char *b, const char *c) {
    int n = 0;
    const char *parts[3] = { a, b, c };
    for (int k = 0; k < 3; k++) {
        for (const char *p = parts[k]; p && *p; p++) {
            if (n >= cap - 1) { dst[0] = '\0'; return -1; }
            dst[n++] = *p;
        }
    }
    dst[n] = '\0';
    return 0;
}

/*
 * List installed bundles: every APP_BUNDLE_DIR/<Name>.app folder whose
 * manifest.npa passes the SDK checker (sdk/nxpkg/nxmanifest.c), whose
 * folder name is the manifest name, and whose program exists. The
 * installer (app_install.c) only puts verified, signed packages there and
 * /Applications is writable by system processes only, so the program path
 * names the code that runs (it is the app id, as /apps paths are).
 * Staging folders of an install (".staging-...", ".previous-...") are
 * hidden and skipped. Returns the number registered.
 */
static int app_drawer_scan_bundles(void) {
    static char manifest[NXPKG_MAX_MANIFEST];
    static nxmanifest_t m;
    bundle_icons_free();
    int count = drawer_list_dir(APP_BUNDLE_DIR);
    if (count < 0) {
        serial_puts("[DRAWER] No " APP_BUNDLE_DIR " directory on disk\n");
        return 0;
    }
    int added = 0;
    for (int i = 0; i < count; i++) {
        nx_dirent_t *e = &g_scan[i];
        e->name[NX_DIRENT_NAME_MAX] = '\0';
        int len = drawer_strlen(e->name);
        if (e->type != NX_DIRENT_DIR || len < 5 || e->name[0] == '.' ||
            !drawer_eq_ci(e->name + len - 4, ".app")) continue;

        char bundle[APP_PATH_MAX], mpath[APP_PATH_MAX], exec_path[APP_PATH_MAX];
        if (drawer_join3(bundle, APP_PATH_MAX, APP_BUNDLE_DIR, "/", e->name) != 0 ||
            drawer_join3(mpath, APP_PATH_MAX, bundle, "/", "manifest.npa") != 0) {
            serial_puts("[DRAWER] bundle path too long, skipped\n");
            continue;
        }
        int64_t n = drawer_read_file(mpath, (uint8_t *)manifest, sizeof(manifest));
        char why[NXMANIFEST_ERROR_MAX];
        if (n <= 0 || nxmanifest_parse(manifest, (size_t)n, &m, why) != NXMANIFEST_OK) {
            serial_puts("[DRAWER] ");
            serial_puts(bundle);
            serial_puts(": no valid manifest, skipped\n");
            continue;
        }
        /* The folder must be "<manifest name>.app" */
        char want[NXMANIFEST_NAME_MAX + 8];
        if (drawer_join3(want, (int)sizeof(want), m.name, ".app", "") != 0 || !drawer_eq_ci(want, e->name)) {
            serial_puts("[DRAWER] ");
            serial_puts(bundle);
            serial_puts(": folder name differs from the manifest name, skipped\n");
            continue;
        }
        if (drawer_join3(exec_path, APP_PATH_MAX, bundle, "/", m.binary) != 0) {
            serial_puts("[DRAWER] program path too long, skipped\n");
            continue;
        }
        int fd = nx_open(exec_path, O_RDONLY);
        if (fd < 0) {
            serial_puts("[DRAWER] ");
            serial_puts(exec_path);
            serial_puts(": program missing, skipped\n");
            continue;
        }
        nx_close(fd);
        if (app_drawer_register_app(m.name, bundle, NULL, drawer_category(m.category)) != 0) {
            drawer_log_full(bundle);
            break;
        }
        app_entry_t *app = &g_drawer.apps[g_drawer.app_count - 1];
        drawer_strcpy(app->exec_path, exec_path, APP_PATH_MAX);
        app->bundle = 1;
        if (m.icon[0]) {
            char ipath[APP_PATH_MAX];
            if (drawer_join3(ipath, APP_PATH_MAX, bundle, "/", m.icon) == 0) {
                drawer_strcpy(app->icon_path, ipath, APP_PATH_MAX);
                app->bundle_icon = (int8_t)bundle_icon_load(ipath);
            }
        }
        added++;
        serial_puts("[DRAWER] Found installed app ");
        serial_puts(bundle);
        serial_puts("\n");
    }
    return added;
}

int app_drawer_scan_apps(void) {
    g_drawer.app_count = 0;
    
    /* Programs on disk first: they are the ones that launch as processes */
    app_drawer_scan_disk_apps();
    
    /* Register built-in apps. One that is installed as a program (found
     * above) is listed once. Its launch goes through the shell like the
     * dock's (desktop_on_app_launched), which starts the program or focuses
     * its open window, so the drawer never starts a second copy. */
    uint32_t disk_count = g_drawer.app_count;
    for (int i = 0; builtin_apps[i].name; i++) {
        int installed = 0;
        for (uint32_t d = 0; d < disk_count; d++) {
            if (drawer_same_app(g_drawer.apps[d].name, builtin_apps[i].name)) {
                g_drawer.apps[d].exec_path[0] = '\0';
                drawer_strcpy(g_drawer.apps[d].name, builtin_apps[i].name, sizeof(g_drawer.apps[d].name));
                g_drawer.apps[d].category = builtin_apps[i].category;
                drawer_strcpy(g_drawer.apps[d].path, builtin_apps[i].path, APP_PATH_MAX);
                installed = 1;
                break;
            }
        }
        if (installed) continue;
        if (app_drawer_register_app(
                builtin_apps[i].name,
                builtin_apps[i].path,
                NULL,  /* Will use default icon based on path */
                builtin_apps[i].category) != 0) {
            drawer_log_full(builtin_apps[i].path);
            break;
        }
    }
    
    /* Installed bundles last: a bundle never replaces a system app's
     * entry, even under the same name */
    app_drawer_scan_bundles();

    /* Update filtered list */
    app_drawer_set_category(g_drawer.current_category);
    
    return g_drawer.app_count;
}

int app_drawer_register_app(const char *name, const char *path, 
                            const char *icon_path, app_category_t category) {
    if (g_drawer.app_count >= MAX_APPS) {
        return -1;
    }
    
    app_entry_t *app = &g_drawer.apps[g_drawer.app_count];
    drawer_strcpy(app->name, name, APP_NAME_MAX);
    drawer_strcpy(app->path, path, APP_PATH_MAX);
    
    if (icon_path) {
        drawer_strcpy(app->icon_path, icon_path, APP_PATH_MAX);
    } else {
        /* Build icon path from app path */
        drawer_strcpy(app->icon_path, path, APP_PATH_MAX - 20);
        /* Append /resources/icon.nxi */
    }
    
    app->exec_path[0] = '\0';
    app->bundle_icon = -1;
    app->bundle = 0;
    app->category = category;
    app->visible = 1;
    app->pinned = 0;
    app->recent = 0;
    
    g_drawer.app_count++;
    return 0;
}

/* ============ Filtering ============ */

static void update_filtered_list(void) {
    g_drawer.filtered_count = 0;
    
    for (uint32_t i = 0; i < g_drawer.app_count; i++) {
        app_entry_t *app = &g_drawer.apps[i];
        
        /* Category filter */
        if (g_drawer.current_category != APP_CAT_ALL && 
            app->category != g_drawer.current_category) {
            continue;
        }
        
        /* Search filter */
        if (g_drawer.search_query[0] && !drawer_strstr(app->name, g_drawer.search_query)) {
            continue;
        }
        
        g_drawer.filtered[g_drawer.filtered_count++] = app;
    }
    
    /* Calculate pages */
    uint32_t apps_per_page = APP_DRAWER_COLS * APP_DRAWER_ROWS;
    g_drawer.total_pages = (g_drawer.filtered_count + apps_per_page - 1) / apps_per_page;
    if (g_drawer.total_pages == 0) g_drawer.total_pages = 1;
    if (g_drawer.current_page >= g_drawer.total_pages) {
        g_drawer.current_page = g_drawer.total_pages - 1;
    }
}

void app_drawer_set_category(app_category_t category) {
    g_drawer.current_category = category;
    g_drawer.current_page = 0;
    update_filtered_list();
}

void app_drawer_search(const char *query) {
    drawer_strcpy(g_drawer.search_query, query, 64);
    g_drawer.current_page = 0;
    update_filtered_list();
}

/* ============ Animation ============ */

/* Direction of the running animation: 1 = closing, 0 = opening */
static int g_drawer_closing = 0;

void app_drawer_open(void) {
    g_drawer_closing = 0;
    if (!g_drawer.visible) {
        g_drawer.visible = 1;
        g_drawer.animating = 1;
        g_drawer.animation_progress = 0.0f;
    }
}

void app_drawer_close(void) {
    if (g_drawer.visible) {
        g_drawer.animating = 1;
        g_drawer_closing = 1;
        /* Animation will set visible=0 when done */
    }
}

void app_drawer_toggle(void) {
    if (g_drawer.visible && !g_drawer.animating) {
        app_drawer_close();
    } else if (!g_drawer.visible) {
        app_drawer_open();
    }
}

int app_drawer_is_open(void) {
    return g_drawer.visible;
}

void app_drawer_update(uint32_t delta_ms) {
    if (!g_drawer.animating) return;
    
    float delta = (float)delta_ms / (float)ANIMATION_DURATION_MS;
    
    if (g_drawer.visible && !g_drawer_closing) {
        /* Opening animation */
        g_drawer.animation_progress += delta;
        if (g_drawer.animation_progress >= 1.0f) {
            g_drawer.animation_progress = 1.0f;
            g_drawer.animating = 0;
        }
    } else if (g_drawer.visible && g_drawer_closing) {
        /* Closing animation */
        g_drawer.animation_progress -= delta;
        if (g_drawer.animation_progress <= 0.0f) {
            g_drawer.animation_progress = 0.0f;
            g_drawer.visible = 0;
            g_drawer.animating = 0;
        }
    }
}

/* ============ Rendering ============ */

/* Draw an app icon with label */
static void render_app_icon(app_entry_t *app, int32_t x, int32_t y, int selected, int hovered) {
    uint32_t bg_color = 0x40404060;    /* Default */
    
    if (selected) {
        bg_color = 0x80007AFF;          /* Blue selection */
    } else if (hovered) {
        bg_color = 0x60606080;          /* Hover highlight */
    }
    
    /* Icon background (rounded square) */
    fill_rounded_rect(x, y, APP_DRAWER_ICON_SIZE, APP_DRAWER_ICON_SIZE, 12, bg_color);
    
    /* Draw first letter as placeholder icon */
    char initial[2] = { app->name[0], '\0' };
    int32_t text_x = x + (APP_DRAWER_ICON_SIZE / 2) - 4;
    int32_t text_y = y + (APP_DRAWER_ICON_SIZE / 2) - 4;
    
    /* Large letter in center */
    uint32_t icon_color = 0xFFFFFFFF;
    
    /* Color based on category */
    switch (app->category) {
        case APP_CAT_SYSTEM:      icon_color = 0xFF007AFF; break;  /* Blue */
        case APP_CAT_PRODUCTIVITY: icon_color = 0xFF34C759; break; /* Green */
        case APP_CAT_MEDIA:       icon_color = 0xFFFF9500; break;  /* Orange */
        case APP_CAT_UTILITIES:   icon_color = 0xFF5856D6; break;  /* Purple */
        case APP_CAT_DEVELOPMENT: icon_color = 0xFFFF2D55; break;  /* Pink */
        case APP_CAT_GAMES:       icon_color = 0xFF00D4AA; break;  /* Teal */
        default:                  icon_color = 0xFF8E8E93; break;  /* Gray */
    }
    
    /* Draw colored circle with initial */
    fill_circle(x + APP_DRAWER_ICON_SIZE/2, y + APP_DRAWER_ICON_SIZE/2, 
                APP_DRAWER_ICON_SIZE/2 - 4, icon_color);
    desktop_draw_text(text_x, text_y, initial, 0xFFFFFFFF);
    
    /* App name below icon (truncated) */
    char display_name[12];
    int name_len = drawer_strlen(app->name);
    if (name_len > 10) {
        for (int i = 0; i < 8; i++) display_name[i] = app->name[i];
        display_name[8] = '.';
        display_name[9] = '.';
        display_name[10] = '\0';
    } else {
        drawer_strcpy(display_name, app->name, 12);
    }
    
    int32_t label_x = x + (APP_DRAWER_ICON_SIZE / 2) - (drawer_strlen(display_name) * 4);
    desktop_draw_text(label_x, y + APP_DRAWER_ICON_SIZE + 4, display_name, 0xFFCCCCCC);
}

/* Render category tabs at top */
static void render_category_tabs(void) {
    int32_t tab_x = g_drawer.drawer_x + 40;
    int32_t tab_y = g_drawer.drawer_y + APP_DRAWER_SEARCH_HEIGHT + 16;
    
    for (int i = 0; i < APP_CAT_COUNT; i++) {
        int text_len = drawer_strlen(APP_CAT_NAMES[i]);
        int tab_width = text_len * 8 + 16;
        
        uint32_t tab_bg = 0x40404060;
        uint32_t tab_text = 0xFFAAAAAA;
        
        if (i == (int)g_drawer.current_category) {
            tab_bg = 0x80007AFF;     /* Blue active */
            tab_text = 0xFFFFFFFF;
        }
        
        fill_rounded_rect(tab_x, tab_y, tab_width, 24, 12, tab_bg);
        desktop_draw_text(tab_x + 8, tab_y + 6, APP_CAT_NAMES[i], tab_text);
        
        tab_x += tab_width + 8;
    }
}

/* Render page dots at bottom */
static void render_page_dots(void) {
    if (g_drawer.total_pages <= 1) return;
    
    int32_t dots_y = g_drawer.drawer_y + g_drawer.drawer_height - 30;
    int32_t total_width = g_drawer.total_pages * 16;
    int32_t dots_x = g_drawer.drawer_x + (g_drawer.drawer_width - total_width) / 2;
    
    for (uint32_t i = 0; i < g_drawer.total_pages && i < APP_DRAWER_PAGE_DOTS; i++) {
        uint32_t dot_color = (i == g_drawer.current_page) ? 0xFFFFFFFF : 0x60FFFFFF;
        fill_circle(dots_x + i * 16 + 4, dots_y + 4, 4, dot_color);
    }
}

/* Render search bar */
static void render_search_bar(void) {
    int32_t bar_x = g_drawer.drawer_x + 80;
    int32_t bar_y = g_drawer.drawer_y + 16;
    uint32_t bar_width = g_drawer.drawer_width - 160;
    
    /* Search bar background */
    fill_rounded_rect(bar_x, bar_y, bar_width, 36, 18, 0x40404060);
    
    /* Search icon (magnifying glass placeholder) */
    desktop_draw_text(bar_x + 12, bar_y + 10, "O", 0xFF888888);
    
    /* Search text or placeholder */
    if (g_drawer.search_query[0]) {
        desktop_draw_text(bar_x + 32, bar_y + 10, g_drawer.search_query, 0xFFFFFFFF);
    } else {
        desktop_draw_text(bar_x + 32, bar_y + 10, "Search apps...", 0xFF888888);
    }
}

void app_drawer_render(nxc_canvas_t *c) {
    if (!c || (!g_drawer.visible && !g_drawer.animating)) return;
    const nxui_theme_t *th = nxui_theme();
    float progress = nxui_ease_out_cubic(g_drawer.animation_progress);
    float sw = (float)g_screen_width, sh = (float)g_screen_height;

    /* Dim the desktop, then slide the sheet up */
    nxc_fill_rect(c, nxc_rect(0, 0, sw, sh), NXC_ARGB((uint8_t)(progress * 130.0f), 0, 0, 8));
    float offset_y = (1.0f - progress) * (float)g_drawer.drawer_height * 0.35f;
    nxc_rect_t sheet = nxc_rect((float)g_drawer.drawer_x, (float)g_drawer.drawer_y + offset_y,
                                (float)g_drawer.drawer_width, (float)g_drawer.drawer_height);
    nxc_save(c);
    nxc_set_alpha(c, (uint8_t)(progress * 255.0f));
    if (g_drawer.animating) {
        /* The sheet moves every frame: draw it directly. Caching a
         * full-screen panel per animation frame costs a render and a
         * buffer of several MB each time. */
        nxui_elevation(c, sheet, 24.0f, 2);
        nxui_material(c, sheet, 24.0f, &th->mat_popover);
    } else {
        nxui_panel(c, sheet, 24.0f, &th->mat_popover, 2);
    }
    nxc_stroke_rrect(c, sheet, 24.0f, 1.0f, th->window_border);
    nxc_fill_rrect(c, nxc_rect(sheet.x + sheet.w * 0.5f - 20.0f, sheet.y + 8.0f, 40.0f, 4.0f), 2.0f, th->text_tertiary);

    /* Search field */
    nxc_rect_t sf = nxc_rect(sheet.x + 40.0f, sheet.y + 20.0f, sheet.w - 80.0f, 36.0f);
    nxc_fill_rrect(c, sf, 18.0f, g_drawer.search_active ? th->control_fill_hover : th->control_fill);
    nxsym_draw(c, NXSYM_SEARCH, sf.x + 20.0f, sf.y + 18.0f, 16.0f, th->text_secondary, 0.0f);
    nxui_text_in_rect(c, NXUI_TEXT_BODY, nxc_rect(sf.x + 38.0f, sf.y, sf.w - 50.0f, sf.h),
                      g_drawer.search_query[0] ? g_drawer.search_query : "Search apps",
                      g_drawer.search_query[0] ? th->text_primary : th->text_tertiary, NXC_ALIGN_LEFT);

    /* Category chips: same x advance as app_drawer_handle_mouse (8 px per char) */
    float tx = sheet.x + 40.0f, ty = sheet.y + APP_DRAWER_SEARCH_HEIGHT + 16.0f;
    for (int i = 0; i < APP_CAT_COUNT; i++) {
        int len = drawer_strlen(APP_CAT_NAMES[i]);
        float tw = (float)(len * 8 + 16);
        nxc_rect_t chip = nxc_rect(tx, ty, tw, 24.0f);
        int on = ((int)g_drawer.current_category == i);
        nxc_fill_rrect(c, chip, 12.0f, on ? th->accent : th->control_fill);
        nxui_text_in_rect(c, NXUI_TEXT_CAPTION, chip, APP_CAT_NAMES[i], on ? th->text_on_accent : th->text_secondary,
                          NXC_ALIGN_CENTER);
        tx += tw + 8.0f;
    }

    /* App grid */
    uint32_t apps_per_page = APP_DRAWER_COLS * APP_DRAWER_ROWS;
    uint32_t start_idx = g_drawer.current_page * apps_per_page;
    uint32_t cell_width = APP_DRAWER_ICON_SIZE + APP_DRAWER_ICON_GAP;
    uint32_t cell_height = APP_DRAWER_ICON_SIZE + APP_DRAWER_LABEL_HEIGHT + APP_DRAWER_ICON_GAP;
    for (uint32_t i = 0; i < apps_per_page; i++) {
        uint32_t idx = start_idx + i;
        if (idx >= g_drawer.filtered_count) break;
        const app_entry_t *app = g_drawer.filtered[idx];
        uint32_t col = i % APP_DRAWER_COLS, row = i / APP_DRAWER_COLS;
        float x = (float)g_drawer.grid_x + (float)(col * cell_width);
        float y = (float)g_drawer.grid_y + (float)(row * cell_height) + offset_y;
        int selected = ((int32_t)idx == g_drawer.selected_index);
        int hovered = ((int32_t)idx == g_drawer.hover_index);
        if (selected || hovered) {
            nxc_fill_rrect(c, nxc_rect(x - 8.0f, y - 8.0f, APP_DRAWER_ICON_SIZE + 16.0f,
                                       APP_DRAWER_ICON_SIZE + APP_DRAWER_LABEL_HEIGHT + 12.0f), 14.0f,
                           selected ? th->control_fill_pressed : th->control_fill_hover);
        }
        if (app->bundle && app->bundle_icon >= 0 && app->bundle_icon < g_bundle_icon_count) {
            nxc_draw_surface(c, &g_bundle_icons[(int)app->bundle_icon], nxc_irect(0, 0, BUNDLE_ICON_DIM, BUNDLE_ICON_DIM),
                             nxc_rect(x, y, (float)APP_DRAWER_ICON_SIZE, (float)APP_DRAWER_ICON_SIZE), 255,
                             NXC_FILTER_SMOOTH);
        } else {
            nxapp_icon_draw(c, app->bundle ? NXAPP_GENERIC : nxapp_icon_from_name(app->name), x, y,
                            (float)APP_DRAWER_ICON_SIZE, 255);
        }
        nxui_text_in_rect(c, NXUI_TEXT_CAPTION, nxc_rect(x - 10.0f, y + APP_DRAWER_ICON_SIZE + 2.0f,
                                                        APP_DRAWER_ICON_SIZE + 20.0f, 18.0f),
                          app->name, th->text_primary, NXC_ALIGN_CENTER);
    }

    /* How to remove the installed app under the pointer or the selection */
    int32_t at = g_drawer.hover_index >= 0 ? g_drawer.hover_index : g_drawer.selected_index;
    if (at >= 0 && at < (int32_t)g_drawer.filtered_count && g_drawer.filtered[at]->bundle) {
        nxui_text_in_rect(c, NXUI_TEXT_CAPTION, nxc_rect(sheet.x, sheet.y + sheet.h - 42.0f, sheet.w, 16.0f),
                          "Right-click or press Delete to remove this app", th->text_secondary, NXC_ALIGN_CENTER);
    }

    /* Page dots */
    if (g_drawer.total_pages > 1) {
        float dw = (float)g_drawer.total_pages * 14.0f;
        float dx = sheet.x + (sheet.w - dw) * 0.5f + 7.0f, dy = sheet.y + sheet.h - 16.0f;
        for (uint32_t pg = 0; pg < g_drawer.total_pages && pg < APP_DRAWER_PAGE_DOTS; pg++) {
            nxc_fill_circle(c, dx + (float)pg * 14.0f, dy, pg == g_drawer.current_page ? 3.5f : 2.5f,
                            pg == g_drawer.current_page ? th->text_primary : th->text_tertiary);
        }
    }
    nxc_restore(c);
}

/* ============ Input Handling ============ */

int app_drawer_handle_mouse(int32_t x, int32_t y, uint8_t buttons) {
    if (!g_drawer.visible) return 0;
    
    /* Check if inside drawer */
    if (x < g_drawer.drawer_x || x >= (int32_t)(g_drawer.drawer_x + g_drawer.drawer_width) ||
        y < g_drawer.drawer_y || y >= (int32_t)(g_drawer.drawer_y + g_drawer.drawer_height)) {
        /* Click outside - close drawer */
        if (buttons & 0x01) {
            app_drawer_close();
        }
        return 1;  /* Consume event when drawer is open */
    }
    
    /* Check hover on app icons */
    uint32_t apps_per_page = APP_DRAWER_COLS * APP_DRAWER_ROWS;
    uint32_t start_idx = g_drawer.current_page * apps_per_page;
    uint32_t cell_width = APP_DRAWER_ICON_SIZE + APP_DRAWER_ICON_GAP;
    uint32_t cell_height = APP_DRAWER_ICON_SIZE + APP_DRAWER_LABEL_HEIGHT + APP_DRAWER_ICON_GAP;
    
    g_drawer.hover_index = -1;
    
    for (uint32_t i = 0; i < apps_per_page; i++) {
        uint32_t idx = start_idx + i;
        if (idx >= g_drawer.filtered_count) break;
        
        uint32_t col = i % APP_DRAWER_COLS;
        uint32_t row = i / APP_DRAWER_COLS;
        
        int32_t icon_x = g_drawer.grid_x + col * cell_width;
        int32_t icon_y = g_drawer.grid_y + row * cell_height;
        
        if (x >= icon_x && x < icon_x + (int32_t)APP_DRAWER_ICON_SIZE &&
            y >= icon_y && y < icon_y + (int32_t)APP_DRAWER_ICON_SIZE) {
            g_drawer.hover_index = idx;
            
            /* Click to launch */
            if (buttons & 0x01) {
                app_drawer_launch_app(idx);
                app_drawer_close();
            } else if ((buttons & 0x02) && g_drawer.filtered[idx]->bundle) {
                /* Right click on an installed app: ask whether to remove it */
                (void)app_remove_request(g_drawer.filtered[idx]->path, g_drawer.filtered[idx]->exec_path);
                return 1;
            }
            break;
        }
    }
    
    /* Page dots (drawn 16 px above the bottom edge, 14 px apart): a click
     * near one shows that page, so apps past the first page can be reached
     * with the pointer too */
    if ((buttons & 0x01) && g_drawer.total_pages > 1) {
        int32_t dot_y = g_drawer.drawer_y + (int32_t)g_drawer.drawer_height - 16;
        int32_t first_x = g_drawer.drawer_x +
                          ((int32_t)g_drawer.drawer_width - (int32_t)g_drawer.total_pages * 14) / 2 + 7;
        if (y >= dot_y - 10 && y <= dot_y + 10) {
            for (uint32_t pg = 0; pg < g_drawer.total_pages && pg < APP_DRAWER_PAGE_DOTS; pg++) {
                int32_t cx = first_x + (int32_t)pg * 14;
                if (x >= cx - 7 && x < cx + 7) {
                    g_drawer.current_page = pg;
                    g_drawer.hover_index = -1;
                    return 1;
                }
            }
        }
    }

    /* Check category tabs click */
    if (buttons & 0x01) {
        int32_t tab_x = g_drawer.drawer_x + 40;
        int32_t tab_y = g_drawer.drawer_y + APP_DRAWER_SEARCH_HEIGHT + 16;
        
        for (int i = 0; i < APP_CAT_COUNT; i++) {
            int text_len = drawer_strlen(APP_CAT_NAMES[i]);
            int tab_width = text_len * 8 + 16;
            
            if (x >= tab_x && x < tab_x + tab_width &&
                y >= tab_y && y < tab_y + 24) {
                app_drawer_set_category((app_category_t)i);
                break;
            }
            
            tab_x += tab_width + 8;
        }
    }
    
    return 1;  /* Always consume when drawer is open */
}

/* Show the page that holds the keyboard selection */
static void drawer_follow_selection(void) {
    uint32_t per_page = APP_DRAWER_COLS * APP_DRAWER_ROWS;
    if (g_drawer.selected_index < 0) return;
    uint32_t pg = (uint32_t)g_drawer.selected_index / per_page;
    if (pg < g_drawer.total_pages) g_drawer.current_page = pg;
}

int app_drawer_handle_key(uint8_t scancode, uint8_t pressed) {
    if (!g_drawer.visible) return 0;
    
    if (!pressed) return 1;  /* Only handle press events */
    
    /* Escape to close */
    if (scancode == 0x01) {  /* ESC */
        app_drawer_close();
        return 1;
    }
    
    /* Arrow keys for navigation */
    if (scancode == 0x48) {  /* Up */
        if (g_drawer.selected_index >= APP_DRAWER_COLS) {
            g_drawer.selected_index -= APP_DRAWER_COLS;
            drawer_follow_selection();
        }
        return 1;
    }
    if (scancode == 0x50) {  /* Down */
        if (g_drawer.selected_index + APP_DRAWER_COLS < (int32_t)g_drawer.filtered_count) {
            g_drawer.selected_index += APP_DRAWER_COLS;
            drawer_follow_selection();
        }
        return 1;
    }
    if (scancode == 0x4B) {  /* Left */
        if (g_drawer.selected_index > 0) {
            g_drawer.selected_index--;
            drawer_follow_selection();
        }
        return 1;
    }
    if (scancode == 0x4D) {  /* Right */
        if (g_drawer.selected_index < (int32_t)g_drawer.filtered_count - 1) {
            g_drawer.selected_index++;
            drawer_follow_selection();
        }
        return 1;
    }
    
    /* Delete: ask whether to remove the selected installed app */
    if (scancode == 0x53) {
        int32_t s = g_drawer.selected_index;
        if (s >= 0 && s < (int32_t)g_drawer.filtered_count && g_drawer.filtered[s]->bundle)
            (void)app_remove_request(g_drawer.filtered[s]->path, g_drawer.filtered[s]->exec_path);
        return 1;
    }

    /* Enter to launch */
    if (scancode == 0x1C && g_drawer.selected_index >= 0) {  /* ENTER */
        app_drawer_launch_app(g_drawer.selected_index);
        app_drawer_close();
        return 1;
    }
    
    return 1;  /* Consume all keys when drawer is open */
}

/* ============ App Launch ============ */

int app_drawer_launch_app(uint32_t index) {
    if (index >= g_drawer.filtered_count) {
        return -1;
    }
    
    app_entry_t *app = g_drawer.filtered[index];
    
    /* Mark as recently used */
    app->recent = 1;
    
    if (app->exec_path[0] != '\0') {
        /* Program on disk: run it as its own process */
        serial_puts("[DRAWER] Launching ");
        serial_puts(app->exec_path);
        serial_puts("\n");

        /* Tracked, so the program's path is its app id (App Permissions) */
        int pid = desktop_spawn_tracked(app->exec_path, NULL, -1);
        if (pid <= 0) {
            serial_puts("[DRAWER] Launch failed\n");
            return -1;
        }
        return 0;
    }
    
    /* Built-in app: hand the launch to the shell (it opens or focuses the
     * app window). */
    nxevent_publish_app(NX_EVENT_APP_LAUNCHED, (uint32_t)(index + 100), app->name, app->path);
    return 0;
}

/* ============ State Access ============ */

const app_drawer_state_t* app_drawer_get_state(void) {
    return &g_drawer;
}
