/*
 * NeolyxOS - System Settings, desktop side
 *
 * System Settings runs as its own process (/apps/Settings). The desktop
 * keeps what that process may not do itself: it hosts the NXBus service
 * "sys.settings", checks each request (settings_check.h) and who sent it,
 * applies it and saves it. It also opens Settings on a page for the rest
 * of the shell.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef SETTINGS_SERVICE_H
#define SETTINGS_SERVICE_H

/*
 * Apply the saved appearance, Night Mode and volume, then offer the
 * service. Call once, after nxbus_desktop_init. A failure is logged; the
 * desktop runs on and Settings says that it cannot change anything.
 * @return 0, or a negative NXB_E* code
 */
int settings_service_init(void);

/* Once per frame, next to nxbus_broker_poll. Never blocks. */
void settings_service_poll(void);

/* Open Settings on a page ("network", "about"; aliases work), or show the
 * page in the open window. 0 when shown or started, -1 otherwise. */
int settings_open_pane(const char *pane);
/* The same for "network", with the join sheet for a Wi-Fi network open. */
int settings_open_join(const char *ssid);

#endif /* SETTINGS_SERVICE_H */
