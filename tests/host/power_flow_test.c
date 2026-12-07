/*
 * Host unit test for the Shut Down / Restart flow (desktop/shell/power_flow.c):
 * states, buttons, what reaches the kernel call, and that a flush failure
 * is shown to the user and never turns the machine off by itself.
 *
 * Build and run on the development machine:
 *   gcc -std=c11 -Wall -Wextra -Idesktop/include -o /tmp/power_flow_test \
 *       tests/host/power_flow_test.c desktop/shell/power_flow.c
 *   /tmp/power_flow_test
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>
#include "power_flow.h"

static int g_fail, g_pass;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; printf("  FAIL: %s (line %d)\n", msg, __LINE__); } \
} while (0)

/* Fake kernel call: records arguments, returns a scripted result */
static int g_calls, g_last_restart;
static uint32_t g_last_flags;
static int64_t g_results[4];
static int64_t fake_call(int restart, uint32_t flags) {
    int i = g_calls < 4 ? g_calls : 3;
    g_calls++;
    g_last_restart = restart;
    g_last_flags = flags;
    return g_results[i];
}
static void script(int64_t a, int64_t b) {
    g_calls = 0; g_last_restart = -1; g_last_flags = 0xFFFF;
    g_results[0] = a; g_results[1] = b; g_results[2] = b; g_results[3] = b;
}

/* Press the button with this id in the current state; 0 if it is not offered */
static int press(pf_t *pf, pf_button_t id) {
    const char *labels[PF_MAX_BUTTONS];
    pf_button_t ids[PF_MAX_BUTTONS];
    int def = -1;
    int n = pf_buttons(pf, labels, ids, &def);
    for (int i = 0; i < n; i++) {
        if (ids[i] == id) { pf_choose(pf, id); return 1; }
    }
    return 0;
}

static int default_button(const pf_t *pf, pf_button_t *id) {
    const char *labels[PF_MAX_BUTTONS];
    pf_button_t ids[PF_MAX_BUTTONS];
    int def = -1;
    int n = pf_buttons(pf, labels, ids, &def);
    if (n <= 0 || def < 0 || def >= n) return 0;
    *id = ids[def];
    return 1;
}

static void test_cancel(void) {
    pf_t pf;
    pf_init(&pf);
    CHECK(!pf_visible(&pf), "hidden at start");
    pf_open(&pf, 0);
    CHECK(pf.state == PF_CONFIRM && pf_visible(&pf), "open asks first");
    CHECK(strcmp(pf_title(&pf), "Shut down now?") == 0, "shutdown title");
    script(0, 0);
    CHECK(pf_tick(&pf, fake_call) == 0 && g_calls == 0, "nothing happens while asking");
    CHECK(press(&pf, PF_BTN_CANCEL) && pf.state == PF_HIDDEN, "Cancel closes");
    CHECK(g_calls == 0, "Cancel never calls the kernel");

    pf_open(&pf, 1);
    pf_escape(&pf);
    CHECK(pf.state == PF_HIDDEN, "Esc closes");
}

static void test_shutdown_calls_after_one_frame(void) {
    pf_t pf;
    pf_init(&pf);
    pf_open(&pf, 0);
    script(-1, -1);                                     /* -EPERM */
    CHECK(press(&pf, PF_BTN_GO) && pf.state == PF_WORKING, "Shut Down starts");
    pf_escape(&pf);
    CHECK(pf.state == PF_WORKING, "Esc ignored while working");
    pf_open(&pf, 1);
    CHECK(pf.state == PF_WORKING && pf.restart == 0, "reopen ignored while working");
    char msg[200];
    pf_message(&pf, msg, sizeof msg);
    CHECK(strstr(msg, "Saving files") != NULL, "working frame says files are being saved");
    CHECK(pf_tick(&pf, fake_call) == 0 && g_calls == 0, "first frame only draws");
    CHECK(pf_tick(&pf, fake_call) == 1 && g_calls == 1, "second frame calls");
    CHECK(g_last_restart == 0 && g_last_flags == 0, "shutdown without force");
    CHECK(pf.state == PF_ERROR, "a returned call is an error");
    pf_message(&pf, msg, sizeof msg);
    CHECK(strstr(msg, "did not allow") != NULL, "EPERM explained");
    pf_button_t d;
    CHECK(default_button(&pf, &d) && d == PF_BTN_OK, "error has OK");
    CHECK(press(&pf, PF_BTN_OK) && pf.state == PF_HIDDEN, "OK closes");
    CHECK(pf_tick(&pf, fake_call) == 0 && g_calls == 1, "no more calls once closed");
}

static void test_flush_failure_asks(void) {
    pf_t pf;
    pf_init(&pf);
    pf_open(&pf, 0);
    script(-5, -5);                                     /* -EIO, then -EIO again */
    press(&pf, PF_BTN_GO);
    pf_tick(&pf, fake_call);
    pf_tick(&pf, fake_call);
    CHECK(pf.state == PF_FLUSH_FAILED, "EIO asks the user");
    CHECK(strcmp(pf_title(&pf), "Some files could not be saved") == 0, "flush failure title");
    pf_button_t d;
    CHECK(default_button(&pf, &d) && d == PF_BTN_CANCEL, "Enter keeps the machine on");
    CHECK(pf_tick(&pf, fake_call) == 0 && g_calls == 1, "no call while asking");

    CHECK(press(&pf, PF_BTN_FORCE) && pf.state == PF_WORKING, "Shut Down Anyway starts again");
    pf_tick(&pf, fake_call);
    pf_tick(&pf, fake_call);
    CHECK(g_calls == 2 && g_last_flags == PF_POWER_FORCE, "second call forces");
    CHECK(pf.state == PF_ERROR, "a forced call that returns is an error, not another prompt");

    /* Cancel at the flush prompt */
    pf_open(&pf, 0);
    script(-5, 0);
    press(&pf, PF_BTN_GO);
    pf_tick(&pf, fake_call);
    pf_tick(&pf, fake_call);
    CHECK(press(&pf, PF_BTN_CANCEL) && pf.state == PF_HIDDEN && g_calls == 1, "Cancel after a flush failure");
}

static void test_restart(void) {
    pf_t pf;
    pf_init(&pf);
    pf_open(&pf, 1);
    CHECK(strcmp(pf_title(&pf), "Restart now?") == 0, "restart title");
    const char *labels[PF_MAX_BUTTONS];
    pf_button_t ids[PF_MAX_BUTTONS];
    int def;
    int n = pf_buttons(&pf, labels, ids, &def);
    CHECK(n == 2 && strcmp(labels[def], "Restart") == 0, "Restart is the primary button");
    script(-38, 0);                                     /* -ENOSYS */
    press(&pf, PF_BTN_GO);
    pf_tick(&pf, fake_call);
    pf_tick(&pf, fake_call);
    CHECK(g_last_restart == 1, "restart calls reboot");
    char msg[200];
    pf_message(&pf, msg, sizeof msg);
    CHECK(pf.state == PF_ERROR && strstr(msg, "cannot do it yet") != NULL, "ENOSYS explained");

    pf_open(&pf, 1);
    script(-5, 0);
    press(&pf, PF_BTN_GO);
    pf_tick(&pf, fake_call);
    pf_tick(&pf, fake_call);
    n = pf_buttons(&pf, labels, ids, &def);
    CHECK(n == 2 && strcmp(labels[1], "Restart Anyway") == 0, "Restart Anyway offered");
}

static void test_wrong_buttons_and_nulls(void) {
    pf_t pf;
    pf_init(&pf);
    pf_choose(&pf, PF_BTN_GO);
    CHECK(pf.state == PF_HIDDEN, "buttons ignored while hidden");
    pf_open(&pf, 0);
    pf_choose(&pf, PF_BTN_FORCE);
    CHECK(pf.state == PF_CONFIRM, "Force is not a confirm button");
    pf_choose(&pf, PF_BTN_GO);
    CHECK(pf_tick(&pf, NULL) == 0 && pf_tick(&pf, NULL) == 0 && pf.state == PF_ERROR,
          "no call function is an error, not a hang");
    pf_init(NULL); pf_open(NULL, 0); pf_choose(NULL, PF_BTN_OK); pf_escape(NULL);
    CHECK(pf_tick(NULL, fake_call) == 0 && !pf_visible(NULL), "NULL is safe");
    char tiny[8];
    pf_open(&pf, 0);
    pf_message(&pf, tiny, sizeof tiny);
    CHECK(strlen(tiny) == 7, "message cut to the buffer");
}

int main(void) {
    test_cancel();
    test_shutdown_calls_after_one_frame();
    test_flush_failure_asks();
    test_restart();
    test_wrong_buttons_and_nulls();
    printf("[power_flow_test] %d passed, %d failed\n", g_pass, g_fail);
    printf("RESULT: %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail ? 1 : 0;
}
