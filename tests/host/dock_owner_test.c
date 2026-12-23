/*
 * Host test: which Dock item a window belongs to (desktop/shell/dock.c),
 * against a fake window table and fake window owners.
 *
 * The Dock source is included, and unused sections (drawing) are dropped by
 * the linker, so only the item model and the click actions are needed.
 *
 *   gcc -std=gnu11 -O1 -ffunction-sections -fdata-sections -Wl,--gc-sections \
 *       -DNX_HOST_PREVIEW -Idesktop/include -Idesktop/shell -Ikernel/include/core -Ikernel/include/drivers \
 *       tests/host/dock_owner_test.c desktop/lib/nxicons/nxapp_icons.c
 *
 * Checks:
 *   - a window with a built-in program's title, from a process the desktop
 *     did not start as that program, gets its own generic item, and a click
 *     on the program's icon launches the program;
 *   - the program's own window is attached to its icon, also next to a
 *     window with a false title;
 *   - windows the shell draws itself (PID 0) are attached as before;
 *   - a false "Trash" is not the Trash's window and is not closed by it;
 *   - other apps' windows are still matched by title;
 *   - the model follows a window whose owner becomes known later.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <string.h>

#include "../../desktop/shell/dock.c"

static int g_checks, g_failed;
#define CHECK(c) do { g_checks++; if (!(c)) { g_failed++; \
    printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)

/* ---- Fake shell ---- */

static desktop_window_t g_win[MAX_WINDOWS];
static uint32_t g_pid[MAX_WINDOWS];             /* owner of each slot, 0 = shell */
static const char *g_started_name;              /* the one program the desktop started */
static uint32_t g_started_pid;
static char g_launched[64];
static uint32_t g_activated, g_closed;

void serial_puts(const char *s) { (void)s; }
appearance_settings_t *nxappearance_get(void) { return NULL; }
const desktop_window_t *desktop_window_slot(int i) {
    return i >= 0 && i < MAX_WINDOWS && g_win[i].id ? &g_win[i] : NULL;
}
uint32_t nxserver_window_pid(uint32_t id) {
    for (int i = 0; i < MAX_WINDOWS; i++) if (id && g_win[i].id == id) return g_pid[i];
    return 0;
}
int desktop_app_started_pid(const char *name, uint32_t pid) {
    return g_started_name && pid && pid == g_started_pid && dock_streq_ci(name, g_started_name);
}
int desktop_activate_window(uint32_t id) { g_activated = id; return 0; }
int desktop_close_window(uint32_t id) { g_closed = id; return 0; }
void nxevent_publish_app(nx_event_type_t type, uint32_t app_id, const char *name, const char *path) {
    (void)type; (void)app_id; (void)path;
    snprintf(g_launched, sizeof(g_launched), "%s", name);
}

static void reset(void) {
    static const char *pins[] = { "Files", "Notes", "Calculator", "Settings", "Shell" };
    memset(g_win, 0, sizeof(g_win));
    memset(g_pid, 0, sizeof(g_pid));
    g_started_name = NULL;
    g_started_pid = 0;
    g_dock.icon_count = 0;
    for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) CHECK(dock_add_icon(i + 1, pins[i], 0) == (int)i);
}

static uint32_t window(int slot, const char *title, uint32_t pid) {
    desktop_window_t *w = &g_win[slot];
    w->id = 100u + (uint32_t)slot;
    snprintf(w->title, sizeof(w->title), "%s", title);
    w->visible = 1;
    w->z_order = (uint8_t)slot;
    g_pid[slot] = pid;
    return w->id;
}

/* Index of the item that holds window id, -1 if none does. */
static int item_of(uint32_t id) {
    dock_model_refresh();
    for (int i = 0; i < g_dock_model.nwins; i++)
        if (g_dock_model.wins[i].id == id) return g_dock_model.wins[i].item;
    return -1;
}

static void click(int item) {
    dock_model_refresh();
    g_launched[0] = '\0';
    g_activated = 0;
    dock_item_primary(item);
}

enum { PIN_FILES, PIN_NOTES, PIN_CALCULATOR, PIN_SETTINGS, PIN_SHELL, PINS };

static void check_false_title(const char *title, int pin, const char *label) {
    reset();
    uint32_t id = window(0, title, 50);
    int k = item_of(id);
    CHECK(k >= PINS);
    if (k >= 0) {
        CHECK(g_dock_model.items[k].kind == NXAPP_GENERIC);
        CHECK(g_dock_model.items[k].front_id == id);
        CHECK(strcmp(g_dock_model.items[k].label, title) == 0);
        click(k);
        CHECK(g_activated == id);
    }
    CHECK(g_dock_model.items[pin].nwin == 0);
    click(pin);
    CHECK(g_activated == 0 && strcmp(g_launched, label) == 0);
}

int main(void) {
    check_false_title("System Settings", PIN_SETTINGS, "Settings");
    check_false_title("settings", PIN_SETTINGS, "Settings");
    check_false_title("Path", PIN_FILES, "Files");
    check_false_title("Files", PIN_FILES, "Files");
    check_false_title("Notes", PIN_NOTES, "Notes");
    check_false_title("Calculator", PIN_CALCULATOR, "Calculator");
    check_false_title("Shell", PIN_SHELL, "Shell");
    check_false_title("Terminal", PIN_SHELL, "Shell");

    /* The real Settings, then a false one in front of it */
    reset();
    g_started_name = "System Settings";
    g_started_pid = 60;
    uint32_t real = window(0, "System Settings", 60);
    uint32_t pose = window(1, "System Settings", 50);
    CHECK(item_of(real) == PIN_SETTINGS);
    CHECK(item_of(pose) >= PINS);
    CHECK(g_dock_model.items[PIN_SETTINGS].nwin == 1);
    click(PIN_SETTINGS);
    CHECK(g_activated == real);

    /* Started by the desktop, but as another program */
    reset();
    g_started_name = "Notes";
    g_started_pid = 60;
    CHECK(item_of(window(0, "System Settings", 60)) >= PINS);

    /* Not pinned: the real one and the false one are two items */
    reset();
    g_started_name = "Task Manager";
    g_started_pid = 60;
    real = window(0, "Task Manager", 60);
    pose = window(1, "Task Manager", 50);
    CHECK(item_of(real) >= PINS && item_of(pose) >= PINS && item_of(real) != item_of(pose));
    CHECK(g_dock_model.items[item_of(real)].kind == NXAPP_MONITOR);
    CHECK(g_dock_model.items[item_of(real)].key != g_dock_model.items[item_of(pose)].key);

    /* Windows the shell draws */
    reset();
    CHECK(item_of(window(0, "Shell", 0)) == PIN_SHELL);
    int fonts = item_of(window(1, "Font Manager", 0));
    CHECK(fonts >= PINS && g_dock_model.items[fonts].kind == NXAPP_FONTS);
    CHECK(item_of(window(2, "Font Manager", 50)) != fonts);

    /* The Trash */
    reset();
    pose = window(0, "Trash", 50);
    CHECK(item_of(pose) >= PINS);
    int trash = g_dock_model.nitems - 1;
    CHECK(g_dock_model.items[trash].type == DOCK_IT_TRASH);
    CHECK(g_dock_model.items[trash].nwin == 0 && g_dock_model.items[trash].front_id == 0);
    g_closed = 0;
    dock_item_quit(trash);
    CHECK(g_closed == 0);
    window(1, "Trash", 0);
    dock_model_refresh();
    CHECK(g_dock_model.items[g_dock_model.nitems - 1].nwin == 1);

    /* Other apps: by title, as before */
    reset();
    CHECK(dock_add_icon(20, "Music", 0) == PINS);
    CHECK(dock_add_icon(21, "Ticker", 0) == PINS + 1);
    CHECK(item_of(window(0, "Music", 50)) == PINS);
    CHECK(item_of(window(1, "ticker", 51)) == PINS + 1);

    /* The owner is known only after the first refresh */
    reset();
    pose = window(0, "System Settings", 0);
    CHECK(item_of(pose) == PIN_SETTINGS);
    g_pid[0] = 50;
    CHECK(item_of(pose) >= PINS);

    printf("dock_owner_test: %d checks, %d failed\n", g_checks, g_failed);
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
