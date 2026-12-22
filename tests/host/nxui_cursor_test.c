/*
 * Host test: cursor pictures (desktop/shell/nxui_cursor.c) and the choice of
 * the shape to show (desktop/shell/nxserver/nxs_cursor.c), window protocol 1.3
 *
 * With a file name as argument, writes all pictures side by side, 8 times
 * enlarged on mid grey, as a PPM to look at.
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nxui_cursor.h"
#include "../../desktop/shell/nxserver/nxs_cursor.h"

static int g_checks, g_failed;
static void check(int ok, const char *what, unsigned shape) {
    g_checks++;
    if (!ok) { g_failed++; printf("FAIL %s (shape %u)\n", what, shape); }
}

#define SZ NXUI_CURSOR_SIZE

static void pictures(const char *ppm) {
    static uint32_t img[NXUI_CURSOR_HIDDEN][SZ * SZ];
    for (uint32_t s = 0; s < NXUI_CURSOR_HIDDEN; s++) {
        nxc_surface_t pic;
        memset(&pic, 0, sizeof(pic));
        check(nxui_cursor_picture(s, &pic) == NXC_OK && pic.pixels && pic.width == SZ && pic.height == SZ,
              "picture drawn", s);
        if (!pic.pixels) continue;
        int solid = 0, light = 0, dark = 0, premul = 1, edge = 0;
        for (int y = 0; y < SZ; y++) for (int x = 0; x < SZ; x++) {
            uint32_t p = pic.pixels[y * pic.stride + x];
            uint32_t a = p >> 24, r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
            img[s][y * SZ + x] = p;
            if (r > a || g > a || b > a) premul = 0;
            if (a > 200) { solid++; if (r > 200 && g > 200 && b > 200) light++; if (r < 80 && g < 80 && b < 80) dark++; }
            if ((x == 0 || y == 0 || x == SZ - 1 || y == SZ - 1) && a > 128) edge++;
        }
        check(premul, "premultiplied", s);
        check(solid > 20 && light > 5 && dark > 5, "body and outline are there", s);
        check(edge == 0, "nothing is cut at the edge", s);
        int32_t hx = -1, hy = -1;
        nxui_cursor_hot(s, &hx, &hy);
        check(hx >= 0 && hy >= 0 && hx < SZ && hy < SZ, "hot spot inside the picture", s);
        for (uint32_t o = 0; o < s; o++) check(memcmp(img[o], img[s], sizeof(img[s])) != 0, "differs from the others", s);
        nxc_surface_destroy(&pic);
    }
    nxc_surface_t none;
    check(nxui_cursor_picture(NXUI_CURSOR_HIDDEN, &none) != NXC_OK, "no picture for HIDDEN", NXUI_CURSOR_HIDDEN);
    check(nxui_cursor_picture(99, &none) != NXC_OK, "no picture for an unknown shape", 99);
    check(nxui_cursor_picture(0, NULL) != NXC_OK, "NULL surface refused", 0);
    int32_t ax, ay, ux, uy;
    nxui_cursor_hot(NXUI_CURSOR_DEFAULT, &ax, &ay);
    nxui_cursor_hot(12345, &ux, &uy);
    check(ax == ux && ay == uy, "unknown shape has the arrow's hot spot", 12345);

    if (!ppm) return;
    FILE *f = fopen(ppm, "wb");
    if (!f) { printf("FAIL cannot write %s\n", ppm); g_failed++; return; }
    const int k = 8, n = NXUI_CURSOR_HIDDEN;
    fprintf(f, "P6\n%d %d\n255\n", SZ * k * n, SZ * k);
    for (int y = 0; y < SZ * k; y++) for (int x = 0; x < SZ * k * n; x++) {
        uint32_t p = img[x / (SZ * k)][(y / k) * SZ + (x / k) % SZ], a = p >> 24;
        for (int sh = 16; sh >= 0; sh -= 8) fputc((int)(((p >> sh) & 255) + 128 * (255 - a) / 255), f);
    }
    fclose(f);
}

static void *host_alloc(uint64_t n) { return malloc(n); }
static void host_free(void *p) { free(p); }

static uint32_t pick(int covered, uint32_t edges, int over, int focused, uint32_t shape) {
    nxs_cursor_in_t in = { covered, edges, over, focused, shape };
    return nxs_cursor_pick(&in);
}

static void rules(void) {
    for (uint32_t s = 0; s < NXW_CURSOR_COUNT; s++) {
        check(pick(0, 0, 1, 1, s) == s, "active window's shape over its content", s);
        check(pick(0, 0, 1, 0, s) == (s == NXW_CURSOR_HIDDEN ? NXW_CURSOR_DEFAULT : s),
              "background window: its shape, but never hidden", s);
        check(pick(0, 0, 0, 1, s) == NXW_CURSOR_DEFAULT, "arrow outside the content", s);
        check(pick(1, 0, 1, 1, s) == NXW_CURSOR_DEFAULT, "arrow on the lock screen and under shell UI", s);
        check(pick(1, NXS_EDGE_L, 1, 1, s) == NXW_CURSOR_DEFAULT, "covered wins over an edge", s);
        check(pick(0, NXS_EDGE_R, 1, 1, s) == NXW_CURSOR_RESIZE_EW, "an edge wins over the app's shape", s);
    }
    check(pick(0, 0, 1, 1, NXW_CURSOR_COUNT) == NXW_CURSOR_DEFAULT && pick(0, 0, 1, 1, UINT32_MAX) == NXW_CURSOR_DEFAULT,
          "unknown shape gives the arrow", NXW_CURSOR_COUNT);
    check(nxs_cursor_pick(NULL) == NXW_CURSOR_DEFAULT, "NULL gives the arrow", 0);
    check(pick(0, NXS_EDGE_L, 0, 0, 0) == NXW_CURSOR_RESIZE_EW, "left edge", 0);
    check(pick(0, NXS_EDGE_T, 0, 0, 0) == NXW_CURSOR_RESIZE_NS && pick(0, NXS_EDGE_B, 0, 0, 0) == NXW_CURSOR_RESIZE_NS,
          "top and bottom edge", 0);
    check(pick(0, NXS_EDGE_L | NXS_EDGE_T, 0, 0, 0) == NXW_CURSOR_RESIZE_NWSE &&
          pick(0, NXS_EDGE_R | NXS_EDGE_B, 0, 0, 0) == NXW_CURSOR_RESIZE_NWSE, "top-left and bottom-right corner", 0);
    check(pick(0, NXS_EDGE_R | NXS_EDGE_T, 0, 0, 0) == NXW_CURSOR_RESIZE_NESW &&
          pick(0, NXS_EDGE_L | NXS_EDGE_B, 0, 0, 0) == NXW_CURSOR_RESIZE_NESW, "top-right and bottom-left corner", 0);
}

int main(int argc, char **argv) {
    nxc_env_t env;
    memset(&env, 0, sizeof(env));
    env.alloc = host_alloc;
    env.free = host_free;
    env.max_width = env.max_height = NXUI_CURSOR_SIZE;
    check(nxc_init(&env) == NXC_OK, "canvas starts", 0);
    pictures(argc > 1 ? argv[1] : NULL);
    rules();
    printf("%d checks\nRESULT: %s\n", g_checks, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
