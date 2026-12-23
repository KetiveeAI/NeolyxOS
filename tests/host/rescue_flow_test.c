/*
 * Host test: NeolyxOS Rescue decisions (desktop/shell/rescue_flow.c).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdio.h>
#include <string.h>
#include "rescue_flow.h"

static int checks, failed;
#define CHECK(c) do { checks++; if (!(c)) { failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static void args(void) {
    char d[] = "desktop", r[] = "--rescue", b[] = "--rescue=browser", x[] = "--rescue=other", l[] = "--rescuex", e[] = "";
    char *none[] = { d, 0 }, *sh[] = { d, r, 0 }, *br[] = { d, b, 0 }, *bad[] = { d, x, 0 }, *lng[] = { d, l, 0 },
         *emp[] = { d, e, 0 }, *late[] = { d, x, r, 0 };
    CHECK(rf_mode_from_args(1, none) == RF_OFF);
    CHECK(rf_mode_from_args(2, sh) == RF_SHELL);
    CHECK(rf_mode_from_args(2, br) == RF_BROWSER);
    CHECK(rf_mode_from_args(2, bad) == RF_OFF);
    CHECK(rf_mode_from_args(2, lng) == RF_OFF);
    CHECK(rf_mode_from_args(2, emp) == RF_OFF);
    CHECK(rf_mode_from_args(3, late) == RF_OFF);
    CHECK(rf_mode_from_args(0, 0) == RF_OFF);
    CHECK(rf_mode_from_args(5, 0) == RF_OFF);
    CHECK(rf_mode_from_args(-1, sh) == RF_OFF);
}

static void off(void) {
    rf_t f;
    rf_init(&f, RF_OFF, 0);
    CHECK(rf_update(&f, 1, 1, 0, 1) == RF_DO_NOTHING);
    CHECK(rf_choose(&f, RF_ITEM_RESTART) == RF_DO_NOTHING);
}

static void menu(void) {
    rf_t f;
    rf_init(&f, RF_SHELL, 100);
    CHECK(rf_update(&f, 1, 1, 0, 200) == RF_DO_NOTHING);            /* never by itself */
    CHECK(rf_enabled(&f, RF_ITEM_BROWSER));
    rf_move(&f, -1);
    CHECK(f.selected == 0);
    for (int i = 0; i < 20; i++) rf_move(&f, 1);
    CHECK(f.selected == RF_ITEM_COUNT - 1);
    CHECK(rf_choose(&f, RF_ITEM_BROWSER) == RF_DO_BROWSER);
    CHECK(f.selected == RF_ITEM_BROWSER);
    CHECK(rf_choose(&f, RF_ITEM_RESTART) == RF_DO_RESTART);
    CHECK(rf_choose(&f, RF_ITEM_SHUTDOWN) == RF_DO_SHUTDOWN);
    CHECK(rf_choose(&f, -1) == RF_DO_NOTHING && rf_choose(&f, RF_ITEM_COUNT) == RF_DO_NOTHING);
    CHECK(!rf_enabled(&f, -1) && !rf_enabled(&f, RF_ITEM_COUNT));
    CHECK(rf_back(&f) == 0);
    CHECK(rf_choose(&f, RF_ITEM_LOG) == RF_DO_LOG && f.page == RF_PAGE_LOG);
    CHECK(rf_choose(&f, RF_ITEM_RESTART) == RF_DO_NOTHING);         /* the menu is not shown */
    rf_move(&f, 1);
    CHECK(f.selected == RF_ITEM_LOG);
    CHECK(rf_back(&f) == 1 && f.page == RF_PAGE_MENU);
    for (int i = -1; i <= RF_ITEM_COUNT; i++) CHECK(rf_title(i) && rf_detail(&f, i));
}

static void reasons(void) {
    rf_t f;
    rf_init(&f, RF_SHELL, 0);
    rf_update(&f, 0, 1, 0, 1);
    CHECK(!rf_enabled(&f, RF_ITEM_BROWSER) && strstr(rf_detail(&f, 0), "isn't part of this"));
    CHECK(rf_choose(&f, RF_ITEM_BROWSER) == RF_DO_NOTHING);
    rf_update(&f, 1, 0, 0, 2);
    CHECK(!rf_enabled(&f, RF_ITEM_BROWSER) && strstr(rf_detail(&f, 0), "no network"));
    CHECK(rf_choose(&f, RF_ITEM_BROWSER) == RF_DO_NOTHING);
    rf_update(&f, 1, 0, 1, 3);                                      /* cable out while it runs */
    CHECK(rf_enabled(&f, RF_ITEM_BROWSER) && rf_choose(&f, RF_ITEM_BROWSER) == RF_DO_BROWSER);
    CHECK(rf_enabled(&f, RF_ITEM_LOG) && rf_enabled(&f, RF_ITEM_RESTART));
}

static void word(rf_t *f, const char *w) { while (*w) rf_type(f, *w++); }

static void erasing(void) {
    rf_t f;
    rf_init(&f, RF_SHELL, 0);
    rf_update(&f, 1, 1, 1, 1);                                      /* the browser is open */
    CHECK(!rf_enabled(&f, RF_ITEM_ERASE) && strstr(rf_detail(&f, RF_ITEM_ERASE), "browser"));
    CHECK(rf_choose(&f, RF_ITEM_ERASE) == RF_DO_NOTHING && f.page == RF_PAGE_MENU);
    CHECK(rf_go(&f) == RF_DO_NOTHING);
    rf_update(&f, 1, 1, 0, 2);
    CHECK(rf_choose(&f, RF_ITEM_ERASE) == RF_DO_NOTHING && f.page == RF_PAGE_ERASE);
    CHECK(rf_go(&f) == RF_DO_NOTHING && f.page == RF_PAGE_ERASE);   /* Enter alone */
    word(&f, "yes");
    CHECK(!rf_erase_ready(&f) && rf_go(&f) == RF_DO_NOTHING);
    for (int i = 0; i < 12; i++) rf_type(&f, 8);
    word(&f, "erases");
    CHECK(!rf_erase_ready(&f));
    rf_type(&f, 8);
    CHECK(rf_erase_ready(&f));
    f.running = 1;
    CHECK(rf_go(&f) == RF_DO_NOTHING);
    f.running = 0;
    CHECK(rf_back(&f) == 1 && f.page == RF_PAGE_MENU && !f.typed[0]);  /* the word is not kept */
    rf_choose(&f, RF_ITEM_ERASE);
    CHECK(!rf_erase_ready(&f));
    word(&f, "1 e-R a.sEverylongword");
    CHECK(strlen(f.typed) == RF_TYPED_MAX && !rf_erase_ready(&f));
    for (int i = 0; i < 12; i++) rf_type(&f, 8);
    word(&f, "Erase");
    CHECK(rf_go(&f) == RF_DO_ERASE && f.page == RF_PAGE_ERASING);
    CHECK(rf_go(&f) == RF_DO_NOTHING && rf_back(&f) == 0 && rf_choose(&f, RF_ITEM_SHUTDOWN) == RF_DO_NOTHING);
    rf_erase_ended(&f, 0);
    CHECK(f.page == RF_PAGE_ERASED && rf_back(&f) == 0);
    CHECK(rf_go(&f) == RF_DO_NOTHING && f.page == RF_PAGE_ERASE);   /* try again: the word again */
    word(&f, "ERASE");
    CHECK(rf_go(&f) == RF_DO_ERASE);
    rf_erase_ended(&f, 1);
    CHECK(rf_go(&f) == RF_DO_RESTART_NOW);
}

static void browser_start(void) {
    rf_t f;
    rf_init(&f, RF_BROWSER, 1000);
    CHECK(rf_update(&f, 1, 0, 0, 1500) == RF_DO_NOTHING);
    CHECK(strstr(rf_detail(&f, 0), "Waiting") != 0);
    CHECK(rf_update(&f, 1, 1, 0, 2000) == RF_DO_BROWSER);
    CHECK(rf_update(&f, 1, 1, 0, 2100) == RF_DO_NOTHING);           /* once, also if it failed */
    CHECK(rf_update(&f, 1, 1, 1, 2200) == RF_DO_NOTHING);
    CHECK(rf_update(&f, 1, 1, 0, 9000) == RF_DO_NOTHING);           /* closed: not again */

    rf_init(&f, RF_BROWSER, 1000);                                  /* no network in time */
    CHECK(rf_update(&f, 1, 0, 0, 1000 + RF_BROWSER_WAIT_MS - 1) == RF_DO_NOTHING && f.waiting);
    CHECK(rf_update(&f, 1, 0, 0, 1000 + RF_BROWSER_WAIT_MS) == RF_DO_NOTHING && !f.waiting);
    CHECK(rf_update(&f, 1, 1, 0, 60000) == RF_DO_NOTHING);          /* late: no window out of nowhere */

    rf_init(&f, RF_BROWSER, 0);                                     /* not on this system */
    CHECK(rf_update(&f, 0, 1, 0, 1) == RF_DO_NOTHING && !f.waiting);

    rf_init(&f, RF_BROWSER, 0);                                     /* the user did something else */
    rf_update(&f, 1, 0, 0, 1);
    CHECK(rf_choose(&f, RF_ITEM_LOG) == RF_DO_LOG);
    CHECK(rf_update(&f, 1, 1, 0, 2) == RF_DO_NOTHING);
}

int main(void) {
    args();
    off();
    menu();
    reasons();
    browser_start();
    erasing();
    printf("[rescue_flow_test] %d checks, %d failed: %s\n", checks, failed, failed ? "FAIL" : "PASS");
    return failed ? 1 : 0;
}
