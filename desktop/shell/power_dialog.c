/*
 * NeolyxOS - Shut Down / Restart dialog (drawing and input)
 *
 * The flow itself (states, texts, what each button does) is power_flow.c.
 * This file draws it with nxglass_dialog over a dimmed screen, takes all
 * pointer and keyboard input while it is shown, and makes the kernel call
 * after the "Saving files..." frame is on screen.
 *
 * Spec: docs/kernel/proposals/shutdown-flush.md, section 5.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdint.h>
#include "../include/power_dialog.h"
#include "../include/power_flow.h"
#include "../include/nxglass.h"
#include "../include/nxui.h"
#include "../include/nxsyscall.h"

extern void serial_puts(const char *s);

#define SYS_REBOOT_NR    100
#define SYS_SHUTDOWN_NR  101

static pf_t g_pf;
static int  g_ready;
static nxc_rect_t g_rect;           /* dialog rect of the last frame */
static int  g_hover = -1, g_pressed = -1;

static void ensure_init(void) {
    if (!g_ready) { pf_init(&g_pf); g_ready = 1; }
}

static void log_rc(const char *what, int64_t rc) {
    char buf[24];
    int n = 0;
    uint64_t v = (uint64_t)(rc < 0 ? -rc : rc);
    char tmp[20];
    int t = 0;
    do { tmp[t++] = (char)('0' + (v % 10)); v /= 10; } while (v && t < 20);
    if (rc < 0) buf[n++] = '-';
    while (t > 0) buf[n++] = tmp[--t];
    buf[n] = '\0';
    serial_puts("[POWER] ");
    serial_puts(what);
    serial_puts(" returned ");
    serial_puts(buf);
    serial_puts("\n");
}

/* The kernel call. On success it does not return. */
static int64_t power_call(int restart, uint32_t flags) {
    serial_puts(restart ? "[POWER] Restart requested" : "[POWER] Shut down requested");
    serial_puts((flags & PF_POWER_FORCE) ? " (force)\n" : "\n");
    int64_t rc = syscall1(restart ? SYS_REBOOT_NR : SYS_SHUTDOWN_NR, (int64_t)flags);
    log_rc(restart ? "reboot" : "shutdown", rc);
    return rc;
}

void power_dialog_open(int restart) {
    ensure_init();
    pf_open(&g_pf, restart);
    g_hover = g_pressed = -1;
    serial_puts(restart ? "[POWER] Restart dialog opened\n" : "[POWER] Shut Down dialog opened\n");
}

void power_dialog_go(int restart) {
    power_dialog_open(restart);
    pf_choose(&g_pf, PF_BTN_GO);
}

int power_dialog_visible(void) {
    ensure_init();
    return pf_visible(&g_pf);
}

void power_dialog_render(nxc_canvas_t *c, float w, float h) {
    ensure_init();
    if (!c || !pf_visible(&g_pf)) return;

    char msg[200];
    pf_message(&g_pf, msg, (int)sizeof(msg));
    const char *labels[PF_MAX_BUTTONS];
    pf_button_t ids[PF_MAX_BUTTONS];
    int def = 0;
    int n = pf_buttons(&g_pf, labels, ids, &def);

    nxc_fill_rect(c, nxc_rect(0.0f, 0.0f, w, h), NXC_ARGB(110, 0, 0, 0));
    g_rect = nxglass_dialog_rect(w * 0.5f, h * 0.42f, msg);
    int icon = NXSYM_POWER;
    if (g_pf.state == PF_FLUSH_FAILED || g_pf.state == PF_ERROR) icon = NXSYM_WARNING;
    (void)nxglass_dialog(c, g_rect, icon, pf_title(&g_pf), msg, labels, n, def, g_hover, g_pressed);
}

void power_dialog_after_frame(void) {
    ensure_init();
    if (pf_tick(&g_pf, power_call)) g_hover = g_pressed = -1;
}

static void choose_index(int i) {
    const char *labels[PF_MAX_BUTTONS];
    pf_button_t ids[PF_MAX_BUTTONS];
    int def = 0;
    int n = pf_buttons(&g_pf, labels, ids, &def);
    if (i < 0 || i >= n) return;
    pf_choose(&g_pf, ids[i]);
}

int power_dialog_handle_mouse(int x, int y, uint8_t buttons, uint8_t prev_buttons) {
    ensure_init();
    if (!pf_visible(&g_pf)) return 0;
    const char *labels[PF_MAX_BUTTONS];
    pf_button_t ids[PF_MAX_BUTTONS];
    int def = 0;
    int n = pf_buttons(&g_pf, labels, ids, &def);
    int at = n > 0 ? nxglass_dialog_button_at(g_rect, labels, n, x, y) : -1;
    int press = (buttons & 0x01) && !(prev_buttons & 0x01);
    int release = !(buttons & 0x01) && (prev_buttons & 0x01);
    g_hover = at;
    if (press) g_pressed = at;
    if (release) {
        if (at >= 0 && at == g_pressed) choose_index(at);
        g_pressed = -1;
    }
    return 1;                       /* modal: nothing under it gets the pointer */
}

int power_dialog_handle_key(uint8_t scancode, uint8_t pressed) {
    ensure_init();
    if (!pf_visible(&g_pf)) return 0;
    /* Let NX key releases through so the shell never thinks NX is held */
    if (!pressed && (scancode == 0x5B || scancode == 0x5C)) return 0;
    if (!pressed) return 1;
    if (scancode == 0x01) {                         /* Esc */
        pf_escape(&g_pf);
    } else if (scancode == 0x1C) {                  /* Enter: the default button */
        const char *labels[PF_MAX_BUTTONS];
        pf_button_t ids[PF_MAX_BUTTONS];
        int def = 0;
        if (pf_buttons(&g_pf, labels, ids, &def) > 0) choose_index(def);
    }
    return 1;                       /* modal: swallow every other key */
}
