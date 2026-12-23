/*
 * NeolyxOS - System Settings service: the checks (see settings_check.h)
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stddef.h>
#include "settings_check.h"

/* ============ The settings ============ */

static const char *const k_mode[]     = { "light", "dark" };
static const char *const k_accent[]   = { "saffron", "blue", "purple", "pink", "red", "orange", "yellow",
                                          "green", "graphite" };
static const char *const k_size[]     = { "small", "medium", "large" };
static const char *const k_button[]   = { "left", "right" };
static const char *const k_previews[] = { "always", "unlocked", "never" };
static const char *const k_sources[]  = { "store", "identified" };
static const char *const k_layout[]   = { "dock", "taskbar" };
static const char *const k_dockpos[]  = { "bottom", "left", "right" };

#define N(a) ((int32_t)(sizeof(a) / sizeof((a)[0])))
#define DEF_BOOL(s, k, d, f)            { s, k, SETTINGS_BOOL, 0, 1, d, 0, f }
#define DEF_INT(s, k, lo, hi, d, f)     { s, k, SETTINGS_INT, lo, hi, d, 0, f }
#define DEF_CHOICE(s, k, c, d, f)       { s, k, SETTINGS_CHOICE, 0, N(c) - 1, d, c, f }

static const settings_def_t g_defs[SET_COUNT] = {
    [SET_APPEARANCE_MODE]      = DEF_CHOICE("appearance", "mode", k_mode, 1, 0),
    [SET_APPEARANCE_ACCENT]    = DEF_CHOICE("appearance", "accent", k_accent, 0, 0),
    [SET_APPEARANCE_SIDEBAR]   = DEF_CHOICE("appearance", "sidebar_icon_size", k_size, 1, 0),
    [SET_DISPLAY_NIGHT_MODE]   = DEF_BOOL("display", "night_mode", 0, 0),
    [SET_DISPLAY_NIGHT_WARMTH] = DEF_INT("display", "night_warmth", 10, 100, 50, SETTINGS_F_PREVIEW),
    [SET_SOUND_VOLUME]         = DEF_INT("sound", "volume", 0, 100, 75, SETTINGS_F_PREVIEW),
    [SET_SOUND_STARTUP]        = DEF_BOOL("sound", "startup_sound", 1, 0),
    [SET_SOUND_UI_EFFECTS]     = DEF_BOOL("sound", "ui_effects", 1, 0),
    [SET_KEYBOARD_REPEAT_RATE] = DEF_INT("keyboard", "repeat_rate", 1, 10, 6, 0),
    [SET_KEYBOARD_REPEAT_DELAY] = DEF_INT("keyboard", "repeat_delay", 1, 10, 5, 0),
    [SET_KEYBOARD_FN_KEYS]     = DEF_BOOL("keyboard", "standard_fn_keys", 0, 0),
    [SET_MOUSE_TRACKING]       = DEF_INT("mouse", "tracking_speed", 1, 10, 5, 0),
    [SET_MOUSE_DOUBLE_CLICK]   = DEF_INT("mouse", "double_click_speed", 1, 10, 5, 0),
    [SET_MOUSE_NATURAL]        = DEF_BOOL("mouse", "natural_scrolling", 0, 0),
    [SET_MOUSE_PRIMARY]        = DEF_CHOICE("mouse", "primary_button", k_button, 0, 0),
    [SET_NOTIFY_DND]           = DEF_BOOL("notifications", "do_not_disturb", 0, 0),
    [SET_NOTIFY_PREVIEWS]      = DEF_CHOICE("notifications", "show_previews", k_previews, 0, 0),
    [SET_NOTIFY_WHEN_LOCKED]   = DEF_BOOL("notifications", "allow_when_locked", 1, 0),
    [SET_DATETIME_24H]         = DEF_BOOL("datetime", "clock_24h", 1, 0),
    [SET_DATETIME_SECONDS]     = DEF_BOOL("datetime", "show_seconds", 0, 0),
    [SET_UPDATE_AUTO_CHECK]    = DEF_BOOL("update", "auto_check", 1, 0),
    [SET_UPDATE_AUTO_DOWNLOAD] = DEF_BOOL("update", "auto_download", 0, 0),
    [SET_UPDATE_SECURITY]      = DEF_BOOL("update", "security_responses", 1, 0),
    [SET_DOCK_LAYOUT]          = DEF_CHOICE("dock", "layout", k_layout, 0, SETTINGS_F_DOCK),
    [SET_DOCK_POSITION]        = DEF_CHOICE("desktop", "dock_position", k_dockpos, 0, SETTINGS_F_DOCK),
    [SET_DOCK_ICON_SIZE]       = DEF_INT("dock", "icon_size", 32, 80, 48, SETTINGS_F_DOCK),
    [SET_DOCK_MAGNIFICATION]   = DEF_BOOL("dock", "magnification", 1, SETTINGS_F_DOCK),
    [SET_DOCK_MAGNIFICATION_SIZE] = DEF_INT("dock", "magnification_size", 100, 200, 130, SETTINGS_F_DOCK),
    [SET_DOCK_AUTOHIDE]        = DEF_BOOL("dock", "autohide", 0, SETTINGS_F_DOCK),
    [SET_USERS_POWER_BUTTONS]  = DEF_BOOL("users", "login_power_buttons", 1, 0),
    [SET_USERS_AUTO_LOGIN]     = DEF_BOOL("users", "auto_login", 0, SETTINGS_F_PROTECTED),
    [SET_USERS_PASSWORD_HINTS] = DEF_BOOL("users", "password_hints", 0, SETTINGS_F_PROTECTED),
    [SET_SECURITY_APPS_FROM]   = DEF_CHOICE("security", "allow_apps_from", k_sources, 1, SETTINGS_F_PROTECTED),
    [SET_SECURITY_REQUIRE_PASSWORD] = DEF_BOOL("security", "require_password", 1, SETTINGS_F_PROTECTED),
    [SET_PASSWORDS_MIN_LENGTH] = DEF_INT("passwords", "min_length", 8, 16, 8, SETTINGS_F_PROTECTED),
    [SET_PASSWORDS_MAX_ATTEMPTS] = DEF_INT("passwords", "max_failed_attempts", 3, 10, 5, SETTINGS_F_PROTECTED),
    [SET_PASSWORDS_AUTO_LOCK]  = DEF_INT("passwords", "auto_lock_minutes", 0, 60, 5, SETTINGS_F_PROTECTED),
};

const settings_def_t *settings_def(uint32_t id) {
    return id < (uint32_t)SET_COUNT ? &g_defs[id] : NULL;
}

static int sc_streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

int settings_find(const char *section, const char *key) {
    if (!section || !key) return -1;
    for (int i = 0; i < SET_COUNT; i++)
        if (sc_streq(g_defs[i].section, section) && sc_streq(g_defs[i].key, key)) return i;
    return -1;
}

/* ============ Who ============ */

static int refuse(const char **why, const char *reason) {
    if (why) *why = reason;
    return -NXB_EPERM;
}

int settings_check_sender(const settings_who_t *who, const char **why) {
    if (why) *why = NULL;
    if (!who) return refuse(why, "no sender");
    if (who->link_pid == 0 || who->sender_pid != who->link_pid)
        return refuse(why, "sent by another process than the one that connected");
    if (!who->is_settings) return refuse(why, "not the Settings program the desktop started");
    return 0;
}

int settings_check_change(const settings_who_t *who, const char **why) {
    int r = settings_check_sender(who, why);
    if (r != 0) return r;
    if (who->locked) return refuse(why, "the screen is locked");
    if (!who->focused) return refuse(why, "Settings is not the active window");
    if (who->last_input_ms == 0 || who->now_ms < who->last_input_ms)
        return refuse(why, "no key or button reached Settings");
    if (!who->button_held && who->now_ms - who->last_input_ms > SETTINGS_INPUT_MS)
        return refuse(why, "no recent key or button in Settings");
    return 0;
}

/* ============ Messages ============ */

static void sc_copy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

int settings_check_set(const settings_set_t *m) {
    if (!m || m->reserved != 0 || (m->flags & ~SETTINGS_SET_PREVIEW)) return -NXB_EINVAL;
    const settings_def_t *d = settings_def(m->id);
    if (!d || m->value < d->min || m->value > d->max) return -NXB_EINVAL;
    if ((m->flags & SETTINGS_SET_PREVIEW) && !(d->flags & SETTINGS_F_PREVIEW)) return -NXB_EINVAL;
    return 0;
}

/* Non-empty, NUL-terminated, zero after the NUL, printable ASCII. Whether
 * the app exists is nxpolicy's decision. */
static int app_id_ok(const char id[SETTINGS_APPID_MAX]) {
    uint32_t n = 0;
    while (n < SETTINGS_APPID_MAX && id[n]) {
        if (id[n] < 0x20 || id[n] > 0x7E) return 0;
        n++;
    }
    if (n == 0 || n >= SETTINGS_APPID_MAX) return 0;
    for (; n < SETTINGS_APPID_MAX; n++) if (id[n]) return 0;
    return 1;
}

static int check_perm(const settings_perm_t *m, int reset) {
    if (!app_id_ok(m->app_id)) return -NXB_EINVAL;
    if (reset) return (m->perm == 0 && m->state == 0) ? 0 : -NXB_EINVAL;
    return (m->perm < SETTINGS_PERMS && m->state <= 2u) ? 0 : -NXB_EINVAL;
}

int settings_check_message(const void *data, uint32_t len, uint32_t handles, nxb_hdr_t *hdr,
                           uint32_t *type, const void **body, int *changes) {
    if (!hdr || !type || !body || !changes) return -NXB_EPROTO;
    *type = 0;
    *body = NULL;
    *changes = 0;
    nxb_msg_t msg;
    if (!data || handles != 0 || len < sizeof(*hdr) + sizeof(msg) || len > NXB_MSG_MAX) return -NXB_EPROTO;
    sc_copy(hdr, data, (uint32_t)sizeof(*hdr));
    if (hdr->magic != NXB_MAGIC || hdr->op != NXB_OP_MSG || hdr->flags != 0 || hdr->id == 0 ||
        hdr->len != len - (uint32_t)sizeof(*hdr)) return -NXB_EPROTO;
    sc_copy(&msg, (const uint8_t *)data + sizeof(*hdr), (uint32_t)sizeof(msg));
    if (msg.reserved != 0) return -NXB_EPROTO;
    *type = msg.type;
    const void *b = (const uint8_t *)data + sizeof(*hdr) + sizeof(msg);
    uint32_t n = len - (uint32_t)(sizeof(*hdr) + sizeof(msg)), want;
    switch (msg.type) {
        case SETTINGS_REQ_STATE:      want = (uint32_t)sizeof(settings_state_req_t); break;
        case SETTINGS_REQ_SET:        want = (uint32_t)sizeof(settings_set_t); break;
        case SETTINGS_REQ_ACTION:     want = (uint32_t)sizeof(settings_action_t); break;
        case SETTINGS_REQ_APPS:
        case SETTINGS_REQ_REFUSALS:   want = (uint32_t)sizeof(settings_page_t); break;
        case SETTINGS_REQ_PERM_SET:
        case SETTINGS_REQ_PERM_RESET: want = (uint32_t)sizeof(settings_perm_t); break;
        default: return -NXB_EINVAL;
    }
    if (n != want) return -NXB_EINVAL;
    *body = b;
    switch (msg.type) {
        case SETTINGS_REQ_STATE: {
            settings_state_req_t m;
            sc_copy(&m, b, (uint32_t)sizeof(m));
            return m.version == SETTINGS_PROTO_VERSION && m.reserved == 0 ? 0 : -NXB_EINVAL;
        }
        case SETTINGS_REQ_SET: {
            settings_set_t m;
            sc_copy(&m, b, (uint32_t)sizeof(m));
            *changes = 1;
            return settings_check_set(&m);
        }
        case SETTINGS_REQ_ACTION: {
            settings_action_t m;
            sc_copy(&m, b, (uint32_t)sizeof(m));
            *changes = 1;
            return m.reserved == 0 && m.action >= 1u && m.action < (uint32_t)SETTINGS_ACT_END ? 0 : -NXB_EINVAL;
        }
        case SETTINGS_REQ_APPS:
        case SETTINGS_REQ_REFUSALS: {
            settings_page_t m;
            sc_copy(&m, b, (uint32_t)sizeof(m));
            return m.reserved == 0 && m.first < 1024u ? 0 : -NXB_EINVAL;
        }
        default: {
            settings_perm_t m;
            sc_copy(&m, b, (uint32_t)sizeof(m));
            *changes = 1;
            return check_perm(&m, msg.type == SETTINGS_REQ_PERM_RESET);
        }
    }
}

int settings_is_protected(uint32_t type, const void *body) {
    if (!body) return 1;
    if (type == SETTINGS_REQ_PERM_SET || type == SETTINGS_REQ_PERM_RESET) return 1;
    if (type == SETTINGS_REQ_SET) {
        settings_set_t m;
        sc_copy(&m, body, (uint32_t)sizeof(m));
        const settings_def_t *d = settings_def(m.id);
        return !d || (d->flags & SETTINGS_F_PROTECTED) != 0;
    }
    if (type == SETTINGS_REQ_ACTION) {
        settings_action_t m;
        sc_copy(&m, body, (uint32_t)sizeof(m));
        return m.action == (uint32_t)SETTINGS_ACT_CLEAR_REFUSALS;
    }
    return 0;
}

int settings_pane_valid(const char *pane) {
    if (!pane || !pane[0]) return 0;
    for (int i = 0; pane[i]; i++) {
        char ch = pane[i];
        if (i >= SETTINGS_PANE_MAX - 1) return 0;
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-')) return 0;
    }
    return 1;
}
