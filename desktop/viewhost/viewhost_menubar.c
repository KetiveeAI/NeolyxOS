/*
 * NeolyxOS - view host: the menu bar calls a hosted view makes
 *
 * The menu bar belongs to the desktop. Window protocol 1.1 has no way for
 * an app process to publish menus, so a hosted view's menus are not shown;
 * everything they offer is also on the view's toolbar or a keyboard
 * shortcut. These versions accept the calls, log once, and keep the view's
 * own setup code unchanged.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "viewhost.h"
#include "menubar.h"
#include "nxsyscall.h"

/* An empty "Window" menu: views copy it into their own menu set. */
static const menubar_menu_t k_window_menu = { "Window", 0, 0 };

const menubar_menu_t *menubar_standard_menu(const char *title) {
    if (!title) return 0;
    return &k_window_menu;
}

int menubar_register_app_menus(const char *app_name, const menubar_menu_t *menus, int count,
                               menubar_action_fn handler) {
    static int logged;
    if (!app_name || !menus || count <= 0 || count > MENUBAR_MENU_MAX || !handler) return -1;
    if (!logged) {
        logged = 1;
        nx_debug_print("[VIEWHOST] ");
        nx_debug_print(app_name);
        nx_debug_print(": app menus are not shown out of process (toolbar and shortcuts only)\n");
    }
    return 0;
}
