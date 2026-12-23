/*
 * nxuiview host test
 *
 * Runs the REOX app's view code (nxuiview.rx, compiled to C) on the
 * development host against the real NxUI (sdk/nxui/nxui.c, built with
 * -DNXUI_HOST_TEST) and the host nxrender library.  There is no window
 * server here, so clicks, the update after them and window resizes are
 * given to NxUI directly; from there they take the same path as on
 * NeolyxOS.  The test looks at the widgets NxUI really holds: which ones
 * were kept, changed, added and freed.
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
int64_t nxui_host_test_resize(nxui_handle_t window, int64_t width, int64_t height);
nxui_handle_t nxui_host_test_child_at(nxui_handle_t container, int64_t index);

/* nxuiview.rx */
extern bool nxuiview_build(void);
extern int64_t nxuiview_window(void);
extern int64_t nxuiview_root(void);
extern int64_t nxuiview_count(void);
extern int64_t nxuiview_quiet_clicks(void);
extern int64_t nxuiview_rebuilds(void);
extern int64_t nxuiview_failures(void);
extern int64_t nxuiview_actions(void);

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

/* The widgets of the window, read from NxUI: root > [count label, button
 * row > 5 buttons, row labels...] */
enum { PLUS = 0, MINUS = 1, ROW_PLUS = 2, ROW_MINUS = 3, QUIET = 4 };

static nxui_handle_t count_label(void) { return nxui_host_test_child_at(nxuiview_root(), 0); }
static nxui_handle_t button_row(void) { return nxui_host_test_child_at(nxuiview_root(), 1); }
static nxui_handle_t button(int which) { return nxui_host_test_child_at(button_row(), which); }
static nxui_handle_t row_label(int i) { return nxui_host_test_child_at(nxuiview_root(), 2 + i); }

static int row_count(void) {
    int n = 0;
    while (n < 64 && row_label(n) > 0) n++;
    return n;
}

/* Click, then let NxUI run the update that follows the events of a turn. */
static void click(int which) {
    check(nxui_host_test_click(button(which)) == 0, "click reaches a button");
    check(nxui_host_test_update(nxuiview_window()) == 0, "update after the click");
}

static void expect_stale(nxui_handle_t label, const char* what) {
    int64_t before = nxui_error_count();
    check(nxui_label_set_text(label, "x") == -1 && nxui_error_count() == before + 1, what);
}

int main(void) {
    check(nxuiview_build(), "the window builds");
    int64_t errors = nxui_error_count();
    check(errors == 0, "building logs no error");
    nxui_handle_t win = nxuiview_window();

    /* ---- the first description is on screen ---- */
    nxui_handle_t root0 = nxuiview_root();
    nxui_handle_t count0 = count_label();
    nxui_handle_t buttons0 = button_row();
    nxui_handle_t plus0 = button(PLUS);
    nxui_handle_t row0 = row_label(0);
    nxui_handle_t row1 = row_label(1);
    check(root0 > 0 && count0 > 0 && buttons0 > 0 && plus0 > 0, "root, count label and buttons exist");
    check_text(count0, "Count: 0", "first count");
    check_text(row0, "row 0", "first row");
    check_text(row1, "row 1", "second row");
    check(row_count() == 2, "two rows at the start");
    check(button(QUIET) > 0 && nxui_host_test_child_at(button_row(), 5) == 0, "five buttons");
    check(nxuiview_rebuilds() == 1, "built once");
    int64_t actions0 = nxuiview_actions();
    check(actions0 == 5, "five click actions");

    /* ---- a click changes state; the widgets follow at the update ---- */
    check(nxui_host_test_click(plus0) == 0, "click +");
    check(nxuiview_count() == 1, "the click changed the state");
    check_text(count0, "Count: 0", "label before the update");
    check(nxui_host_test_update(win) == 0, "update");
    check_text(count0, "Count: 1", "label after the update");
    check(nxuiview_rebuilds() == 2, "built again after the change");

    /* Every widget was kept: only the label's text changed */
    check(nxuiview_root() == root0 && count_label() == count0 && button_row() == buttons0 &&
          button(PLUS) == plus0 && row_label(0) == row0 && row_label(1) == row1,
          "all widgets kept across the update");
    check(nxuiview_actions() == actions0, "no new click actions");

    /* ---- nothing changed: nothing is built ---- */
    check(nxui_host_test_update(win) == 0, "update with no change");
    check(nxuiview_rebuilds() == 2, "not built without a change");
    click(QUIET);
    check(nxuiview_quiet_clicks() == 1, "the quiet click ran");
    check(nxuiview_rebuilds() == 2, "a write to a field that is not bound builds nothing");

    /* ---- the kept buttons run the newest actions ---- */
    click(PLUS);
    click(PLUS);
    click(MINUS);
    check_text(count_label(), "Count: 2", "count after + + -");
    check(nxuiview_rebuilds() == 5, "one build per changing click");

    /* ---- rows come ---- */
    click(ROW_PLUS);
    check(row_count() == 3, "a third row");
    check_text(row_label(2), "row 2", "third row text");
    check(row_label(0) == row0 && row_label(1) == row1 && count_label() == count0, "earlier widgets kept when a row is added");
    nxui_handle_t row2 = row_label(2);

    /* ---- and go: their widgets are freed, their handles stale ---- */
    click(ROW_MINUS);
    click(ROW_MINUS);
    check(row_count() == 1, "one row left");
    check(row_label(0) == row0, "the first row is the same widget");
    expect_stale(row2, "the third row's handle is stale");
    expect_stale(row1, "the second row's handle is stale");
    errors = nxui_error_count();
    click(ROW_MINUS);
    click(ROW_MINUS);                      /* already at zero: no change */
    check(row_count() == 0, "no rows left");
    check(nxuiview_count() == 2, "count untouched by the rows");
    click(ROW_PLUS);
    check_text(row_label(0), "row 0", "a row again");

    /* ---- a wider window: the root becomes a row ---- */
    int64_t rebuilds = nxuiview_rebuilds();
    check(nxui_host_test_resize(win, 800, 360) == 0, "resize to a regular width");
    check(nxui_host_test_update(win) == 0, "update after the resize");
    check(nxuiview_rebuilds() == rebuilds + 1, "built again for the new width class");
    nxui_handle_t root1 = nxuiview_root();
    check(root1 > 0 && root1 != root0, "a new root widget");
    errors = nxui_error_count();
    check(nxui_add(root0, root1) == -1 && nxui_error_count() == errors + 1, "the old root is freed");
    expect_stale(count0, "the old count label is freed");
    expect_stale(row0, "the old first row is freed");
    check_text(count_label(), "Count: 2", "count kept across the new root");
    check_text(row_label(0), "row 0", "row kept across the new root");
    /* The new root is made before the old one is given up, so for that
     * moment both hold click actions: at most twice as many, and no more
     * after that however often the root changes. */
    int64_t actions1 = nxuiview_actions();
    check(actions1 <= 2 * actions0, "at most two sets of click actions");
    click(PLUS);
    check_text(count_label(), "Count: 3", "the new + button works");

    /* A resize inside the same width class builds nothing */
    rebuilds = nxuiview_rebuilds();
    check(nxui_host_test_resize(win, 900, 400) == 0, "resize within the class");
    check(nxui_host_test_update(win) == 0, "update after it");
    check(nxuiview_rebuilds() == rebuilds, "not built for the same width class");
    check(nxuiview_root() == root1, "root kept");

    /* ---- many changes of root: nothing piles up ---- */
    errors = nxui_error_count();
    bool swaps_ok = true;
    for (int i = 0; i < 300 && swaps_ok; i++) {
        swaps_ok = nxui_host_test_resize(win, (i % 2) ? 800 : 320, 360) == 0 &&
                   nxui_host_test_update(win) == 0 &&
                   nxuiview_root() > 0;
    }
    check(swaps_ok, "300 changes of width class");
    check(nxui_error_count() == errors, "no NxUI error in 300 root changes");
    check(nxuiview_actions() == actions1, "the action table did not grow");
    click(PLUS);
    check_text(count_label(), "Count: 4", "still working after the root changes");
    check(row_count() == 1, "still one row");

    /* ---- many rows come and go ---- */
    errors = nxui_error_count();
    for (int i = 0; i < 40; i++) click(ROW_PLUS);
    check(row_count() == 41, "41 rows");
    check_text(row_label(40), "row 40", "last row text");
    for (int i = 0; i < 41; i++) click(ROW_MINUS);
    check(row_count() == 0, "all rows gone");
    check(nxui_error_count() == errors, "no NxUI error while rows came and went");

    check(nxuiview_failures() == 0, "the view code saw no failed NxUI call");

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
