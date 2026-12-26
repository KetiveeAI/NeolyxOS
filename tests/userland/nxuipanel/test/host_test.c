/*
 * nxuipanel host test
 *
 * Runs a REOX `panel` (nxuipanel.rx, compiled to C) on the development host
 * against the real NxUI (sdk/nxui/nxui.c, built with -DNXUI_HOST_TEST).
 * The panel's generated run() opens the window through the nxui module;
 * the test then clicks its buttons and reads the widgets NxUI holds.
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
int64_t nxui_host_test_click(nxui_handle_t button);
int64_t nxui_host_test_update(nxui_handle_t window);
nxui_handle_t nxui_host_test_child_at(nxui_handle_t container, int64_t index);
int64_t nxui_host_test_layout(nxui_handle_t window);
int64_t nxui_host_test_pointer(nxui_handle_t window, int64_t kind, int64_t x, int64_t y,
                               int64_t pointer_id, int64_t source);
int64_t nxui_host_test_bounds(nxui_handle_t widget, int64_t* x, int64_t* y, int64_t* width, int64_t* height);

/* nxuipanel.rx */
extern int64_t nxuipanel_open(void);
extern int64_t nxuipanel_window(void);
extern int64_t nxuipanel_root(void);
extern int64_t nxuipanel_rebuilds(void);
extern int64_t nxuipanel_failures(void);
extern int64_t nxuipanel_pointer_actions(void);

static int g_checks, g_failures;

static void check(bool ok, const char* what) {
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL %s\n", what);
    }
}

static void check_text(nxui_handle_t label, const char* want, const char* what) {
    const char* got = label > 0 ? nxui_label_get_text(label) : NULL;
    g_checks++;
    if (!got || strcmp(got, want) != 0) {
        g_failures++;
        printf("FAIL %s: shows '%s', expected '%s'\n", what, got ? got : "(null)", want);
    }
}

static nxui_handle_t label(void) { return nxui_host_test_child_at(nxuipanel_root(), 0); }
static nxui_handle_t pad(void) { return nxui_host_test_child_at(nxuipanel_root(), 1); }
static nxui_handle_t button(int i) {
    return nxui_host_test_child_at(nxui_host_test_child_at(nxuipanel_root(), 2), i);
}

/* A pointer event at (dx, dy) from the pad's corner, then the update. */
static int64_t pad_event(int64_t kind, int64_t dx, int64_t dy, int64_t id, int64_t source) {
    int64_t x, y, w, h;
    if (nxui_host_test_bounds(pad(), &x, &y, &w, &h) != 0) return -9;
    int64_t r = nxui_host_test_pointer(nxuipanel_window(), kind, x + dx, y + dy, id, source);
    check(nxui_host_test_update(nxuipanel_window()) == 0, "update after a pointer event");
    return r;
}

static void click(int i) {
    check(nxui_host_test_click(button(i)) == 0, "click reaches a button");
    check(nxui_host_test_update(nxuipanel_window()) == 0, "update after the click");
}

int main(void) {
    check(nxuipanel_open() == 0, "the panel opens");
    check(nxui_error_count() == 0, "opening logs no error");
    nxui_handle_t win = nxuipanel_window();
    check(win > 0, "the panel has a window");
    check(nxui_window_width(win) == 300 && nxui_window_height(win) == 200, "the window has the panel's size");
    check(nxuipanel_root() > 0, "the panel's root is on screen");
    nxui_handle_t first = label();
    check_text(first, "Count: 0", "first count");
    check(button(0) > 0 && button(1) > 0 && button(2) == 0, "two buttons");
    check(nxuipanel_rebuilds() == 1, "built once");

    /* The panel's own @Bind field drives the view */
    click(0);
    click(0);
    click(0);
    check_text(label(), "Count: 3", "count after three clicks");
    check(label() == first, "the label widget was kept");
    check(nxuipanel_rebuilds() == 4, "one build per click");
    click(1);
    check_text(label(), "Count: 0", "count after reset");
    click(1);
    check(nxuipanel_rebuilds() == 6, "reset of an unchanged count still counts as a write");

    /* A second panel run is refused: one window per application */
    int64_t errors = nxui_error_count();
    check(nxuipanel_open() == -1, "a second run is refused");
    check(nxui_error_count() == errors, "the refusal is not an NxUI error");
    check_text(label(), "Count: 0", "the first panel is untouched");

    /* ---- a drag on the pad: pointer events drive @Bind state ---- */
    check(nxui_host_test_layout(win) == 0, "layout");
    nxui_handle_t pad0 = pad();
    check_text(pad0, "pad idle 0", "pad at rest");
    int64_t actions = nxuipanel_pointer_actions();
    check(actions == 1, "one pointer action");
    int64_t rebuilds = nxuipanel_rebuilds();
    check(pad_event(NXUI_POINTER_DOWN, 4, 3, 0, NXUI_POINTER_MOUSE) == 1, "press on the pad");
    check_text(pad(), "pad 4,3", "pad after the press");
    check(pad_event(NXUI_POINTER_MOVE, 9, 5, 0, NXUI_POINTER_MOUSE) == 1, "drag");
    check_text(pad(), "pad 9,5", "pad follows the drag");
    /* The view was built again after each event; the pad is the same widget
     * and the press is still followed, far outside the pad too */
    check(pad() == pad0, "the pad widget was kept during the drag");
    check(pad_event(NXUI_POINTER_MOVE, -30, 400, 0, NXUI_POINTER_MOUSE) == 1, "drag outside the pad");
    check_text(pad(), "pad -30,400", "pad follows outside its bounds");
    check(pad_event(NXUI_POINTER_UP, 1, 1, 0, NXUI_POINTER_MOUSE) == 1, "release");
    check_text(pad(), "pad idle 1", "pad after the release");
    check(nxuipanel_rebuilds() == rebuilds + 4, "one build per pointer event");
    check(nxuipanel_pointer_actions() == actions, "the pointer action was replaced, not added");
    check(pad_event(NXUI_POINTER_MOVE, 2, 2, 0, NXUI_POINTER_MOUSE) == 0, "a move without a press is not reported");
    check_text(pad(), "pad idle 1", "pad unchanged");

    /* A finger does the same */
    check(pad_event(NXUI_POINTER_DOWN, 2, 2, 7, NXUI_POINTER_TOUCH) == 1, "finger down");
    check_text(pad(), "pad 2,2", "pad under the finger");
    check(pad_event(NXUI_POINTER_CANCEL, 0, 0, 7, NXUI_POINTER_TOUCH) == 1, "the finger press is cancelled");
    check_text(pad(), "pad idle 1", "a cancelled drag does not count");

    /* The buttons below still work after all that */
    click(0);
    check_text(label(), "Count: 1", "the + button still works");

    check(nxuipanel_failures() == 0, "the view code saw no failed NxUI call");
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
