/*
 * NeolyxOS Theme OSD (On-Screen Display)
 * 
 * Shows floating indicator when theme/appearance changes.
 * Currently supports: Dark Mode toggle
 * 
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef THEME_OSD_H
#define THEME_OSD_H

#include <stdint.h>
#include "nxcanvas.h"

/* OSD State */
typedef struct {
    int visible;
    int dark_mode_on;       /* 1 = dark, 0 = light */
    int kind;               /* 0 = appearance, 1 = message */
    char title[32];         /* message title (kind 1), NUL-terminated */
    char value[48];         /* message text (kind 1), NUL-terminated */
    uint64_t show_time;
    uint8_t opacity;
    
    int32_t x, y;
    uint32_t width, height;
} theme_osd_state_t;

/* API */
void theme_osd_init(uint32_t screen_w, uint32_t screen_h);
void theme_osd_show_dark_mode(int enabled);
/* Short on-screen message (info symbol, title and one line of text) shown
 * for 2 s, e.g. "Mail - Not available yet". Text longer than the buffers is
 * cut; NULL title or value shows nothing. */
void theme_osd_show_message(const char *title, const char *value);
void theme_osd_hide(void);
int theme_osd_is_visible(void);
void theme_osd_tick(void);
void theme_osd_render(nxc_canvas_t *c);

#endif /* THEME_OSD_H */
