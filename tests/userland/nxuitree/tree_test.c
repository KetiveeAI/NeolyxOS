/*
 * NxUI widget tree host test
 *
 * Changing the widget tree while an application runs: nxui_insert,
 * nxui_remove, nxui_widget_destroy, replacing a window's root, the update
 * handler and the resize handler. Runs the real NxUI (sdk/nxui/nxui.c,
 * built with -DNXUI_HOST_TEST) on the host nxrender library, under the
 * address and undefined-behaviour checkers: a widget freed twice, used
 * after it was freed or never freed fails the run.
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

static int g_checks, g_failures;

static void check(bool ok, const char* what) {
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL %s\n", what);
    }
}

static void check2(bool ok, const char* what, const char* detail) {
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL %s: %s\n", what, detail);
    }
}

/* `call` must fail with -1 and log exactly one error. */
#define REFUSED(call, what) do { \
    int64_t before_ = nxui_error_count(); \
    int64_t r_ = (call); \
    check2(r_ == -1, (what), "must return -1"); \
    check2(nxui_error_count() == before_ + 1, (what), "must log one error"); \
} while (0)

/* `call` must succeed (0) and log nothing. */
#define OK(call, what) do { \
    int64_t before_ = nxui_error_count(); \
    int64_t r_ = (call); \
    check2(r_ == 0, (what), "must return 0"); \
    check2(nxui_error_count() == before_, (what), "must log nothing"); \
} while (0)

static void expect_children(nxui_handle_t container, const nxui_handle_t* want, int n, const char* what) {
    for (int i = 0; i < n; i++) {
        check(nxui_host_test_child_at(container, i) == want[i], what);
    }
    check(nxui_host_test_child_at(container, n) == 0, what);
}

/* A stale handle is refused by every call that takes it. */
static void expect_stale_label(nxui_handle_t label, const char* what) {
    REFUSED(nxui_label_set_text(label, "x"), what);
}

/* ---- handlers ---- */

static nxui_handle_t g_win, g_root, g_victim, g_spare;
static int64_t g_click_results[4];
static int g_clicks;

static void on_click_tries_to_change_the_tree(int64_t token) {
    (void)token;
    g_clicks++;
    g_click_results[0] = nxui_remove(g_root, g_victim);
    g_click_results[1] = nxui_widget_destroy(g_spare);
    g_click_results[2] = nxui_insert(g_root, g_spare, 0);
    g_click_results[3] = nxui_window_set_root(g_win, g_spare);
}

static int g_updates;
static int64_t g_update_token;
static nxui_handle_t g_update_container, g_update_remove;
static int64_t g_update_results[2];

static void on_update(int64_t token) {
    g_updates++;
    g_update_token = token;
    if (g_update_remove) {
        g_update_results[0] = nxui_remove(g_update_container, g_update_remove);
        g_update_results[1] = nxui_widget_destroy(g_update_remove);
        g_update_remove = 0;
    }
}

static int g_resizes;
static int64_t g_resize_token, g_resize_w, g_resize_h;

static void on_resize(int64_t token, int64_t width, int64_t height) {
    g_resizes++;
    g_resize_token = token;
    g_resize_w = width;
    g_resize_h = height;
}

int main(void) {
    int64_t baseline = nxui_error_count();

    g_win = nxui_window_create("tree", 300, 200);
    g_root = nxui_vstack(4);
    check(g_win > 0 && g_root > 0, "window and root created");
    check(nxui_window_width(g_win) == 300 && nxui_window_height(g_win) == 200, "window size before run");

    /* ---- insert: front, middle, end ---- */
    nxui_handle_t a = nxui_label_create("a");
    nxui_handle_t b = nxui_label_create("b");
    nxui_handle_t c = nxui_label_create("c");
    nxui_handle_t d = nxui_button_create("d");
    OK(nxui_add(g_root, b), "add b");
    OK(nxui_insert(g_root, a, 0), "insert a at the front");
    OK(nxui_insert(g_root, d, 2), "insert d at the end");
    OK(nxui_insert(g_root, c, 2), "insert c in the middle");
    expect_children(g_root, (nxui_handle_t[]){ a, b, c, d }, 4, "order after inserts");

    REFUSED(nxui_insert(g_root, a, 0), "insert a child that has a parent");
    nxui_handle_t loose = nxui_label_create("loose");
    REFUSED(nxui_insert(g_root, loose, 5), "insert past the end");
    REFUSED(nxui_insert(g_root, loose, -1), "insert at a negative index");
    REFUSED(nxui_insert(a, loose, 0), "insert into a label");
    REFUSED(nxui_insert(g_root, g_win, 0), "insert a window");
    REFUSED(nxui_insert(g_root, g_root, 0), "insert a container into itself");
    expect_children(g_root, (nxui_handle_t[]){ a, b, c, d }, 4, "order after refused inserts");

    /* ---- a cycle: the outer container cannot go into its own child ---- */
    nxui_handle_t outer = nxui_vstack(0);
    nxui_handle_t inner = nxui_hstack(0);
    nxui_handle_t innermost = nxui_grid(2, 0);
    OK(nxui_add(outer, inner), "add inner to outer");
    OK(nxui_add(inner, innermost), "add innermost to inner");
    REFUSED(nxui_insert(innermost, outer, 0), "insert a container into its own descendant");

    /* ---- remove ---- */
    REFUSED(nxui_remove(g_root, loose), "remove a widget that is not a child");
    REFUSED(nxui_remove(outer, innermost), "remove a grandchild from the wrong container");
    OK(nxui_remove(g_root, b), "remove b");
    expect_children(g_root, (nxui_handle_t[]){ a, c, d }, 3, "order after remove");
    REFUSED(nxui_remove(g_root, b), "remove b twice");
    OK(nxui_label_set_text(b, "still alive"), "a removed widget stays usable");
    OK(nxui_insert(g_root, b, 3), "insert b again at the end");
    expect_children(g_root, (nxui_handle_t[]){ a, c, d, b }, 4, "order after re-insert");

    /* ---- destroy ---- */
    REFUSED(nxui_widget_destroy(a), "destroy a widget that is in a container");
    REFUSED(nxui_widget_destroy(g_win), "destroy a window");
    REFUSED(nxui_widget_destroy(0), "destroy the zero handle");
    OK(nxui_widget_destroy(loose), "destroy a loose label");
    expect_stale_label(loose, "use of a destroyed label");
    REFUSED(nxui_widget_destroy(loose), "destroy twice");
    REFUSED(nxui_insert(g_root, loose, 0), "insert a destroyed widget");

    /* A tree: every handle in it goes stale, and nothing else does */
    nxui_handle_t deep_label = nxui_label_create("deep");
    nxui_handle_t deep_button = nxui_button_create("deep");
    OK(nxui_add(innermost, deep_label), "add a label three levels down");
    OK(nxui_add(innermost, deep_button), "add a button three levels down");
    REFUSED(nxui_widget_destroy(inner), "destroy a subtree that is still attached");
    OK(nxui_widget_destroy(outer), "destroy a three level tree");
    expect_stale_label(deep_label, "label in a destroyed tree");
    REFUSED(nxui_button_set_font_size(deep_button, 12), "button in a destroyed tree");
    REFUSED(nxui_add(inner, a), "container in a destroyed tree");
    REFUSED(nxui_add(innermost, a), "grid in a destroyed tree");
    REFUSED(nxui_add(outer, a), "the destroyed tree's top");
    OK(nxui_label_set_text(a, "a"), "a widget outside the destroyed tree");

    /* A freed slot is used again, and the old handle to it stays stale */
    nxui_handle_t reused = nxui_label_create("reused");
    check(reused > 0 && reused != loose && reused != deep_label, "a new widget gets a new handle");
    expect_stale_label(loose, "old handle after its slot was used again");
    OK(nxui_widget_destroy(reused), "destroy the new widget");

    /* ---- the window's root ---- */
    OK(nxui_window_set_root(g_win, g_root), "set the root");
    OK(nxui_window_set_root(g_win, g_root), "set the same root again");
    REFUSED(nxui_widget_destroy(g_root), "destroy the window's root");
    nxui_handle_t holder = nxui_vstack(0);
    REFUSED(nxui_add(holder, g_root), "add the window's root to a container");
    REFUSED(nxui_insert(holder, g_root, 0), "insert the window's root into a container");
    REFUSED(nxui_window_set_root(g_win, a), "a root that is in a container");
    nxui_handle_t other_win = nxui_window_create("other", 100, 100);
    REFUSED(nxui_window_set_root(other_win, g_root), "a root that belongs to another window");

    /* ---- a click handler cannot change the tree ---- */
    g_victim = c;
    g_spare = nxui_label_create("spare");
    OK(nxui_button_on_click(d, on_click_tries_to_change_the_tree, 1), "register the click handler");
    int64_t before = nxui_error_count();
    check(nxui_host_test_click(d) == 0 && g_clicks == 1, "click runs the handler");
    check(g_click_results[0] == -1 && g_click_results[1] == -1 && g_click_results[2] == -1 && g_click_results[3] == -1,
          "remove, destroy, insert and set_root are refused inside a click handler");
    check(nxui_error_count() == before + 4, "each refusal inside a click handler is logged");
    expect_children(g_root, (nxui_handle_t[]){ a, c, d, b }, 4, "tree unchanged by the click handler");
    OK(nxui_label_set_text(g_spare, "spare"), "the spare survived the click handler");

    /* ---- the update handler may ---- */
    REFUSED(nxui_on_update(NULL, 1), "update handler NULL");
    REFUSED(nxui_on_update(on_update, -1), "update handler with a negative token");
    OK(nxui_on_update(on_update, 77), "register the update handler");
    g_update_container = g_root;
    g_update_remove = c;
    OK(nxui_host_test_update(g_win), "run the update");
    check(g_updates == 1 && g_update_token == 77, "update handler called once with its token");
    check(g_update_results[0] == 0 && g_update_results[1] == 0, "remove and destroy work in the update handler");
    expect_children(g_root, (nxui_handle_t[]){ a, d, b }, 3, "tree after the update handler");
    expect_stale_label(c, "label destroyed in the update handler");
    OK(nxui_host_test_update(g_win), "run the update again");
    check(g_updates == 2, "update handler called again");

    /* ---- resize ---- */
    REFUSED(nxui_window_on_resize(g_win, NULL, 1), "resize handler NULL");
    REFUSED(nxui_window_on_resize(g_win, on_resize, -1), "resize handler with a negative token");
    REFUSED(nxui_window_on_resize(g_root, on_resize, 1), "resize handler on a widget");
    OK(nxui_window_on_resize(g_win, on_resize, 9), "register the resize handler");
    OK(nxui_host_test_resize(g_win, 640, 480), "resize the window");
    check(g_resizes == 1 && g_resize_token == 9 && g_resize_w == 640 && g_resize_h == 480, "resize handler gets token and size");
    check(nxui_window_width(g_win) == 640 && nxui_window_height(g_win) == 480, "window size after the resize");
    REFUSED(nxui_window_width(g_root), "width of a widget");

    /* ---- replacing the root frees the old one ---- */
    nxui_handle_t new_root = nxui_vstack(0);
    nxui_handle_t new_label = nxui_label_create("new");
    OK(nxui_add(new_root, new_label), "build the new root");
    OK(nxui_window_set_root(g_win, new_root), "replace the root");
    REFUSED(nxui_add(g_root, g_spare), "the old root is gone");
    expect_stale_label(a, "label in the old root");
    expect_stale_label(b, "second label in the old root");
    REFUSED(nxui_button_set_font_size(d, 12), "button in the old root");
    OK(nxui_label_set_text(new_label, "new"), "label in the new root");
    OK(nxui_label_set_text(g_spare, "spare"), "a loose widget survives the root change");

    /* ---- the table does not fill up: 4 x 512 widgets come and go ---- */
    before = nxui_error_count();
    bool cycle_ok = true;
    for (int i = 0; i < 2048 && cycle_ok; i++) {
        nxui_handle_t row = nxui_hstack(2);
        nxui_handle_t l = nxui_label_create("row");
        nxui_handle_t btn = nxui_button_create("x");
        cycle_ok = row > 0 && l > 0 && btn > 0 &&
                   nxui_add(row, l) == 0 && nxui_add(row, btn) == 0 &&
                   nxui_insert(new_root, row, 0) == 0 &&
                   nxui_remove(new_root, row) == 0 &&
                   nxui_widget_destroy(row) == 0;
    }
    check(cycle_ok, "2048 rows created, attached, removed and destroyed");
    check(nxui_error_count() == before, "no error in the create and destroy cycle");
    expect_children(new_root, (nxui_handle_t[]){ new_label }, 1, "tree after the cycle");

    /* Left alive on purpose: holder, g_spare, the two windows and the new
     * root. The handle table still points at them, so the leak checker
     * reports only widgets that were destroyed without being freed. */
    (void)holder;
    (void)baseline;

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
