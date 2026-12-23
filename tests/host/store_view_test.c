/*
 * Host test for the Store's window (desktop/apps/Store.app/src/store_view.c):
 * drawn with the real toolkit in every state, clicked and typed into, and
 * then given random input at random window sizes under ASan and UBSan. The
 * system, the server and the desktop are those of store_model_test.c.
 *
 * Usage: store_view_test [FOLDER]   also writes FOLDER/store-*.ppm to look at
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

/* NXCanvas and nxcrypto both have an nxc_status_t; here the canvas keeps it */
#define nxc_status_t nxcrypto_status_t
#define main store_model_main
#include "store_model_test.c"
#undef main
#undef nxc_status_t

#include "store_view.h"
#include "nxui.h"
#include "preview.h"

#define W 900
#define H 600

/* What the view host and the preview's fake kernel ask for */
static char typed;
static uint32_t redraw;
void preview_on_flip(uint32_t frame) { (void)frame; }
int preview_input_poll(input_event_t *ev, int max, uint32_t frame, uint64_t now) { (void)ev; (void)max; (void)frame; (void)now; return 0; }
int preview_verbose(void) { return 0; }
char desktop_key_ascii(void) { return typed; }
void desktop_window_redraw_in(uint32_t id, uint32_t ms) { (void)id; if (!redraw || ms < redraw) redraw = ms; }
void desktop_set_window_place(uint32_t id, const char *place) { (void)id; (void)place; }

static desktop_window_t win;
static const char *folder;

static void draw(void) {
    redraw = 0;
    nxui_pass_begin(0, 0, (int32_t)win.width, (int32_t)win.height, 1);
    store_view_render(&win, NULL);
}

static void shot(const char *name) {
    draw();
    if (!folder) return;
    char p[300];
    snprintf(p, sizeof(p), "%s/store-%s.ppm", folder, name);
    FILE *f = fopen(p, "wb");
    const nxc_surface_t *s = nxui_canvas()->target;
    if (!f) return;
    fprintf(f, "P6 %u %u 255\n", win.width, win.height);
    for (uint32_t y = 0; y < win.height; y++)
        for (uint32_t x = 0; x < win.width; x++) {
            uint32_t v = s->pixels[(size_t)y * (size_t)s->stride + x];
            uint8_t rgb[3] = { (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
}

static void click(int x, int y) {
    store_view_mouse(&win, x, y, 0, 0, NULL);
    store_view_mouse(&win, x, y, 1, 0, NULL);
    store_view_mouse(&win, x, y, 0, 1, NULL);
}
static void key(uint8_t sc, char ch) { typed = ch; store_view_key(&win, sc, 1, NULL); store_view_key(&win, sc, 0, NULL); typed = 0; }

/* Draws as often as the view asks for it, until nothing runs */
static void run(void) {
    for (int i = 0; i < 2000; i++) {
        draw();
        if (!redraw) return;
        clock_ms += redraw;
        if (m.step == STORE_IDLE && m.wait_id[0]) return;
    }
    CHECK(0, "it never rests");
}

static void start(void) {
    machine(1);
    store_view_setup(&m);
    CHECK(store_view_open(1) == 0, "opens");
}

int main(int argc, char **argv) {
    folder = argc > 1 ? argv[1] : NULL;
    preview_machine_init();
    if (nxui_init_app(1280, 800) != NXC_OK) { printf("[STOREVIEW] toolkit\nRESULT: FAIL\n"); return 1; }
    win.id = 1;
    win.width = W;
    win.height = H;
    win.y = -28;                                /* as the view host: content at (0, 0) */
    win.focused = 1;

    start();
    draw();
    CHECK(!asked[0] && redraw, "the first picture comes before the first question");
    draw();
    shot("first");
    CHECK(!strncmp(asked, "keys\n", 5), "then it asks");
    install("Alpha", "org.test.alpha", "1.0.0");
    install("beta", "org.test.beta", "2.0.0");
    run();
    store_rescan(&m);
    shot("list");
    CHECK(m.shown_count == 4 && redraw == 0, "the list is here, and an idle window does not redraw");

    /* Rows: beta (Installed), Newer (Not yet), Alpha (Update), Zeta (Install), 68 apart from 56 */
    asked[0] = '\0';
    click(828, 90);
    CHECK(!asked[0] && m.step == STORE_IDLE && !strcmp(shown(), "beta Newer Alpha Zeta "), "'Installed' does nothing");
    click(828, 158);
    CHECK(!asked[0] && m.step == STORE_IDLE, "'Not yet' does nothing");
    store_view_mouse(&win, 828, 294, 1, 0, NULL);
    store_view_mouse(&win, 500, 400, 0, 1, NULL);
    CHECK(m.step == STORE_IDLE, "a click that ends elsewhere does nothing");
    click(828, 294);
    CHECK(store_getting(&m) && strstr(asked, "Zeta-10.0.0.nxpkg"), "Install: %s", asked);
    draw();
    m.fetch.done = 1200000;
    m.fetch.total = 3000000;
    polls_left = 1000;
    shot("downloading");
    click(828, 226);
    CHECK(!strstr(asked, "Alpha"), "one download at a time");
    click(828, 294);
    CHECK(stops == 1 && m.step == STORE_IDLE, "Cancel");
    shot("stopped");

    /* Search, by typing anywhere; then the page and its button */
    key(0x31, 'n'); key(0x16, 'u'); key(0x32, 'm');
    CHECK(!strcmp(m.search, "num") && m.shown_count == 1, "typed: %s", m.search);
    shot("search");
    key(0x0E, 0); key(0x0E, 0); key(0x0E, 0); key(0x0E, 0);
    CHECK(!m.search[0] && m.shown_count == 4, "deleted");
    key(0x31, 'q'); key(0x31, 'q');
    shot("nothing");
    key(0x01, 27);
    CHECK(!m.search[0], "Esc clears");
    click(500, 226);
    draw();
    shot("page");
    polls_left = 3;
    click(400, 142);
    CHECK(store_getting(&m) && strstr(asked, "Alpha-1.2.0.nxpkg"), "Update on the page: %s", asked);
    run();
    CHECK(strstr(last_install, "Alpha-1.2.0.nxpkg") != NULL, "%s", last_install);
    shot("asks");
    key(0x01, 27);
    key(0x50, 0); key(0x50, 0); key(0x1C, 13);
    draw();
    shot("not-yet");
    key(0x01, 27);
    click(80, 180);                             /* Updates, under All Apps and two categories */
    shot("updates");
    CHECK(m.updates_only && m.shown_count == 1, "Updates: %d", m.shown_count);
    click(80, 50);
    CHECK(!m.updates_only && m.shown_count == 4, "All Apps");
    m.wait_id[0] = '\0';

    fail_kind = "keys"; fail_word = "offline";
    clock_ms += 20000;
    asked[0] = '\0';
    click(90, 572);
    CHECK(!strcmp(asked, "keys\n"), "Check for Updates: %s", asked);
    run();
    shot("offline");
    clock_rtc = T0 + 20 * DAY;
    store_rescan(&m);
    shot("out-of-date");
    nxui_set_appearance(NXUI_APPEARANCE_LIGHT);
    shot("light");

    /* Random input */
    static const uint8_t KEYS[] = { 0x01, 0x0E, 0x1C, 0x1D, 0x48, 0x50, 0x49, 0x51, 0x21, 0x10, 0x39 };
    static const char *const WORDS[] = { "offline", "damaged", "full", "certificate", NULL };
    srand(5);
    start();
    clock_rtc = T0;
    for (int i = 0; i < 1500; i++) {
        int k = rand() % 12;
        if (k == 0) { win.width = (uint32_t)(1 + rand() % 1280); win.height = (uint32_t)(1 + rand() % 800); }
        else if (k == 1) store_view_scroll(&win, 5, 5, rand() % 41 - 20, NULL);
        else if (k < 6) click(rand() % (int)win.width, rand() % (int)win.height);
        else if (k == 6) click((int)win.width - 72, 90 + 68 * (rand() % 4));
        else if (k < 9) key(KEYS[rand() % (int)sizeof(KEYS)], (char)(rand() % 128));
        else if (k == 9) { fail_word = WORDS[rand() % 5]; fail_kind = fail_word ? (rand() % 2 ? "package" : "keys") : NULL; }
        else if (k == 10) win.focused = !win.focused;
        else if (rand() % 20 == 0) clock_rtc = T0 + (uint64_t)(rand() % 30) * DAY;
        draw();
        clock_ms += redraw ? redraw : 50;
        asked[0] = invoked[0] = '\0';
    }
    CHECK(store_view_close() == 0 && m.step == STORE_IDLE, "closes");
    nxstore_close(&desk);
    CHECK(live == 0, "memory: %d", live);
    printf("[STOREVIEW] %d checks, %d failures\nRESULT: %s\n", checks, failures, failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
