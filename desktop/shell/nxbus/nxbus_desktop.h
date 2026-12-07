/*
 * NXBus broker - start it with the desktop's hooks (see nxbus_desktop.c)
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXBUS_DESKTOP_H
#define NXBUS_DESKTOP_H

/* Start the broker (call after nxserver_init). On success the app policy
 * store is told the bus enforces its two permissions. 0, or a negative
 * errno (logged; the desktop keeps running without the bus). */
int nxbus_desktop_init(void);

#endif /* NXBUS_DESKTOP_H */
