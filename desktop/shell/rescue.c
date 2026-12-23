/*
 * NeolyxOS Rescue - drawing and input of the Rescue screen.
 *
 * What is offered, and why something is not, is rescue_flow.c. This file
 * looks at the system once a second (network, browser process), draws the
 * menu and its two pages, and does what was chosen. docs/RECOVERY.md.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "../include/rescue.h"
#include "../include/rescue_flow.h"
#include "../include/desktop_shell.h"
#include "../include/network_indicator.h"
#include "../include/nxglass.h"
#include "../include/nxicons.h"
#include "../include/nxsyscall.h"
#include "../include/nxui.h"
#include "../include/power_dialog.h"

extern void serial_puts(const char *s);

#define LOG_PATH   "/EFI/NEOLYX/boot.log"   /* kernel/include/core/boot_logfile.h */
#define LOG_MAX    65536                    /* its fixed size */
#define LOG_LINES  4096
#define LOG_COLS   160                      /* longer lines are cut */
#define LOG_LINE_H 16.0f
#define LOOK_MS    1000u

#define CARD_W 620.0f
#define CARD_H 500.0f
#define ITEM_H 62.0f

static rf_t     g_f;
static uint64_t g_next_look;
static int      g_installed;
static int      g_hover = -1;               /* item, or RF_ITEM_COUNT for Back */
static int      g_pressed = -1;
static const char *g_problem;               /* shown under the menu, or NULL */
static nxc_rect_t g_item[RF_ITEM_COUNT], g_back;

static char     g_log[LOG_MAX + 1];
static uint32_t g_line[LOG_LINES];          /* offsets into g_log */
static int      g_lines, g_top, g_rows = 1;
static const char *g_log_problem;

void rescue_set_args(long argc, char *const *argv) {
    rf_mode_t m = rf_mode_from_args(argc, argv);
    rf_init(&g_f, m, 0);
    if (m != RF_OFF)
        serial_puts(m == RF_BROWSER ? "[RESCUE] NeolyxOS Rescue, browser wanted\n" : "[RESCUE] NeolyxOS Rescue\n");
}

int rescue_active(void) { return g_f.mode != RF_OFF; }

static int online(void) {
    network_indicator_update();
    switch (g_network_indicator.state) {
        case NET_STATE_ETHERNET:
        case NET_STATE_WIFI:
        case NET_STATE_WIFI_WEAK:
        case NET_STATE_VPN: return 1;
        default:            return 0;
    }
}

void rescue_init(void) {
    if (!rescue_active()) return;
    rf_init(&g_f, g_f.mode, nx_gettime());
    int fd = nx_open(RESCUE_BROWSER_PATH, O_RDONLY);
    g_installed = fd >= 0;
    if (fd >= 0) (void)nx_close(fd);
    g_next_look = 0;
}

/* ============ The log ============ */

static void load_log(void) {
    g_lines = g_top = 0;
    g_log_problem = 0;
    int fd = nx_open(LOG_PATH, O_RDONLY);
    if (fd < 0) {
        g_log_problem = "There is no saved log on this disk.";
        serial_puts("[RESCUE] no saved log\n");
        return;
    }
    uint32_t n = 0;
    while (n < LOG_MAX) {
        int64_t got = nx_read(fd, g_log + n, LOG_MAX - n);
        if (got < 0) { g_log_problem = "The saved log could not be read."; break; }
        if (got == 0) break;
        n += (uint32_t)got;
    }
    (void)nx_close(fd);
    if (g_log_problem) {
        serial_puts("[RESCUE] ERROR: reading the saved log failed\n");
        return;
    }
    while (n > 0 && (g_log[n - 1] == ' ' || g_log[n - 1] == '\n' || g_log[n - 1] == '\0')) n--;   /* padding */
    g_log[n] = '\0';

    /* Lines, without colour codes (ESC [ ... letter) and control bytes.
     * The text only gets shorter, so it is rewritten in place. */
    uint32_t w = 0, col = 0;
    g_line[g_lines++] = 0;
    for (uint32_t r = 0; r < n; r++) {
        unsigned char ch = (unsigned char)g_log[r];
        if (ch == 0x1B && r + 1 < n && g_log[r + 1] == '[') {
            r += 2;
            while (r < n && !((g_log[r] >= 'A' && g_log[r] <= 'Z') || (g_log[r] >= 'a' && g_log[r] <= 'z'))) r++;
            continue;
        }
        if (ch == '\n') {
            g_log[w++] = '\0';
            if (g_lines >= LOG_LINES) {     /* keep the newest: drop the oldest quarter */
                int drop = LOG_LINES / 4;
                for (int i = drop; i < g_lines; i++) g_line[i - drop] = g_line[i];
                g_lines -= drop;
            }
            g_line[g_lines++] = w;
            col = 0;
        } else if (col < LOG_COLS && ch != '\r') {
            g_log[w++] = (ch >= 32 && ch < 127) ? (char)ch : (ch == '\t' ? ' ' : '?');
            col++;
        }
    }
    g_log[w] = '\0';
    if (n == 0) g_log_problem = "NeolyxOS has not saved a log yet.";
    g_top = g_lines;                        /* the end; clamped when drawn */
    serial_puts(n ? "[RESCUE] showing the saved log\n" : "[RESCUE] the saved log is empty\n");
}

static void scroll_log(int by) {
    int last = g_lines > g_rows ? g_lines - g_rows : 0;
    if (g_top > last) g_top = last;
    g_top += by;
    if (g_top > last) g_top = last;
    if (g_top < 0) g_top = 0;
}

/* ============ Doing it ============ */

static void open_browser(void) {
    if (desktop_browser_running()) {
        (void)desktop_browser_show();       /* -1: still starting */
        return;
    }
    serial_puts("[RESCUE] starting the browser\n");
    g_problem = desktop_start_app_with(RESCUE_BROWSER, RESCUE_BROWSER_ARG) == 0
                    ? 0 : "The browser could not be started.";
}

static void act(rf_action_t a) {
    switch (a) {
        case RF_DO_BROWSER:  open_browser(); break;
        case RF_DO_LOG:      load_log(); break;
        case RF_DO_RESTART:  power_dialog_open(1); break;
        case RF_DO_SHUTDOWN: power_dialog_open(0); break;
        case RF_DO_NOTHING:  break;
    }
}

static void choose(int item) {
    g_problem = 0;
    if (item == RF_ITEM_BROWSER && g_f.page == RF_PAGE_MENU && !rf_enabled(&g_f, item))
        serial_puts(g_f.installed ? "[RESCUE] browser refused: no network connection\n"
                                  : "[RESCUE] browser refused: not on this system\n");
    act(rf_choose(&g_f, item));
}

int rescue_poll(void) {
    if (!rescue_active()) return 0;
    uint64_t now = nx_gettime();
    if (now < g_next_look) return 0;
    g_next_look = now + LOOK_MS;
    rf_t was = g_f;
    act(rf_update(&g_f, g_installed, online(), desktop_browser_running(), now));
    if (was.running && !g_f.running) serial_puts("[RESCUE] the browser ended\n");
    if (was.online != g_f.online)
        serial_puts(g_f.online ? "[RESCUE] network connection is up\n" : "[RESCUE] no network connection\n");
    if (was.waiting && !g_f.waiting && !g_f.online) serial_puts("[RESCUE] stopped waiting for the network\n");
    return was.running != g_f.running || was.online != g_f.online || was.waiting != g_f.waiting || g_problem != 0;
}

/* ============ Drawing ============ */

static nxc_rect_t card_rect(void) {
    float w = (float)nxui_width(), h = (float)nxui_height();
    float cw = w - 32.0f < CARD_W ? w - 32.0f : CARD_W, ch = h - 32.0f < CARD_H ? h - 32.0f : CARD_H;
    if (g_f.page == RF_PAGE_LOG) {          /* as much text as fits */
        cw = w - 64.0f;
        ch = h - 64.0f;
    }
    return nxc_rect((float)(int)((w - cw) * 0.5f), (float)(int)((h - ch) * 0.5f), cw, ch);
}

static nxsym_t item_symbol(int i) {
    switch (i) {
        case RF_ITEM_LOG:       return NXSYM_DOCUMENT;
        case RF_ITEM_REINSTALL: return NXSYM_GEAR;
        case RF_ITEM_RESTART:   return NXSYM_CHEVRON_RIGHT;
        default:                return NXSYM_POWER;
    }
}

static void draw_menu(nxc_canvas_t *c, nxc_rect_t card) {
    const nxui_theme_t *th = nxui_theme();
    nxui_text_in_rect(c, NXUI_TEXT_BODY, nxc_rect(card.x, card.y + 60.0f, card.w, 22.0f),
                      "Find help, read the start-up log, or reinstall.", th->text_secondary, NXC_ALIGN_CENTER);
    float y = card.y + 100.0f;
    for (int i = 0; i < RF_ITEM_COUNT; i++, y += ITEM_H + 6.0f) {
        nxc_rect_t r = nxc_rect(card.x + 24.0f, y, card.w - 48.0f, ITEM_H);
        g_item[i] = r;
        int on = rf_enabled(&g_f, i);
        if (i == g_f.selected) nxc_fill_rrect(c, r, 12.0f, th->selection);
        else if (i == g_hover) nxc_fill_rrect(c, r, 12.0f, th->control_fill_hover);
        else nxc_fill_rrect(c, r, 12.0f, th->control_fill);
        /* On the accent-coloured selection only white is readable */
        int sel = i == g_f.selected;
        nxc_color_t main = sel ? NXC_ARGB(on ? 255 : 170, 0xFF, 0xFF, 0xFF) : on ? th->text_primary : th->text_tertiary;
        nxc_color_t sub = sel ? NXC_ARGB(225, 0xFF, 0xFF, 0xFF) : on ? th->text_secondary : th->text_tertiary;
        if (i == RF_ITEM_BROWSER)
            nxapp_icon_draw(c, NXAPP_BROWSER, r.x + 14.0f, r.y + 13.0f, 36.0f, on ? 255 : 90);
        else
            nxsym_draw(c, item_symbol(i), r.x + 32.0f, r.y + ITEM_H * 0.5f, 22.0f, main, 0.0f);
        float tx = r.x + 66.0f, tw = r.w - 80.0f;
        nxui_text_in_rect(c, NXUI_TEXT_HEADLINE, nxc_rect(tx, r.y + 10.0f, tw, 20.0f), rf_title(i), main, NXC_ALIGN_LEFT);
        nxui_text_in_rect(c, NXUI_TEXT_FOOTNOTE, nxc_rect(tx, r.y + 32.0f, tw, 18.0f), rf_detail(&g_f, i),
                          sub, NXC_ALIGN_LEFT);
    }
    if (g_problem)
        nxui_text_in_rect(c, NXUI_TEXT_FOOTNOTE, nxc_rect(card.x, card.y + card.h - 34.0f, card.w, 18.0f), g_problem,
                          th->destructive, NXC_ALIGN_CENTER);
    else
        nxui_text_in_rect(c, NXUI_TEXT_CAPTION, nxc_rect(card.x, card.y + card.h - 34.0f, card.w, 18.0f),
                          "Arrow keys and Enter, or the pointer", th->text_tertiary, NXC_ALIGN_CENTER);
}

static void draw_log(nxc_canvas_t *c, nxc_rect_t card) {
    const nxui_theme_t *th = nxui_theme();
    nxc_rect_t box = nxc_rect(card.x + 20.0f, card.y + 62.0f, card.w - 40.0f, card.h - 124.0f);
    nxc_fill_rrect(c, box, 10.0f, NXC_ARGB(150, 0x04, 0x06, 0x0A));
    if (g_log_problem) {
        nxui_text_in_rect(c, NXUI_TEXT_BODY, box, g_log_problem, th->text_secondary, NXC_ALIGN_CENTER);
        return;
    }
    g_rows = (int)((box.h - 16.0f) / LOG_LINE_H);
    if (g_rows < 1) g_rows = 1;
    scroll_log(0);
    for (int i = 0; i < g_rows && g_top + i < g_lines; i++)
        nxui_text_in_rect(c, NXUI_TEXT_MONO_SMALL,
                          nxc_rect(box.x + 12.0f, box.y + 8.0f + LOG_LINE_H * (float)i, box.w - 24.0f, LOG_LINE_H),
                          g_log + g_line[g_top + i], NXC_RGB(0xD8, 0xDE, 0xE8), NXC_ALIGN_LEFT);
    if (g_lines > g_rows) {                 /* where in the log this is */
        float track = box.h - 16.0f, len = track * (float)g_rows / (float)g_lines;
        if (len < 24.0f) len = 24.0f;
        float at = (track - len) * (float)g_top / (float)(g_lines - g_rows);
        nxc_fill_rrect(c, nxc_rect(box.x + box.w - 8.0f, box.y + 8.0f + at, 4.0f, len), 2.0f, th->text_tertiary);
    }
}

static void draw_reinstall(nxc_canvas_t *c, nxc_rect_t card) {
    const nxui_theme_t *th = nxui_theme();
    static const char *const steps[] = {
        "The installer and the disk tools are in the boot menu.",
        "",
        "1.  Go back and choose Restart.",
        "2.  Press F2 when the screen says \"Press F2 for boot options\".",
        "3.  Choose Install NeolyxOS, or Nucleus Disk to manage disks.",
        "",
        "Installing erases the disk you choose. Copy files you",
        "need to another disk first.",
    };
    float y = card.y + 92.0f;
    for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++, y += 26.0f)
        nxui_text_in_rect(c, NXUI_TEXT_BODY, nxc_rect(card.x + 56.0f, y, card.w - 80.0f, 24.0f), steps[i],
                          i >= 6 ? th->warning : th->text_primary, NXC_ALIGN_LEFT);
}

void rescue_render(nxc_canvas_t *c) {
    if (!c || !rescue_active()) return;
    const nxui_theme_t *th = nxui_theme();
    nxc_rect_t all = nxc_rect(0.0f, 0.0f, (float)nxui_width(), (float)nxui_height());
    nxc_fill_rect(c, all, NXC_RGB(0x14, 0x17, 0x20));

    nxc_rect_t card = card_rect();
    nxglass_panel(c, card, 22.0f, NXGLASS_THICK, 4, 0);
    const char *title = g_f.page == RF_PAGE_LOG ? "Start-up Log"
                      : g_f.page == RF_PAGE_REINSTALL ? "Reinstall or Manage Disks" : "NeolyxOS Rescue";
    nxui_text_in_rect(c, NXUI_TEXT_TITLE2, nxc_rect(card.x, card.y + 22.0f, card.w, 32.0f), title, th->text_primary,
                      NXC_ALIGN_CENTER);
    if (g_f.page == RF_PAGE_MENU) {
        draw_menu(c, card);
        return;
    }
    if (g_f.page == RF_PAGE_LOG) draw_log(c, card);
    else draw_reinstall(c, card);
    g_back = nxc_rect(card.x + (card.w - 120.0f) * 0.5f, card.y + card.h - 48.0f, 120.0f, 32.0f);
    nxglass_button(c, g_back, "Back", NXGLASS_BUTTON_PRIMARY,
                   (g_hover == RF_ITEM_COUNT ? NXGLASS_HOVER : 0u) | (g_pressed == RF_ITEM_COUNT ? NXGLASS_PRESSED : 0u));
}

/* ============ Input ============ */

static int hit(int32_t x, int32_t y) {
    if (g_f.page != RF_PAGE_MENU) return nxglass_hit(g_back, x, y) ? RF_ITEM_COUNT : -1;
    for (int i = 0; i < RF_ITEM_COUNT; i++)
        if (nxglass_hit(g_item[i], x, y)) return i;
    return -1;
}

static void leave_page(void) {
    if (rf_back(&g_f)) g_hover = g_pressed = -1;
}

void rescue_handle_mouse(int32_t x, int32_t y, uint8_t buttons, uint8_t prev_buttons) {
    g_hover = hit(x, y);
    int down = buttons & 1, was = prev_buttons & 1;
    if (down && !was) g_pressed = g_hover;
    if (!down && was) {
        int p = g_pressed;
        g_pressed = -1;
        if (p < 0 || p != g_hover) return;      /* released somewhere else */
        if (p == RF_ITEM_COUNT) leave_page();
        else choose(p);
    }
}

void rescue_handle_scroll(int32_t notches) {
    if (g_f.page == RF_PAGE_LOG) scroll_log(notches * 3);
}

void rescue_handle_key(uint8_t scancode, uint8_t pressed) {
    if (!pressed) return;
    if (g_f.page == RF_PAGE_LOG) {
        switch (scancode) {
            case 0x48: scroll_log(-1); return;              /* Up */
            case 0x50: scroll_log(1); return;               /* Down */
            case 0x49: scroll_log(-(g_rows - 1)); return;   /* Page Up */
            case 0x51: scroll_log(g_rows - 1); return;      /* Page Down */
            case 0x47: scroll_log(-g_lines); return;        /* Home */
            case 0x4F: scroll_log(g_lines); return;         /* End */
            default: break;
        }
    }
    switch (scancode) {
        case 0x48: rf_move(&g_f, -1); break;
        case 0x50: rf_move(&g_f, 1); break;
        case 0x01: leave_page(); break;                     /* Esc */
        case 0x1C:                                          /* Enter */
            if (g_f.page == RF_PAGE_MENU) choose(g_f.selected);
            else leave_page();
            break;
        default: break;
    }
}
