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
    if (item != RF_ITEM_BROWSER) return 1;
    /* A running browser can always be brought up, also when the cable is out */
    return f->running || (f->installed && f->online);
}

const char *rf_title(int item) {
    switch (item) {
        case RF_ITEM_BROWSER:   return "Zepra Browser";
        case RF_ITEM_LOG:       return "Start-up Log";
        case RF_ITEM_REINSTALL: return "Reinstall or Manage Disks";
        case RF_ITEM_RESTART:   return "Restart";
        case RF_ITEM_SHUTDOWN:  return "Shut Down";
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
        case RF_ITEM_REINSTALL: return "How to get to the installer and the disk tools.";
        case RF_ITEM_RESTART:   return "Start NeolyxOS again.";
        case RF_ITEM_SHUTDOWN:  return "Turn this computer off.";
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
        case RF_ITEM_REINSTALL: f->page = RF_PAGE_REINSTALL; return RF_DO_NOTHING;
        case RF_ITEM_RESTART:   return RF_DO_RESTART;
        default:                return RF_DO_SHUTDOWN;
    }
}

int rf_back(rf_t *f) {
    if (!f || f->page == RF_PAGE_MENU) return 0;
    f->page = RF_PAGE_MENU;
    return 1;
}
