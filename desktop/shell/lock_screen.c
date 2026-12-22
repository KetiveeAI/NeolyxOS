/*
 * NeolyxOS - lock screen and sign-in at boot: drawing, input, boot decision
 *
 * The rules (what unlocks, waits, wiping) are in lock_flow.c. This file
 * reads the store and the Setup marker at boot, draws the screen and passes
 * keys on. Typed characters come from the kernel keymap (the ascii byte of
 * the input event, Shift and Caps Lock applied), the same source Setup
 * uses, so every password Setup accepts can be typed here.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "../include/lock_screen.h"
#include "../include/lock_flow.h"
#include "../include/nxglass.h"
#include "../include/nxicons.h"
#include "../include/nxui.h"
#include "../include/nxsec_platform.h"
#include "../include/nxsyscall.h"

#define SC_ESC        0x01
#define SC_BACKSPACE  0x0E
#define SC_ENTER      0x1C

#define MARKER_PATH   "/System/Config/setup_complete.nlc"
#define MARKER_MAX    2048
#define CHECK_BUDGET_MS 8u          /* hash work per loop turn */

#define CARD_W        420.0f
#define CARD_H        300.0f
#define FIELD_W       260.0f
#define MAX_DOTS      28            /* bullets that fit the field */

static lf_t g_lf;

static struct {
    int        dirty;               /* 0, 1 card, 2 everything */
    int        caps;
    int        hover, pressed;      /* the button */
    nxc_rect_t button;
    int        caret;               /* caret phase drawn last */
    uint32_t   wait_s;              /* countdown drawn last */
    int        swallow_enter;       /* Enter is still held from the unlock */
    /* The check in progress, for its log line */
    uint64_t   t_start;
    uint32_t   turns, longest_ms;
} g_ls;

static void mark(int what) { if (what > g_ls.dirty) g_ls.dirty = what; }

static size_t append(char *dst, size_t pos, size_t cap, const char *s) {
    while (s && *s && pos + 1 < cap) dst[pos++] = *s++;
    dst[pos] = '\0';
    return pos;
}

static size_t append_u(char *dst, size_t pos, size_t cap, uint64_t v) {
    char d[21];
    int i = 20;
    d[i] = '\0';
    do { d[--i] = (char)('0' + v % 10); v /= 10; } while (v && i > 0);
    return append(dst, pos, cap, &d[i]);
}

static int caret_phase(void) { return (int)(nxui_time() * 2.0f) & 1; }

/* ============ Lifecycle ============ */

static void shown(const char *why) {
    g_ls.caps = 0;
    g_ls.hover = g_ls.pressed = 0;
    g_ls.button = nxc_rect(0.0f, 0.0f, 0.0f, 0.0f);
    g_ls.wait_s = 0;
    g_ls.swallow_enter = 0;
    mark(2);
    char line[96];
    size_t n = append(line, 0, sizeof(line), "[LOCK] ");
    n = append(line, n, sizeof(line), why);
    if (g_lf.state == LF_BLOCKED) {
        n = append(line, n, sizeof(line), ": account store unusable: ");
        (void)append(line, n, sizeof(line), nxacct_status_str(g_lf.store_status));
    }
    nxsec_log(line);
}

#ifndef NX_HOST_PREVIEW
static lf_marker_t read_marker(void) {
    static char text[MARKER_MAX];
    size_t len = 0;
    int rc = nxsec_file_read(MARKER_PATH, text, sizeof(text), &len);
    if (rc == NXSEC_IO_NOT_FOUND) return LF_MARKER_MISSING;
    if (rc != NXSEC_IO_OK) return LF_MARKER_UNREADABLE;
    return lf_marker_parse(text, len);
}
#endif

void lock_screen_init(void) {
    lf_init(&g_lf);
#ifdef NX_HOST_PREVIEW
    nxsec_log("[LOCK] preview build: no sign-in until lock_screen_preview");
#else
    nxacct_info_t list[NXACCT_MAX];
    int n = 0;
    int st = nxacct_list(list, NXACCT_MAX, &n);
    lf_boot_t what = lf_boot_decide(st, n, read_marker());
    lf_boot(&g_lf, what, n > 0 ? &list[0] : 0, st);
    if (what == LF_BOOT_SETUP) nxsec_log("[LOCK] no account yet: first-run Setup");
    else if (what == LF_BOOT_DESKTOP)
        nxsec_log("[LOCK] WARNING: this computer has no account, so there is no sign-in");
    else shown(what == LF_BOOT_SIGN_IN ? "sign-in shown" : "sign-in blocked");
#endif
}

int lock_screen_lock(void) {
    if (g_lf.state != LF_OPEN) return 0;
    if (lf_lock(&g_lf) != 0) {
        nxsec_log("[LOCK] not locked: this computer has no account");
        return -1;
    }
    shown("screen locked");
    return 0;
}

int lock_screen_is_active(void) { return g_lf.state != LF_OPEN; }
int lock_screen_busy(void) { return g_lf.state == LF_CHECKING; }
const char *lock_screen_user(void) { return g_lf.acct.name; }

static void log_check(void) {
    char line[128];
    size_t n = append(line, 0, sizeof(line), "[LOCK] password check took ");
    n = append_u(line, n, sizeof(line), nx_gettime() - g_ls.t_start);
    n = append(line, n, sizeof(line), " ms in ");
    n = append_u(line, n, sizeof(line), g_ls.turns);
    n = append(line, n, sizeof(line), " parts, longest ");
    n = append_u(line, n, sizeof(line), g_ls.longest_ms);
    (void)append(line, n, sizeof(line), " ms");
    nxsec_log(line);
}

int lock_screen_poll(void) {
    lf_state_t before = g_lf.state;
    if (before == LF_OPEN) return 0;

    uint64_t t0 = nx_gettime();
    int unlocked = lf_poll(&g_lf, nx_gettime, CHECK_BUDGET_MS);
    if (before == LF_CHECKING) {
        uint64_t took = nx_gettime() - t0;
        g_ls.turns++;
        if (took > g_ls.longest_ms) g_ls.longest_ms = (uint32_t)took;
    }
    if (g_lf.state != before) {
        mark(1);
        if (before == LF_CHECKING) log_check();
        if (g_lf.state == LF_WAIT) {
            char line[80];
            size_t n = append(line, 0, sizeof(line), "[LOCK] too many wrong passwords: next try in ");
            n = append_u(line, n, sizeof(line), lf_wait_seconds(&g_lf, nx_gettime()));
            (void)append(line, n, sizeof(line), " s");
            nxsec_log(line);
        } else if (before == LF_WAIT) {
            nxsec_log("[LOCK] wait over");
        }
    }
    if (unlocked) {
        nxsec_log("[LOCK] unlocked");
        return 1;
    }
    /* Things that change by themselves: the caret and the countdown. */
    if (g_lf.state == LF_ENTRY && caret_phase() != g_ls.caret) mark(1);
    if (g_lf.state == LF_WAIT && lf_wait_seconds(&g_lf, nx_gettime()) != g_ls.wait_s) mark(1);
    return 0;
}

/* ============ Drawing ============ */

static nxc_rect_t card_rect(void) {
    float w = (float)nxui_width(), h = (float)nxui_height();
    float top = h * 0.42f;
    if (top + CARD_H > h) top = h > CARD_H ? h - CARD_H : 0.0f;
    return nxc_rect((float)(int)((w - CARD_W) * 0.5f), (float)(int)top, CARD_W, CARD_H);
}

int lock_screen_damage(nxc_irect_t *r) {
    int d = g_ls.dirty;
    g_ls.dirty = 0;
    if (d == 1 && r) {
        nxc_rect_t c = card_rect();
        *r = nxc_irect((int32_t)c.x, (int32_t)c.y, (int32_t)c.w, (int32_t)c.h);
    }
    return d;
}

static void backdrop(nxc_canvas_t *c, float w, float h) {
    const nxc_surface_t *wb = nxui_wallpaper_blurred();
    nxc_rect_t all = nxc_rect(0.0f, 0.0f, w, h);
    nxc_fill_rect(c, all, NXC_RGB(0x10, 0x12, 0x18));
    if (wb && wb->width > 0 && wb->height > 0)
        nxc_draw_surface(c, wb, nxc_irect(0, 0, wb->width, wb->height), all, 255, NXC_FILTER_NEAREST);
    nxc_fill_rect(c, all, NXC_ARGB(130, 0x06, 0x08, 0x0E));
}

void lock_screen_render(nxc_canvas_t *c, const char *time_text, const char *date_text) {
    if (!c || g_lf.state == LF_OPEN) return;
    const nxui_theme_t *th = nxui_theme();
    float w = (float)nxui_width(), h = (float)nxui_height();
    const nxc_color_t white = NXC_RGB(0xFF, 0xFF, 0xFF), soft = NXC_ARGB(190, 0xFF, 0xFF, 0xFF);
    backdrop(c, w, h);

    nxui_text_in_rect(c, NXUI_TEXT_CLOCK, nxc_rect(0.0f, h * 0.14f, w, 70.0f), time_text, white, NXC_ALIGN_CENTER);
    nxui_text_in_rect(c, NXUI_TEXT_TITLE3, nxc_rect(0.0f, h * 0.14f + 74.0f, w, 24.0f), date_text, soft,
                      NXC_ALIGN_CENTER);

    /* Everything below stays inside card_rect(): it is redrawn alone. */
    nxc_rect_t r = card_rect();
    nxc_save(c);
    nxc_clip_rect(c, nxc_irect((int32_t)r.x, (int32_t)r.y, (int32_t)r.w, (int32_t)r.h));
    float cx = r.x + r.w * 0.5f, y = r.y + 8.0f;

    nxc_fill_circle(c, cx, y + 36.0f, 36.0f, g_lf.state == LF_BLOCKED ? NXC_ARGB(60, 0xFF, 0xFF, 0xFF) : th->accent);
    char initial[2] = { g_lf.acct.full_name[0], '\0' };
    if (initial[0] >= 'a' && initial[0] <= 'z') initial[0] = (char)(initial[0] - 32);
    if (g_lf.state != LF_BLOCKED && initial[0])
        nxui_text_in_rect(c, NXUI_TEXT_LARGE_TITLE, nxc_rect(cx - 36.0f, y, 72.0f, 72.0f), initial, white,
                          NXC_ALIGN_CENTER);
    else
        nxsym_draw(c, NXSYM_LOCK, cx, y + 36.0f, 30.0f, white, 0.0f);
    y += 82.0f;
    nxui_text_in_rect(c, NXUI_TEXT_TITLE2, nxc_rect(r.x, y, r.w, 24.0f),
                      g_lf.acct.full_name[0] ? g_lf.acct.full_name : "Can't sign in", white, NXC_ALIGN_CENTER);
    y += 36.0f;

    const char *label = g_lf.state == LF_BLOCKED ? "Try Again" : "Unlock";
    int can_press = g_lf.state == LF_BLOCKED || g_lf.state == LF_ENTRY;
    if (g_lf.state != LF_BLOCKED) {
        nxc_rect_t f = nxc_rect(cx - FIELD_W * 0.5f, y, FIELD_W, NXGLASS_FIELD_H);
        char dots[MAX_DOTS * 3 + 1];
        size_t n = 0;
        for (size_t i = 0; i < g_lf.pw_len && i < MAX_DOTS; i++) n = append(dots, n, sizeof(dots), "\xE2\x80\xA2");
        dots[n] = '\0';
        nxc_fill_rrect(c, f, th->radius_control, NXC_ARGB(90, 0x10, 0x12, 0x18));
        nxglass_field(c, f, dots, "Password", 0, g_lf.state == LF_ENTRY ? NXGLASS_FOCUSED : NXGLASS_DISABLED);
        y += NXGLASS_FIELD_H + 12.0f;
    }
    g_ls.button = nxc_rect(cx - 60.0f, y, 120.0f, 30.0f);
    nxglass_button(c, g_ls.button, label, NXGLASS_BUTTON_PRIMARY,
                   !can_press ? NXGLASS_DISABLED
                              : (g_ls.hover ? NXGLASS_HOVER : 0u) | (g_ls.pressed ? NXGLASS_PRESSED : 0u));
    y += 40.0f;

    char msg[128];
    size_t n = append(msg, 0, sizeof(msg), g_lf.message ? g_lf.message : "");
    g_ls.wait_s = lf_wait_seconds(&g_lf, nx_gettime());
    if (g_lf.state == LF_WAIT) {
        n = append(msg, n, sizeof(msg), " Try again in ");
        n = append_u(msg, n, sizeof(msg), g_ls.wait_s);
        n = append(msg, n, sizeof(msg), " s.");
    }
    if (n == 0 && g_ls.caps) (void)append(msg, 0, sizeof(msg), "Caps Lock is on.");
    nxui_text_in_rect(c, NXUI_TEXT_BODY_MEDIUM, nxc_rect(r.x, y, r.w, 20.0f), msg,
                      g_lf.message && g_lf.message_is_error ? NXC_RGB(0xFF, 0x8A, 0x80) : soft, NXC_ALIGN_CENTER);
    const char *hint = lf_hint(&g_lf);
    if (hint) {
        char ht[NXACCT_TEXT_CAP + 8];
        size_t k = append(ht, 0, sizeof(ht), "Hint: ");
        (void)append(ht, k, sizeof(ht), hint);
        nxui_text_in_rect(c, NXUI_TEXT_BODY, nxc_rect(r.x, y + 24.0f, r.w, 20.0f), ht, soft, NXC_ALIGN_CENTER);
    }
    g_ls.caret = caret_phase();
    nxc_restore(c);
}

/* ============ Input ============ */

static void submit(void) {
    lf_state_t before = g_lf.state;
    lf_submit(&g_lf, nx_gettime());
    if (g_lf.state == LF_CHECKING) {
        g_ls.t_start = nx_gettime();
        g_ls.turns = g_ls.longest_ms = 0;
    } else if (g_lf.state == LF_BLOCKED) {
        shown(before == LF_BLOCKED ? "still blocked" : "blocked");
    } else if (before == LF_BLOCKED) {
        shown("account store readable again: sign-in shown");
    }
    mark(1);
}

int lock_screen_handle_key(uint8_t scancode, uint8_t pressed, char ascii, int caps_lock) {
    if (g_lf.state == LF_OPEN) {
        /* Auto-repeat of the Enter that unlocked must not reach the desktop
         * (it could press a dialog's default button). */
        if (!g_ls.swallow_enter || scancode != SC_ENTER) return 0;
        if (!pressed) g_ls.swallow_enter = 0;
        return 1;
    }
    if (scancode == SC_ENTER) g_ls.swallow_enter = pressed ? 1 : 0;
    if (!pressed) return 1;
    if (g_ls.caps != caps_lock) { g_ls.caps = caps_lock; mark(1); }
    if (scancode == SC_ENTER) submit();
    else if (scancode == SC_BACKSPACE) { lf_backspace(&g_lf); mark(1); }
    else if (scancode == SC_ESC) { lf_clear(&g_lf); mark(1); }
    else if (ascii) { lf_char(&g_lf, ascii); mark(1); }
    return 1;
}

int lock_screen_handle_mouse(int32_t x, int32_t y, uint8_t buttons, uint8_t prev_buttons) {
    if (g_lf.state == LF_OPEN) return 0;
    int at = nxglass_hit(g_ls.button, x, y);
    int down = (buttons & 1) && !(prev_buttons & 1), up = !(buttons & 1) && (prev_buttons & 1);
    int hover = g_ls.hover, pressed = g_ls.pressed;
    g_ls.hover = at;
    if (down) g_ls.pressed = at;
    if (up) {
        g_ls.pressed = 0;
        if (pressed && at) submit();
    }
    if (hover != g_ls.hover || pressed != g_ls.pressed) mark(1);
    return 1;
}

#ifdef NX_HOST_PREVIEW
/* PREVIEW ONLY: scripts reach the states with "call lock_screen_preview..."
 * (the host has no account store). Not built into the system. */
void lock_screen_preview(void);
void lock_screen_preview_wait(void);
void lock_screen_preview_blocked(void);
void lock_screen_preview(void) {
    nxacct_info_t a = { "testuser", "Test User", "A test hint", 1 };
    lf_boot(&g_lf, LF_BOOT_SIGN_IN, &a, NXACCT_OK);
    shown("preview");
}
void lock_screen_preview_wait(void) {
    lock_screen_preview();
    g_lf.state = LF_WAIT;
    g_lf.failures = 5;
    g_lf.wait_until = nx_gettime() + LF_WAIT_FIRST_MS;
    g_lf.message = "Too many incorrect passwords.";
    g_lf.message_is_error = 1;
}
void lock_screen_preview_blocked(void) {
    lf_boot(&g_lf, LF_BOOT_BLOCKED, 0, NXACCT_ERR_CORRUPT);
    shown("preview");
}
#endif
