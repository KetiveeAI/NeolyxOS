/*
 * NeolyxOS Rescue - what the Rescue screen offers. See rescue_flow.h.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "../include/rescue_flow.h"

static int same(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

rf_mode_t rf_mode_from_args(long argc, char *const *argv) {
    if (argc < 2 || !argv) return RF_OFF;
    if (same(argv[1], "--rescue")) return RF_SHELL;
    if (same(argv[1], "--rescue=browser")) return RF_BROWSER;
    return RF_OFF;
}

void rf_init(rf_t *f, rf_mode_t mode, uint64_t now_ms) {
    if (!f) return;
    f->mode = mode;
    f->page = RF_PAGE_MENU;
    f->selected = RF_ITEM_BROWSER;
    f->installed = f->online = f->running = 0;
    f->waiting = mode == RF_BROWSER;
    f->wait_until = now_ms + RF_BROWSER_WAIT_MS;
    f->typed[0] = '\0';
    f->erase_ok = 0;
}

rf_action_t rf_update(rf_t *f, int installed, int online, int running, uint64_t now_ms) {
    if (!f || f->mode == RF_OFF) return RF_DO_NOTHING;
    f->installed = installed != 0;
    f->online = online != 0;
    f->running = running != 0;
    if (!f->waiting) return RF_DO_NOTHING;
    if (!f->installed || f->running || now_ms >= f->wait_until) {
        f->waiting = 0;             /* never, already, or not in time */
        return RF_DO_NOTHING;
    }
    if (!f->online) return RF_DO_NOTHING;
    f->waiting = 0;
    return RF_DO_BROWSER;
}

int rf_enabled(const rf_t *f, int item) {
    if (!f || item < 0 || item >= RF_ITEM_COUNT) return 0;
    if (item == RF_ITEM_ERASE) return !f->running;      /* it could write files meanwhile */
    if (item != RF_ITEM_BROWSER) return 1;
    /* A running browser can always be brought up, also when the cable is out */
    return f->running || (f->installed && f->online);
}

const char *rf_title(int item) {
    switch (item) {
        case RF_ITEM_BROWSER:   return "Zepra Browser";
        case RF_ITEM_LOG:       return "Start-up Log";
        case RF_ITEM_RESTART:   return "Restart";
        case RF_ITEM_SHUTDOWN:  return "Shut Down";
        case RF_ITEM_ERASE:     return "Erase and Start Over";
        default:                return "";
    }
}

const char *rf_detail(const rf_t *f, int item) {
    if (!f) return "";
    switch (item) {
        case RF_ITEM_BROWSER:
            if (f->running) return "Open. Choose it to go back to its window.";
            if (!f->installed) return "Not available: Zepra isn't part of this NeolyxOS build yet.";
            if (f->online) return "Look for help on the web.";
            if (f->waiting) return "Waiting for the network connection...";
            return "Not available: no network connection. Check the network cable.";
        case RF_ITEM_LOG:       return "What NeolyxOS reported the last time it started normally.";
        case RF_ITEM_RESTART:   return "Start NeolyxOS again.";
        case RF_ITEM_SHUTDOWN:  return "Turn this computer off.";
        case RF_ITEM_ERASE:
            return f->running ? "Close the browser first." : "Forgot the password? Delete everything and set up again.";
        default:                return "";
    }
}

void rf_move(rf_t *f, int by) {
    if (!f || f->page != RF_PAGE_MENU) return;
    int s = f->selected + (by < 0 ? -1 : 1);
    if (s >= 0 && s < RF_ITEM_COUNT) f->selected = s;
}

rf_action_t rf_choose(rf_t *f, int item) {
    if (!f || f->mode == RF_OFF || f->page != RF_PAGE_MENU) return RF_DO_NOTHING;
    if (item < 0 || item >= RF_ITEM_COUNT) return RF_DO_NOTHING;
    f->selected = item;
    if (!rf_enabled(f, item)) return RF_DO_NOTHING;
    f->waiting = 0;                 /* the user decides from here */
    switch (item) {
        case RF_ITEM_BROWSER:   return RF_DO_BROWSER;
        case RF_ITEM_LOG:       f->page = RF_PAGE_LOG; return RF_DO_LOG;
        case RF_ITEM_RESTART:   return RF_DO_RESTART;
        case RF_ITEM_SHUTDOWN:  return RF_DO_SHUTDOWN;
        default:                f->page = RF_PAGE_ERASE; f->typed[0] = '\0'; return RF_DO_NOTHING;
    }
}

int rf_back(rf_t *f) {
    if (!f || (f->page != RF_PAGE_LOG && f->page != RF_PAGE_ERASE)) return 0;
    f->page = RF_PAGE_MENU;
    f->typed[0] = '\0';
    return 1;
}

void rf_type(rf_t *f, char c) {
    if (!f || f->page != RF_PAGE_ERASE) return;
    int n = 0;
    while (n < RF_TYPED_MAX && f->typed[n]) n++;
    if (c == 8) {
        if (n > 0) f->typed[n - 1] = '\0';
        return;
    }
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
    if (c < 'A' || c > 'Z' || n >= RF_TYPED_MAX) return;
    f->typed[n] = c;
    f->typed[n + 1] = '\0';
}

int rf_erase_ready(const rf_t *f) {
    return f && f->page == RF_PAGE_ERASE && !f->running && same(f->typed, RF_ERASE_WORD);
}

rf_action_t rf_go(rf_t *f) {
    if (!f) return RF_DO_NOTHING;
    if (rf_erase_ready(f)) {
        f->page = RF_PAGE_ERASING;
        f->typed[0] = '\0';
        return RF_DO_ERASE;
    }
    if (f->page != RF_PAGE_ERASED) return RF_DO_NOTHING;
    if (f->erase_ok) return RF_DO_RESTART_NOW;
    f->page = RF_PAGE_ERASE;
    return RF_DO_NOTHING;
}

void rf_erase_ended(rf_t *f, int ok) {
    if (!f || f->page != RF_PAGE_ERASING) return;
    f->page = RF_PAGE_ERASED;
    f->erase_ok = ok != 0;
}
