/*
 * NeolyxOS nxuitest - an NxUI app in its own window
 *
 * Checks docs/desktop/proposals/libnxwindow.md (week 4, step 2): NxUI, the
 * UI layer REOX apps use, runs in a window on the desktop's window server
 * through libnxwindow. This program uses the NxUI C API (sdk/nxui/nxui.h)
 * exactly as REOX code does, so it needs no REOX compiler:
 *
 *   - builds a window with a title label, a status label, a 3x2 grid of
 *     buttons and a "keys" label, and makes it resizable;
 *   - checks NxUI's handle validation (bad handles are refused);
 *   - checks that a handler registration with a bad handle, no handler or
 *     a negative token is refused;
 *   - runs it with nxui_run: the window server draws the title bar and the
 *     close button; the first five buttons use the older action ids and
 *     call rx_ui_on_action, the sixth has its own handler
 *     (nxui_button_on_click); both update the status label. Typed keys go
 *     to the window's handler (nxui_window_on_key) and show in the keys
 *     label;
 *   - nxui_run returns when the window is closed; the test then checks
 *     that no bridge error happened during the run.
 *
 * Output: "[NXUITEST] PASS/FAIL ..." lines, the actions and keys it saw,
 * and "[NXUITEST] RESULT: PASS" or "RESULT: FAIL". Exit code 0 or 1.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdbool.h>
#include "nxsyscall.h"
#include "nxui.h"

static int g_failed;
static nxui_handle_t g_status, g_keys;
static int64_t g_clicks, g_keycount;
static char g_typed[24];
static int g_typed_len;

static void say(const char *a, int64_t v, const char *b) {
    char line[160];
    int n = 0;
    const char *p = "[NXUITEST] ";
    while (*p && n < 150) line[n++] = *p++;
    while (a && *a && n < 150) line[n++] = *a++;
    if (v != INT64_MIN) {
        char d[24];
        int k = 0;
        uint64_t u = v < 0 ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
        do { d[k++] = (char)('0' + u % 10); u /= 10; } while (u && k < 22);
        if (v < 0 && n < 150) line[n++] = '-';
        while (k > 0 && n < 150) line[n++] = d[--k];
    }
    while (b && *b && n < 150) line[n++] = *b++;
    line[n++] = '\n';
    line[n] = '\0';
    nx_debug_print(line);
}

static void check(int ok, const char *what, int64_t got) {
    say(ok ? "PASS " : "FAIL ", INT64_MIN, what);
    say("  got ", got, "");
    if (!ok) g_failed = 1;
}

/* Called by NxUI when a button with an action id is clicked */
void rx_ui_on_action(int64_t action) {
    g_clicks++;
    say("action ", action, "");
    const char *s = nxui_concat("Button ", nxui_format_number((double)action, 0));
    s = nxui_concat(s, ", clicks ");
    s = nxui_concat(s, nxui_format_number((double)g_clicks, 0));
    nxui_label_set_text(g_status, s);
}

/* The sixth button's own handler; the token must come back unchanged */
#define SIX_TOKEN 600
static int64_t g_six_clicks, g_bad_tokens;
static void on_six(int64_t token) {
    g_clicks++;
    g_six_clicks++;
    if (token != SIX_TOKEN) g_bad_tokens++;
    say("handler, token ", token, "");
    nxui_label_set_text(g_status, nxui_concat("Six (own handler), clicks ",
                                              nxui_format_number((double)g_clicks, 0)));
}

/* The window has its own key handler, so NxUI must not call this hook */
static int64_t g_hook_keys;
void rx_ui_on_key(int64_t key) {
    (void)key;
    g_hook_keys++;
}

/* The window's key handler: called by NxUI for every typed character */
#define KEY_TOKEN 7
static void on_key(int64_t token, int64_t key) {
    if (token != KEY_TOKEN) g_bad_tokens++;
    g_keycount++;
    say("key ", key, "");
    if (key >= 32 && key < 127) {
        if (g_typed_len >= (int)sizeof(g_typed) - 1) g_typed_len = 0;
        g_typed[g_typed_len++] = (char)key;
        g_typed[g_typed_len] = '\0';
        nxui_label_set_text(g_keys, nxui_concat("Keys: ", g_typed));
    }
}

int main(void) {
    say("started, PID ", syscall0(SYS_GETPID), "");

    /* Handle validation: each bad call is refused (and logged by NxUI) */
    check(nxui_window_set_resizable(0, true) == -1, "a zero window handle is refused", 0);
    check(nxui_window_set_resizable(0x700000001LL, true) == -1, "a stale window handle is refused", 0);

    nxui_handle_t win = nxui_window_create("NxUI test", 360, 300);
    check(win > 0, "nxui_window_create", win);
    if (win <= 0) { say("RESULT: FAIL", INT64_MIN, ""); return 1; }
    nxui_handle_t lbl = nxui_label_create("x");
    check(nxui_window_set_resizable(lbl, true) == -1, "a label is not a window", 0);
    check(nxui_window_set_resizable(win, true) == 0, "nxui_window_set_resizable", 0);
    int64_t baseline = nxui_error_count();

    nxui_handle_t root = nxui_vstack(10);
    nxui_widget_set_background(root, 0x1C2230);
    nxui_handle_t title = nxui_label_create("NxUI in its own window");
    nxui_label_set_font_size(title, 18);
    nxui_label_set_color(title, 0xF0F0F0);
    g_status = nxui_label_create("Click a button");
    nxui_label_set_color(g_status, 0x9FD0FF);
    nxui_handle_t grid = nxui_grid(3, 8);
    nxui_grid_set_cell_size(grid, 100, 44);
    static const char *names[6] = { "One", "Two", "Three", "Four", "Five", "Six" };
    for (int i = 0; i < 6; i++) {
        nxui_handle_t b = nxui_button_create(names[i]);
        if (i < 5) {
            nxui_button_set_action(b, i + 1);
        } else {
            int64_t before = nxui_error_count();
            check(nxui_button_on_click(0, on_six, SIX_TOKEN) == -1, "on_click: a zero handle is refused", 0);
            check(nxui_button_on_click(win, on_six, SIX_TOKEN) == -1, "on_click: a window is not a button", 0);
            check(nxui_button_on_click(b, 0, SIX_TOKEN) == -1, "on_click: no handler is refused", 0);
            check(nxui_button_on_click(b, on_six, -1) == -1, "on_click: a negative token is refused", 0);
            check(nxui_error_count() == before + 4, "each refusal is counted", nxui_error_count() - before);
            check(nxui_button_on_click(b, on_six, SIX_TOKEN) == 0, "nxui_button_on_click", 0);
        }
        nxui_button_set_colors(b, i % 2 ? 0x3A4A6A : 0x5A3A6A, 0xFFFFFF);
        nxui_add(grid, b);
    }
    g_keys = nxui_label_create("Keys: ");
    nxui_label_set_color(g_keys, 0xE0C080);
    nxui_add(root, title);
    nxui_add(root, g_status);
    nxui_add(root, grid);
    nxui_add(root, g_keys);
    nxui_window_set_root(win, root);
    nxui_window_set_background(win, 0x1C2230);
    {
        int64_t before = nxui_error_count();
        check(nxui_window_on_key(lbl, on_key, KEY_TOKEN) == -1, "on_key: a label is not a window", 0);
        check(nxui_window_on_key(win, 0, KEY_TOKEN) == -1, "on_key: no handler is refused", 0);
        check(nxui_window_on_key(win, on_key, -1) == -1, "on_key: a negative token is refused", 0);
        check(nxui_error_count() == before + 3, "each refusal is counted", nxui_error_count() - before);
        check(nxui_window_on_key(win, on_key, KEY_TOKEN) == 0, "nxui_window_on_key", 0);
        baseline += 7;   /* the refusals above and at the sixth button */
    }
    check(nxui_error_count() == baseline, "the UI builds without errors", nxui_error_count() - baseline);

    say("window open: click the buttons, type, resize it, then close it", INT64_MIN, "");
    int64_t run_errors = nxui_run(win);
    check(run_errors == 0, "nxui_run: no bridge errors during the run", run_errors);
    say("clicks seen ", g_clicks, "");
    say("keys seen ", g_keycount, "");
    say("clicks on the sixth button ", g_six_clicks, "");
    check(g_bad_tokens == 0, "every handler got its own token back", g_bad_tokens);
    check(g_hook_keys == 0, "rx_ui_on_key is not called for a window with a key handler", g_hook_keys);

    say(g_failed ? "RESULT: FAIL" : "RESULT: PASS", INT64_MIN, "");
    return g_failed ? 1 : 0;
}
