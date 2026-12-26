/*
 * NxUI pointer events - host test
 *
 * There is no window server on the host, so pointer events are given to the
 * renderer bridge directly (nxui_host_test_pointer), at the place the run
 * loop gives it the mouse. From there the path is the one NeolyxOS takes:
 * hit test, capture, handler.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "nxui.h"

/* nxui.c, -DNXUI_HOST_TEST */
int64_t nxui_host_test_layout(nxui_handle_t window);
int64_t nxui_host_test_pointer(nxui_handle_t window, int64_t kind, int64_t x, int64_t y,
                               int64_t pointer_id, int64_t source);
int64_t nxui_host_test_bounds(nxui_handle_t widget, int64_t* x, int64_t* y, int64_t* width, int64_t* height);
int64_t nxui_host_test_click(nxui_handle_t button);
int64_t nxui_host_test_update(nxui_handle_t window);

static int g_checks, g_failures;

static void check(bool ok, const char* what) {
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL %s\n", what);
    }
}

/* Every event the handlers saw, in order */
typedef struct { int64_t token, kind, x, y, id, source; } seen_t;
static seen_t g_seen[64];
static int g_seen_count;
static nxui_handle_t g_remove_parent, g_remove_child;
static int64_t g_remove_result = 99;

static void on_pointer(int64_t token, int64_t kind, int64_t x, int64_t y, int64_t id, int64_t source) {
    if (g_seen_count < 64) g_seen[g_seen_count++] = (seen_t){ token, kind, x, y, id, source };
    /* A tree change inside a pointer handler must be refused */
    if (g_remove_parent) {
        g_remove_result = nxui_remove(g_remove_parent, g_remove_child);
        g_remove_parent = 0;
    }
}

static void forget(void) { g_seen_count = 0; }

static bool saw(int i, int64_t token, int64_t kind, int64_t x, int64_t y, int64_t id, int64_t source) {
    if (i >= g_seen_count) return false;
    seen_t s = g_seen[i];
    if (s.token == token && s.kind == kind && s.x == x && s.y == y && s.id == id && s.source == source) return true;
    printf("  event %d: token %lld kind %lld at (%lld, %lld) id %lld source %lld\n", i,
           (long long)s.token, (long long)s.kind, (long long)s.x, (long long)s.y, (long long)s.id, (long long)s.source);
    return false;
}

static int g_clicks;
static void on_click(int64_t token) { (void)token; g_clicks++; }

enum { T_ROOT = 1, T_ROW = 2, T_LABEL = 3, T_BUTTON = 4 };
#define MOUSE NXUI_POINTER_MOUSE
#define TOUCH NXUI_POINTER_TOUCH

int main(void) {
    /* window > root(vstack) > [title label, row(hstack) > [label, button], plain label] */
    nxui_handle_t win = nxui_window_create("Pointer", 400, 300);
    nxui_handle_t root = nxui_vstack(0);
    nxui_handle_t title = nxui_label_create("title");
    nxui_handle_t row = nxui_hstack(0);
    nxui_handle_t label = nxui_label_create("drag me");
    nxui_handle_t button = nxui_button_create("press");
    nxui_handle_t plain = nxui_label_create("plain");
    check(win > 0 && root > 0 && title > 0 && row > 0 && label > 0 && button > 0 && plain > 0, "widgets are created");
    check(nxui_add(row, label) == 0 && nxui_add(row, button) == 0, "row is filled");
    check(nxui_add(root, title) == 0 && nxui_add(root, row) == 0 && nxui_add(root, plain) == 0, "root is filled");
    check(nxui_window_set_root(win, root) == 0, "root is set");
    check(nxui_button_on_click(button, on_click, 0) == 0, "click handler");
    check(nxui_host_test_layout(win) == 0, "layout");
    check(nxui_error_count() == 0, "no error while building");

    int64_t lx, ly, lw, lh, bx, by, bw, bh, px, py, pw, ph, rx, ry, rw, rh, tx, ty, tw, th;
    check(nxui_host_test_bounds(label, &lx, &ly, &lw, &lh) == 0 && lw > 2 && lh > 2, "the label has a size");
    check(nxui_host_test_bounds(button, &bx, &by, &bw, &bh) == 0 && bw > 2 && bh > 2, "the button has a size");
    check(nxui_host_test_bounds(plain, &px, &py, &pw, &ph) == 0 && pw > 2 && ph > 2, "the plain label has a size");
    check(nxui_host_test_bounds(row, &rx, &ry, &rw, &rh) == 0 && rw > 2 && rh > 2, "the row has a size");
    check(nxui_host_test_bounds(title, &tx, &ty, &tw, &th) == 0 && tw > 2 && th > 2, "the title has a size");

    /* ---- registration is checked ---- */
    int64_t errors = nxui_error_count();
    check(nxui_widget_on_pointer(0, on_pointer, 1) == -1, "handle 0 is refused");
    check(nxui_widget_on_pointer(win, on_pointer, 1) == -1, "a window is refused");
    check(nxui_widget_on_pointer(label, NULL, 1) == -1, "a NULL handler is refused");
    check(nxui_widget_on_pointer(label, on_pointer, -1) == -1, "a negative token is refused");
    check(nxui_error_count() == errors + 4, "each refusal is logged");

    /* ---- nothing listens yet ---- */
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, lx + 1, ly + 1, 0, MOUSE) == 0, "a press with no handler reaches nobody");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, lx + 1, ly + 1, 0, MOUSE) == 0, "and so does its release");
    check(g_seen_count == 0, "no handler ran");

    /* ---- press, move, release on a label ---- */
    check(nxui_widget_on_pointer(label, on_pointer, T_LABEL) == 0, "label handler");
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, lx + 3, ly + 2, 0, MOUSE) == 1, "press on the label");
    check(nxui_host_test_pointer(win, NXUI_POINTER_MOVE, lx + 5, ly + 1, 0, MOUSE) == 1, "move on the label");
    /* captured: far outside the label, even outside the window */
    check(nxui_host_test_pointer(win, NXUI_POINTER_MOVE, lx - 40, ly + 500, 0, MOUSE) == 1, "move outside");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, px + 1, py + 1, 0, MOUSE) == 1, "release over another widget");
    check(g_seen_count == 4, "four events");
    check(saw(0, T_LABEL, NXUI_POINTER_DOWN, 3, 2, 0, MOUSE), "down, relative to the label");
    check(saw(1, T_LABEL, NXUI_POINTER_MOVE, 5, 1, 0, MOUSE), "move");
    check(saw(2, T_LABEL, NXUI_POINTER_MOVE, -40, 500, 0, MOUSE), "move outside keeps going to the label");
    check(saw(3, T_LABEL, NXUI_POINTER_UP, px + 1 - lx, py + 1 - ly, 0, MOUSE), "up goes to the label too");
    forget();

    /* After the release nothing is captured: moves are not reported */
    check(nxui_host_test_pointer(win, NXUI_POINTER_MOVE, lx + 1, ly + 1, 0, MOUSE) == 0, "a move without a press is not reported");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, lx + 1, ly + 1, 0, MOUSE) == 0, "nor a release without a press");
    /* A press elsewhere is not the label's */
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, px + 1, py + 1, 0, MOUSE) == 0, "a press on a widget without a handler");
    check(nxui_host_test_pointer(win, NXUI_POINTER_MOVE, lx + 1, ly + 1, 0, MOUSE) == 0, "is not captured by the label when it moves there");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, lx + 1, ly + 1, 0, MOUSE) == 0, "or is released there");
    check(g_seen_count == 0, "no handler ran");

    /* ---- the innermost handler wins ---- */
    check(nxui_widget_on_pointer(root, on_pointer, T_ROOT) == 0, "root handler");
    check(nxui_widget_on_pointer(row, on_pointer, T_ROW) == 0, "row handler");
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, lx + 1, ly + 1, 0, MOUSE) == 1, "press on the label");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, lx + 1, ly + 1, 0, MOUSE) == 1, "release");
    check(saw(0, T_LABEL, NXUI_POINTER_DOWN, 1, 1, 0, MOUSE) && g_seen_count == 2, "the label, not the row or the root");
    forget();
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, bx + 2, by + 3, 0, MOUSE) == 1, "press on the button");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, bx + 2, by + 3, 0, MOUSE) == 1, "release");
    check(saw(0, T_ROW, NXUI_POINTER_DOWN, bx + 2 - rx, by + 3 - ry, 0, MOUSE), "a press on the button goes to the row around it");
    forget();
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, px + 2, py + 2, 0, MOUSE) == 1, "press on the plain label");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, px + 2, py + 2, 0, MOUSE) == 1, "release");
    check(saw(0, T_ROOT, NXUI_POINTER_DOWN, px + 2 - tx, py + 2 - ty, 0, MOUSE), "a press on the plain label goes to the root");
    forget();

    /* A handler only observes: the button keeps its click */
    check(nxui_widget_on_pointer(button, on_pointer, T_BUTTON) == 0, "button handler");
    check(nxui_host_test_click(button) == 0 && g_clicks == 1, "the button still clicks");

    /* ---- a second registration replaces the first ---- */
    check(nxui_widget_on_pointer(label, on_pointer, 77) == 0, "register again");
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, lx + 1, ly + 1, 0, MOUSE) == 1, "press");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, lx + 1, ly + 1, 0, MOUSE) == 1, "release");
    check(g_seen_count == 2 && saw(0, 77, NXUI_POINTER_DOWN, 1, 1, 0, MOUSE), "only the new token is used");
    forget();
    check(nxui_widget_on_pointer(label, on_pointer, T_LABEL) == 0, "back to the label token");

    /* ---- two fingers: each press has its own widget ---- */
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, lx + 1, ly + 1, 1, TOUCH) == 1, "finger 1 on the label");
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, bx + 1, by + 1, 2, TOUCH) == 1, "finger 2 on the button");
    check(nxui_host_test_pointer(win, NXUI_POINTER_MOVE, bx + 4, by + 1, 1, TOUCH) == 1, "finger 1 moves over the button");
    check(nxui_host_test_pointer(win, NXUI_POINTER_MOVE, lx + 4, ly + 1, 2, TOUCH) == 1, "finger 2 moves over the label");
    /* the mouse is a different pointer from finger 0..n */
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, lx + 1, ly + 1, 0, MOUSE) == 0, "a mouse release ends no finger press");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, 0, 0, 2, TOUCH) == 1, "finger 2 lifts");
    check(nxui_host_test_pointer(win, NXUI_POINTER_CANCEL, 0, 0, 1, TOUCH) == 1, "finger 1 is cancelled by the host");
    check(g_seen_count == 6, "six events");
    check(saw(0, T_LABEL, NXUI_POINTER_DOWN, 1, 1, 1, TOUCH), "finger 1 down on the label");
    check(saw(1, T_BUTTON, NXUI_POINTER_DOWN, 1, 1, 2, TOUCH), "finger 2 down on the button");
    check(saw(2, T_LABEL, NXUI_POINTER_MOVE, bx + 4 - lx, by + 1 - ly, 1, TOUCH), "finger 1 stays with the label");
    check(saw(3, T_BUTTON, NXUI_POINTER_MOVE, lx + 4 - bx, ly + 1 - by, 2, TOUCH), "finger 2 stays with the button");
    check(saw(4, T_BUTTON, NXUI_POINTER_UP, -bx, -by, 2, TOUCH), "finger 2 up");
    check(saw(5, T_LABEL, NXUI_POINTER_CANCEL, -lx, -ly, 1, TOUCH), "finger 1 cancel");
    forget();
    check(nxui_host_test_pointer(win, NXUI_POINTER_MOVE, 1, 1, 1, TOUCH) == 0, "nothing is captured afterwards");

    /* A second press of the same pointer without a release cancels the first */
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, lx + 1, ly + 1, 0, MOUSE) == 1, "press on the label");
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, bx + 1, by + 1, 0, MOUSE) == 1, "press again on the button");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, bx + 1, by + 1, 0, MOUSE) == 1, "release");
    check(g_seen_count == 4, "four events");
    check(saw(1, T_LABEL, NXUI_POINTER_CANCEL, 0, 0, 0, MOUSE), "the first press was cancelled");
    check(saw(2, T_BUTTON, NXUI_POINTER_DOWN, 1, 1, 0, MOUSE) && saw(3, T_BUTTON, NXUI_POINTER_UP, 1, 1, 0, MOUSE), "the second press runs normally");
    forget();

    /* ---- the tree must not change inside a pointer handler ---- */
    errors = nxui_error_count();
    g_remove_parent = row;
    g_remove_child = label;
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, lx + 1, ly + 1, 0, MOUSE) == 1, "press");
    check(g_remove_result == -1 && nxui_error_count() == errors + 1, "a remove inside the handler is refused");
    forget();

    /* ---- taking a pressed widget out of the tree cancels the press ---- */
    check(nxui_remove(row, label) == 0, "remove the pressed label");
    check(g_seen_count == 1 && saw(0, T_LABEL, NXUI_POINTER_CANCEL, 0, 0, 0, MOUSE), "the label is told the press is over");
    forget();
    check(nxui_host_test_pointer(win, NXUI_POINTER_MOVE, 5, 5, 0, MOUSE) == 0, "later moves reach nobody");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, 5, 5, 0, MOUSE) == 0, "nor the release");

    /* The same when a container around the pressed widget is removed */
    check(nxui_host_test_update(win) == 0, "update lays the tree out again");
    check(nxui_host_test_bounds(button, &bx, &by, &bw, &bh) == 0, "button position after the change");
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, bx + 1, by + 1, 3, TOUCH) == 1, "press on the button");
    forget();
    check(nxui_remove(root, row) == 0, "remove the row around it");
    check(g_seen_count == 1 && saw(0, T_BUTTON, NXUI_POINTER_CANCEL, 0, 0, 3, TOUCH), "the button is told");
    forget();

    /* ---- destroyed widgets leave no handler behind ---- */
    check(nxui_host_test_update(win) == 0, "update");
    check(nxui_host_test_bounds(plain, &px, &py, &pw, &ph) == 0, "plain label position");
    check(nxui_widget_on_pointer(plain, on_pointer, 9) == 0, "handler on the plain label");
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, px + 1, py + 1, 0, MOUSE) == 1, "press on it");
    forget();
    check(nxui_remove(root, plain) == 0, "remove it");
    check(g_seen_count == 1, "cancel on removal");
    forget();
    check(nxui_widget_destroy(plain) == 0, "destroy it");
    check(nxui_widget_destroy(row) == 0, "destroy the row with the button in it");
    check(nxui_widget_destroy(label) == 0, "destroy the label");
    errors = nxui_error_count();
    check(nxui_widget_on_pointer(plain, on_pointer, 9) == -1 && nxui_error_count() == errors + 1, "a destroyed widget's handle is stale");

    /* Destroying a pressed widget tells nobody: its handler is gone */
    nxui_handle_t extra = nxui_label_create("extra");
    check(nxui_add(root, extra) == 0 && nxui_widget_on_pointer(extra, on_pointer, 5) == 0, "a new label with a handler");
    check(nxui_host_test_update(win) == 0, "update");
    int64_t ex, ey, ew, eh;
    check(nxui_host_test_bounds(extra, &ex, &ey, &ew, &eh) == 0, "its position");
    check(nxui_host_test_pointer(win, NXUI_POINTER_DOWN, ex + 1, ey + 1, 0, MOUSE) == 1, "press on it");
    forget();
    /* a new root destroys the old one, pressed label included */
    nxui_handle_t root2 = nxui_vstack(0);
    check(nxui_window_set_root(win, root2) == 0, "a new root replaces the old tree");
    check(g_seen_count == 0, "no handler ran for the destroyed widgets");
    check(nxui_host_test_pointer(win, NXUI_POINTER_UP, 1, 1, 0, MOUSE) == 0, "the release reaches nobody");

    /* ---- many widgets come and go: the handler table does not fill up ---- */
    errors = nxui_error_count();
    bool ok = true;
    for (int i = 0; i < 2000 && ok; i++) {
        nxui_handle_t l = nxui_label_create("x");
        ok = l > 0 && nxui_widget_on_pointer(l, on_pointer, i) == 0 && nxui_widget_destroy(l) == 0;
    }
    check(ok, "2000 widgets with handlers created and destroyed");
    check(nxui_error_count() == errors, "no error while they came and went");

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
