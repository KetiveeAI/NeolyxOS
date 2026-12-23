/*
 * nxuirx host test
 *
 * Runs the REOX app's window code (nxuirx.rx, compiled to C) on the
 * development host against the real NxUI (sdk/nxui/nxui.c, built with
 * -DNXUI_HOST_TEST) and the host nxrender library.  There is no window
 * server here, so clicks and keys are given to NxUI directly; from there
 * they take the same path as on NeolyxOS: NxUI -> the function and token
 * the `nxui` module registered -> the application's action.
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
int64_t nxui_host_test_key(nxui_handle_t window, int64_t key);

/* nxuirx.rx */
extern bool nxuirx_build(void);
extern int64_t nxuirx_window(void);
extern int64_t nxuirx_count_label(void);
extern int64_t nxuirx_plus(void);
extern int64_t nxuirx_minus(void);
extern int64_t nxuirx_reset(void);

static int g_checks, g_failures;

static void expect_count(const char* what, const char* want) {
    const char* got = nxui_label_get_text(nxuirx_count_label());
    g_checks++;
    if (!got || strcmp(got, want) != 0) {
        g_failures++;
        printf("FAIL %s: count shows '%s', expected '%s'\n", what, got ? got : "(null)", want);
    }
}

static void expect(const char* what, bool ok) {
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL %s\n", what);
    }
}

static void click(int64_t button, int times) {
    for (int i = 0; i < times; i++) {
        expect("a click is delivered", nxui_host_test_click(button) == 0);
    }
}

int main(void) {
    expect("the window is built", nxuirx_build());
    expect("building it caused no NxUI error", nxui_error_count() == 0);
    if (g_failures) { printf("%d checks, %d failures\n", g_checks, g_failures); return 1; }

    expect_count("at the start", "0");
    click(nxuirx_plus(), 3);
    expect_count("after three clicks on +", "3");
    click(nxuirx_minus(), 5);
    expect_count("after five clicks on -", "-2");
    click(nxuirx_reset(), 1);
    expect_count("after Reset", "0");

    /* Each button runs its own action: the three share one counter */
    click(nxuirx_plus(), 1);
    click(nxuirx_minus(), 1);
    click(nxuirx_plus(), 2);
    expect_count("after + - + +", "2");

    /* Keys go to the window's action */
    int64_t win = nxuirx_window();
    expect("a key is delivered", nxui_host_test_key(win, '+') == 0);
    expect("a key is delivered", nxui_host_test_key(win, '+') == 0);
    expect_count("after typing + +", "4");
    expect("a key is delivered", nxui_host_test_key(win, '-') == 0);
    expect_count("after typing -", "3");
    expect("a key is delivered", nxui_host_test_key(win, 'x') == 0);
    expect_count("an unused key changes nothing", "3");
    expect("a key is delivered", nxui_host_test_key(win, 'r') == 0);
    expect_count("after typing r", "0");

    /* Many clicks: the action table is not touched by a click */
    click(nxuirx_plus(), 1000);
    expect_count("after 1000 clicks on +", "1000");

    expect("no NxUI error so far", nxui_error_count() == 0);

    /* NxUI refuses what is not a button or a window, and counts it */
    expect("a label cannot be clicked", nxui_host_test_click(nxuirx_count_label()) == -1);
    expect("a button takes no keys", nxui_host_test_key(nxuirx_plus(), '+') == -1);
    expect("both refusals were counted", nxui_error_count() == 2);
    expect_count("the refused calls changed nothing", "1000");

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
