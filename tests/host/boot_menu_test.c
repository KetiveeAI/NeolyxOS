/*
 * Host test: the F2 boot menu (kernel/src/video/boot_menu.c) on a screen in
 * memory: what keys and the mouse do, that nothing is drawn outside the
 * screen, and that the pointer and the highlights leave no trace. With a
 * folder as argument it also writes the pages there as PPM pictures.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "video/boot_menu.h"

static int checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { if (failed++ < 20) printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
#define GUARD 0xDEADBEEFu
enum { UP = 0x48, DOWN = 0x50, LEFT = 0x4B, RIGHT = 0x4D, ENTER = 0x1C, ESC = 0x01, TAB = 0x0F, SPACE = 0x39 };

static uint32_t *mem;
static int W, H, P;     /* pitch in pixels, with unused ones at the end */
static bm_t m;

static void screen(int w, int h, uint32_t has) {
    free(mem);
    W = w; H = h; P = w + 13;
    mem = malloc((size_t)P * (h + 2) * 4);
    for (long i = 0; i < (long)P * (h + 2); i++) mem[i] = GUARD;
    CHECK(bm_init(&m, mem + P, w, h, P * 4, has, "Version 1.0") == 0);
    m.pointer = 1;
    bm_show(&m, BM_PAGE_MAIN);
}
static void guards(void) {
    int bad = 0;
    for (int y = -1; y <= H; y++) for (int x = 0; x < P; x++) {
        uint32_t c = mem[(long)(y + 1) * P + x];
        if (y < 0 || y == H || x >= W) bad += c != GUARD; else bad += c > 0xFFFFFF;
    }
    CHECK(bad == 0);
}
static uint32_t *copy(void) { uint32_t *c = malloc((size_t)P * (H + 2) * 4); memcpy(c, mem, (size_t)P * (H + 2) * 4); return c; }
static void same_as(uint32_t *c) { CHECK(memcmp(c, mem, (size_t)P * (H + 2) * 4) == 0); free(c); }
static void move(int x, int y) { bm_mouse(&m, (x - m.px) / m.scale, (y - m.py) / m.scale, 0); }
static bm_action_t click(int x, int y) {
    move(x, y);
    bm_action_t a = bm_mouse(&m, 0, 0, 1);
    CHECK(bm_mouse(&m, 0, 0, 1) == BM_NONE);        /* held down: once */
    bm_mouse(&m, 0, 0, 0);
    return a;
}
static bm_action_t click_item(int n) { const bm_item_t *t = &m.items[n]; return click(t->x + t->w / 2, t->y + t->h / 2); }
static void picture(const char *dir, const char *name) {
    char path[512];
    if (!dir) return;
    snprintf(path, sizeof(path), "%s/%dx%d-%s.ppm", dir, W, H, name);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(2); }
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        uint32_t c = mem[(long)(y + 1) * P + x];
        fputc(c >> 16, f); fputc(c >> 8, f); fputc(c, f);
    }
    fclose(f);
}

static void keys(void) {
    screen(1280, 800, 0);
    CHECK(m.count == 6 && m.selected == 0 && bm_key(&m, ENTER) == BM_START);
    CHECK(bm_key(&m, LEFT) == BM_NONE && m.selected == 0);
    bm_key(&m, RIGHT);
    CHECK(bm_key(&m, ENTER) == BM_RESCUE);
    bm_key(&m, RIGHT);
    CHECK(bm_key(&m, SPACE) == BM_BROWSER);
    bm_key(&m, DOWN);
    CHECK(bm_key(&m, ENTER) == BM_RESTART);
    bm_key(&m, RIGHT);
    bm_key(&m, RIGHT);
    CHECK(bm_key(&m, ENTER) == BM_SHUT_DOWN);
    bm_key(&m, UP);
    CHECK(m.selected == 0);
    for (int i = 0; i < 6; i++) bm_key(&m, TAB);
    CHECK(m.selected == 0);
    CHECK(bm_key(&m, ESC) == BM_NONE && bm_key(&m, ENTER | 0x80) == BM_NONE && bm_key(&m, 0) == BM_NONE);

    for (int i = 0; i < 3; i++) bm_key(&m, RIGHT);
    CHECK(bm_key(&m, ENTER) == BM_OPTIONS && m.page == BM_PAGE_OPTIONS);
    CHECK(bm_key(&m, ENTER) == BM_VERBOSE && m.verbose && bm_key(&m, ENTER) == BM_VERBOSE && !m.verbose);
    bm_key(&m, DOWN);
    CHECK(bm_key(&m, ENTER) == BM_NONE && m.page == BM_PAGE_FIRMWARE);      /* explains first */
    CHECK(bm_key(&m, ENTER) == BM_FIRMWARE);
    CHECK(bm_key(&m, ESC) == BM_BACK && m.page == BM_PAGE_OPTIONS && m.selected == 1);
    for (int i = 0; i < 9; i++) bm_key(&m, DOWN);
    CHECK(bm_key(&m, ENTER) == BM_BACK && m.page == BM_PAGE_MAIN);

    /* Only builds that can install, and developer builds, say so */
    for (uint32_t has = 0; has < 4; has++) {
        screen(1280, 800, has);
        bm_show(&m, BM_PAGE_OPTIONS);
        int install = 0, tools = 0;
        for (int i = 0; i < m.count; i++) {
            install += m.items[i].action == BM_INSTALL;
            tools += m.items[i].action == BM_TERMINAL || m.items[i].action == BM_DISK_TOOL;
        }
        CHECK(install == (int)(has & 1) && tools == (int)(has & 2));
    }
}

static void mouse(int w, int h) {
    screen(w, h, 0);
    int s = m.scale;
    /* The pointer leaves nothing behind, neither does a highlight */
    uint32_t *before = copy();
    int x = m.px, y = m.py;
    for (int i = 0; i < 4; i++) { move(m.items[i].x + 9, m.items[i].y + 9); CHECK(m.hover == i); }
    move(w / 2, 4);
    CHECK(m.hover == -1);
    move(x, y);
    same_as(before);
    /* Into every corner: nothing outside the screen changes */
    int far = 200;
    for (int c = 0; c < 4; c++) {
        for (int i = 0; i < 60; i++) bm_mouse(&m, c & 1 ? far : -far, c & 2 ? far : -far, 0);
        CHECK(m.px == (c & 1 ? w - 1 : 0) && m.py == (c & 2 ? h - 1 : 0));
        guards();
    }
    CHECK(click_item(0) == BM_START);               /* chosen already */
    CHECK(click_item(1) == BM_NONE && m.selected == 1);
    CHECK(click(m.items[1].x + m.items[1].w / 2, m.items[1].y + m.items[1].h + 30 * s) == BM_RESCUE);  /* its button */
    CHECK(click_item(2) == BM_NONE && click_item(2) == BM_BROWSER);
    CHECK(click(m.items[1].x + m.items[1].w / 2, m.items[1].y + m.items[1].h + 30 * s) == BM_NONE);    /* gone */
    CHECK(click(w / 2, 4) == BM_NONE && m.selected == 2);
    CHECK(click_item(4) == BM_RESTART && click_item(5) == BM_SHUT_DOWN);
    CHECK(bm_mouse(&m, 0, 0, 2) == BM_NONE);        /* the right button */
    CHECK(click_item(3) == BM_NONE && click_item(3) == BM_OPTIONS);
    CHECK(click_item(0) == BM_VERBOSE && m.verbose);
    CHECK(click_item(2) == BM_HELP && m.page == BM_PAGE_HELP);
    CHECK(click_item(0) == BM_BACK && click_item(3) == BM_ABOUT);
    CHECK(click_item(0) == BM_BACK && click_item(1) == BM_NONE && m.page == BM_PAGE_FIRMWARE);
    CHECK(click_item(1) == BM_BACK && m.verbose);
    guards();
}

static void pages(int w, int h, const char *dir) {
    static const char *names[] = { "main", "options", "help", "about", "firmware" };
    screen(w, h, 3);
    for (int p = 0; p < 5; p++) {
        bm_show(&m, (bm_page_t)p);
        for (int i = 0; i < m.count; i++) {         /* on the screen, and apart */
            const bm_item_t *a = &m.items[i];
            CHECK(a->x >= 0 && a->y >= 0 && a->x + a->w <= w && a->y + a->h <= h);
            for (int j = 0; j < i; j++) {
                const bm_item_t *b = &m.items[j];
                CHECK(a->x >= b->x + b->w || b->x >= a->x + a->w || a->y >= b->y + b->h || b->y >= a->y + a->h);
            }
        }
        if (p == 0) { move(m.items[1].x + 100, m.items[1].y + 100); }
        guards();
        picture(dir, names[p]);
    }
    bm_message(&m, "Starting NeolyxOS Rescue", "One moment");
    CHECK(bm_key(&m, ENTER) == BM_NONE && bm_mouse(&m, 5, 5, 1) == BM_NONE);
    guards();
}

/* The installer's page: more lines than fit, no lines, long text, odd numbers */
static void sheets(int w, int h, const char *dir) {
    static char wide[400];
    memset(wide, 'W', sizeof(wide) - 1);
    bm_sheet_t s = { .title = "Erase this disk?", .lines = 5, .chosen = 4, .percent = 40, .hint = "Esc: back",
                     .line = { "QEMU HARDDISK, 17 GB, port 1", "", "Everything on it will be deleted. This cannot be undone.",
                               "Type ERASE and press Enter to go on.", "ERA_" } };
    screen(w, h, 0);
    bm_sheet(&m, &s);
    guards();
    picture(dir, "sheet");
    uint32_t *before = copy();
    s.chosen = 3;
    bm_sheet(&m, &s);
    CHECK(memcmp(before, mem, (size_t)P * (H + 2) * 4) != 0);       /* the choice is visible */
    s.chosen = 4;
    bm_sheet(&m, &s);
    same_as(before);                                                /* nothing is left behind */
    for (int i = 0; i < BM_SHEET_LINES; i++) s.line[i] = i % 3 ? wide : 0;
    s.title = s.hint = wide;
    static const int LINES[] = { -5, 0, 1, BM_SHEET_LINES, 1000 }, PERCENT[] = { -1, 0, 100, 5000 };
    for (int i = 0; i < 5; i++) for (int j = 0; j < 4; j++) {
        s.lines = LINES[i]; s.percent = PERCENT[j]; s.chosen = LINES[i] - 1;
        bm_sheet(&m, &s);
        guards();
    }
    s.title = s.hint = 0;
    bm_sheet(&m, &s);
    bm_sheet(&m, 0);
    bm_sheet(0, &s);
    guards();
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : 0;
    static const int SIZE[][2] = { {640, 480}, {800, 600}, {1024, 768}, {1280, 800}, {1920, 1080}, {3840, 2160} };
    keys();
    for (unsigned i = 0; i < sizeof(SIZE) / sizeof(SIZE[0]); i++) {
        mouse(SIZE[i][0], SIZE[i][1]);
        pages(SIZE[i][0], SIZE[i][1], dir);
        sheets(SIZE[i][0], SIZE[i][1], dir);
    }
    static bm_t bad;
    uint32_t one = 0;
    CHECK(bm_init(0, &one, 1280, 800, 5120, 0, "") == -1 && bm_init(&bad, 0, 1280, 800, 5120, 0, "") == -1);
    CHECK(bm_init(&bad, &one, 320, 200, 1280, 0, "") == -1 && bm_init(&bad, &one, 1280, 800, 5000, 0, "") == -1);
    CHECK(bm_init(&bad, &one, 99999, 800, 400000, 0, "") == -1);
    CHECK(bm_key(&bad, ENTER) == BM_NONE && bm_mouse(&bad, 1, 1, 1) == BM_NONE);
    bm_show(&bad, BM_PAGE_MAIN);
    CHECK(one == 0);
    free(mem);
    printf("[boot_menu_test] %d checks, %d failed: %s\n", checks, failed, failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
