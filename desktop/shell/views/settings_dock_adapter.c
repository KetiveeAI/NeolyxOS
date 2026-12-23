/*
 * NeolyxOS - System Settings: Dock adapter
 *
 * The dock lives in the desktop and validates, applies, saves ([dock]
 * section) and logs every change; Settings asks for them one by one
 * (settings_client.c).
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "settings_internal.h"

int settings_dock_read(settings_dock_info_t *out) {
    if (!out) return -1;
    const settings_state_t *st = sset_state();
    out->available = st->dock_available != 0;
    out->icon_size = sset_get(SET_DOCK_ICON_SIZE);
    out->magnification = sset_get(SET_DOCK_MAGNIFICATION);
    out->magnification_amount = (float)sset_get(SET_DOCK_MAGNIFICATION_SIZE) / 100.0f;
    out->autohide = sset_get(SET_DOCK_AUTOHIDE);
    out->position = sset_get(SET_DOCK_POSITION);
    out->position_supported = 1;
    out->layout = sset_get(SET_DOCK_LAYOUT);
    out->app_count = (int)st->dock_apps;
    return out->available ? 0 : -1;
}

/* A slider reports every pointer step: only a new value is sent, because
 * the dock saves each one. */
static int dock_set(settings_id_t id, int v) {
    if (v == sset_get(id)) return 0;
    return sset_set(id, v, 0) >= 0 ? 0 : -1;
}

int settings_dock_set_icon_size(int px) { return dock_set(SET_DOCK_ICON_SIZE, px); }
int settings_dock_set_magnification(int on, float amount) {
    int a = dock_set(SET_DOCK_MAGNIFICATION, on ? 1 : 0);
    int b = dock_set(SET_DOCK_MAGNIFICATION_SIZE, (int)(amount * 100.0f + 0.5f));
    return a == 0 && b == 0 ? 0 : -1;
}
int settings_dock_set_autohide(int on) { return dock_set(SET_DOCK_AUTOHIDE, on ? 1 : 0); }
int settings_dock_set_position(int position) { return dock_set(SET_DOCK_POSITION, position); }
int settings_dock_set_layout(int layout) { return dock_set(SET_DOCK_LAYOUT, layout); }
