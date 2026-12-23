/*
 * NeolyxOS Rescue - what the Rescue screen offers (pure logic, no drawing).
 *
 * The desktop runs in Rescue mode when the kernel starts it with
 * "--rescue" or "--rescue=browser" (boot menu, docs/RECOVERY.md).
 * rescue.c feeds this module with what it sees once per tick and draws what
 * it says. tests/host/rescue_flow_test.c covers it.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef RESCUE_FLOW_H
#define RESCUE_FLOW_H

#include <stdint.h>

/* How long "--rescue=browser" waits for a network connection */
#define RF_BROWSER_WAIT_MS 20000u

/* Typed before anything is erased; there is no password to ask for */
#define RF_ERASE_WORD "ERASE"
#define RF_TYPED_MAX  8

typedef enum { RF_OFF = 0, RF_SHELL, RF_BROWSER } rf_mode_t;

typedef enum {
    RF_ITEM_BROWSER = 0,
    RF_ITEM_LOG,
    RF_ITEM_RESTART,
    RF_ITEM_SHUTDOWN,
    RF_ITEM_ERASE,
    RF_ITEM_COUNT
} rf_item_t;

typedef enum { RF_PAGE_MENU = 0, RF_PAGE_LOG, RF_PAGE_ERASE, RF_PAGE_ERASING, RF_PAGE_ERASED } rf_page_t;

typedef enum {
    RF_DO_NOTHING = 0,
    RF_DO_BROWSER,          /* start the browser, or bring its window up */
    RF_DO_LOG,              /* load the log, page is RF_PAGE_LOG now */
    RF_DO_RESTART,
    RF_DO_SHUTDOWN,
    RF_DO_ERASE,            /* the word was typed: start, page is RF_PAGE_ERASING */
    RF_DO_RESTART_NOW       /* after erasing: nothing to ask about */
} rf_action_t;

typedef struct {
    rf_mode_t mode;
    rf_page_t page;
    int       selected;     /* rf_item_t */
    int       installed;    /* the browser is on this system */
    int       online;       /* there is a network connection */
    int       running;      /* the browser runs */
    int       waiting;      /* 1: start the browser when it can be */
    uint64_t  wait_until;
    char      typed[RF_TYPED_MAX + 1];  /* capital letters */
    int       erase_ok;     /* on RF_PAGE_ERASED: it ended without an error */
} rf_t;

/* Mode from the desktop's arguments. Only argv[1] counts; anything unknown
 * is RF_OFF, the normal desktop. argv may be NULL. */
rf_mode_t rf_mode_from_args(long argc, char *const *argv);

void rf_init(rf_t *f, rf_mode_t mode, uint64_t now_ms);

/* Once per tick: what is true now. Returns RF_DO_BROWSER at most once, when
 * the browser that was asked for in the boot menu can start. */
rf_action_t rf_update(rf_t *f, int installed, int online, int running, uint64_t now_ms);

/* May the item be used? An unusable one is still shown, with its reason. */
int         rf_enabled(const rf_t *f, int item);
const char *rf_title(int item);
const char *rf_detail(const rf_t *f, int item);

/* Up (-1) or down (+1), stopping at the ends. */
void rf_move(rf_t *f, int by);
/* The item was chosen (Enter, click). Ends the wait for the browser. */
rf_action_t rf_choose(rf_t *f, int item);
/* Erase page: a typed character (letters count, 8 is Backspace). */
void rf_type(rf_t *f, char c);
int  rf_erase_ready(const rf_t *f);     /* the word is there */
/* Its button, or Enter: RF_DO_ERASE only with the word and no browser open;
 * on the last page RF_DO_RESTART_NOW, or back to the word after an error. */
rf_action_t rf_go(rf_t *f);
void rf_erase_ended(rf_t *f, int ok);
/* Esc or Back: 1 when a page was left for the menu. Not while erasing, and
 * not after it. */
int  rf_back(rf_t *f);

#endif /* RESCUE_FLOW_H */
