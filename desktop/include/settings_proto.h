/*
 * NeolyxOS - System Settings: the requests Settings sends to the desktop
 *
 * Settings (/apps/Settings, desktop/viewhost/settings) is an ordinary
 * process: it cannot write /System/Config and does not own the theme, the
 * dock, Night Mode and so on. It asks the desktop over one NXBus link to
 * the service SETTINGS_SERVICE, which the desktop itself hosts and only
 * Settings may reach (shell/settings_service.c). Every rule about these
 * messages is in shell/settings_check.c.
 *
 * Both ends ship on the same system image. This is not an SDK interface:
 * SETTINGS_PROTO_VERSION must match exactly.
 *
 * A request is one NXBus link message: nxb_msg_t.type is SETTINGS_REQ_*,
 * the data is exactly the struct named beside it. The reply carries the
 * same id, NXB_F_REPLY, and either type = the request's type with the
 * reply struct, or NXB_F_ERROR and a negative NXB_E* code with no data.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef SETTINGS_PROTO_H
#define SETTINGS_PROTO_H

#include <stdint.h>

#define SETTINGS_SERVICE        "sys.settings"
#define SETTINGS_APP_NAME       "System Settings"   /* window title and launch name */
#define SETTINGS_PROTO_VERSION  1u

/* ============ Settings ============ */

/* Every setting that can be changed, in the order of the table in
 * settings_check.c. A choice is stored as its index. */
typedef enum {
    SET_APPEARANCE_MODE = 0,
    SET_APPEARANCE_ACCENT,
    SET_APPEARANCE_SIDEBAR,
    SET_DISPLAY_NIGHT_MODE,
    SET_DISPLAY_NIGHT_WARMTH,
    SET_SOUND_VOLUME,
    SET_SOUND_STARTUP,
    SET_SOUND_UI_EFFECTS,
    SET_KEYBOARD_REPEAT_RATE,
    SET_KEYBOARD_REPEAT_DELAY,
    SET_KEYBOARD_FN_KEYS,
    SET_MOUSE_TRACKING,
    SET_MOUSE_DOUBLE_CLICK,
    SET_MOUSE_NATURAL,
    SET_MOUSE_PRIMARY,
    SET_NOTIFY_DND,
    SET_NOTIFY_PREVIEWS,
    SET_NOTIFY_WHEN_LOCKED,
    SET_DATETIME_24H,
    SET_DATETIME_SECONDS,
    SET_UPDATE_AUTO_CHECK,
    SET_UPDATE_AUTO_DOWNLOAD,
    SET_UPDATE_SECURITY,
    SET_DOCK_LAYOUT,
    SET_DOCK_POSITION,
    SET_DOCK_ICON_SIZE,
    SET_DOCK_MAGNIFICATION,
    SET_DOCK_MAGNIFICATION_SIZE,    /* percent */
    SET_DOCK_AUTOHIDE,
    SET_USERS_POWER_BUTTONS,
    /* protected: see SETTINGS_F_PROTECTED in settings_check.h */
    SET_USERS_AUTO_LOGIN,
    SET_USERS_PASSWORD_HINTS,
    SET_SECURITY_APPS_FROM,
    SET_SECURITY_REQUIRE_PASSWORD,
    SET_PASSWORDS_MIN_LENGTH,
    SET_PASSWORDS_MAX_ATTEMPTS,
    SET_PASSWORDS_AUTO_LOCK,
    SET_COUNT
} settings_id_t;

/* ============ Requests ============ */

#define SETTINGS_REQ_STATE        1u    /* settings_state_req_t  -> settings_state_t */
#define SETTINGS_REQ_SET          2u    /* settings_set_t        -> settings_done_t */
#define SETTINGS_REQ_ACTION       3u    /* settings_action_t     -> settings_done_t */
#define SETTINGS_REQ_APPS         4u    /* settings_page_t       -> settings_apps_t */
#define SETTINGS_REQ_REFUSALS     5u    /* settings_page_t       -> settings_refusals_t */
#define SETTINGS_REQ_PERM_SET     6u    /* settings_perm_t       -> settings_done_t */
#define SETTINGS_REQ_PERM_RESET   7u    /* settings_perm_t (perm and state 0) -> settings_done_t */
/* Desktop to Settings, NXB_F_ONEWAY: show a page */
#define SETTINGS_MSG_SHOW         0x100u    /* settings_show_t */

typedef struct {
    uint32_t version;       /* SETTINGS_PROTO_VERSION */
    uint32_t reserved;      /* 0 */
} settings_state_req_t;

#define SETTINGS_SET_PREVIEW  0x1u  /* apply now, do not save (a slider being dragged) */
typedef struct {
    uint32_t id;            /* settings_id_t */
    int32_t  value;
    uint32_t flags;         /* SETTINGS_SET_* */
    uint32_t reserved;      /* 0 */
} settings_set_t;

typedef enum {
    SETTINGS_ACT_NOTIFY_TEST = 1,
    SETTINGS_ACT_NOTIFY_CLEAR,
    SETTINGS_ACT_OPEN_TASK_MANAGER,
    SETTINGS_ACT_OPEN_FONT_MANAGER,
    SETTINGS_ACT_CLEAR_REFUSALS,    /* protected */
    SETTINGS_ACT_END
} settings_action_id_t;
typedef struct {
    uint32_t action;        /* settings_action_id_t */
    uint32_t reserved;      /* 0 */
} settings_action_t;

typedef struct {
    int32_t  result;        /* 0, or for PERM_* a negative NXPOLICY_ERR_*; 1: applied but not saved */
    uint32_t reserved;
} settings_done_t;
#define SETTINGS_NOT_SAVED  1

typedef struct {
    uint32_t first;         /* index of the first entry wanted */
    uint32_t reserved;      /* 0 */
} settings_page_t;

#define SETTINGS_PERMS       10     /* NXPERM_COUNT (checked where both are known) */
#define SETTINGS_APPID_MAX   96     /* NXPOLICY_ID_MAX */
#define SETTINGS_NAME_MAX    48     /* NXPOLICY_NAME_MAX */

typedef struct {
    char     app_id[SETTINGS_APPID_MAX];    /* NUL-terminated, the rest zero */
    uint32_t perm;          /* nxpolicy_perm_t */
    uint32_t state;         /* nxpolicy_state_t */
} settings_perm_t;

/* ============ Replies ============ */

typedef struct {
    uint32_t version;
    uint32_t prefs_ok;          /* the preferences file could be loaded */
    int32_t  values[SET_COUNT]; /* always in range; the default when nothing is stored */
    uint32_t night_percent;     /* Night Mode strength in force, 0 = off */
    uint32_t glass_active;      /* the frosted glass picture exists */
    uint32_t dock_available;
    uint32_t dock_apps;
    uint32_t firewall_on;
    uint32_t firewall_blocked;
    uint32_t firewall_active;
    uint32_t notifications;
    uint32_t policy_apps;
    uint32_t policy_refusals;
    int32_t  policy_load;       /* nxpolicy_load's result, 0 when not loaded yet */
} settings_state_t;

typedef struct {
    char     id[SETTINGS_APPID_MAX];
    char     name[SETTINGS_NAME_MAX];
    uint32_t cls;               /* nxpolicy_class_t */
    uint32_t registered;
    uint32_t overrides;
    uint8_t  state[SETTINGS_PERMS];
    uint8_t  enforced[SETTINGS_PERMS];
} settings_app_t;
#define SETTINGS_APPS_PAGE   5
typedef struct {
    uint32_t total;             /* apps in the store */
    uint32_t count;             /* entries here */
    settings_app_t app[SETTINGS_APPS_PAGE];
} settings_apps_t;

typedef struct {
    char     id[SETTINGS_APPID_MAX];
    uint32_t perm;
    uint32_t count;
} settings_refusal_t;
#define SETTINGS_REFUSALS_PAGE  8
typedef struct {
    uint32_t total;
    uint32_t count;
    settings_refusal_t refusal[SETTINGS_REFUSALS_PAGE];
} settings_refusals_t;

/* ============ Show a page ============ */

#define SETTINGS_PANE_MAX    32
#define SETTINGS_SSID_MAX    33     /* NXNET_SSID_MAX and the NUL */
typedef struct {
    char pane[SETTINGS_PANE_MAX];   /* pane id, NUL-terminated */
    char ssid[SETTINGS_SSID_MAX];   /* "network": open the join sheet for it; "" for none */
    char reserved[3];
} settings_show_t;

#define SETTINGS_DATA_MAX  1000     /* NXB_LINK_DATA_MAX */
_Static_assert(sizeof(settings_state_t) <= SETTINGS_DATA_MAX, "STATE fits one link message");
_Static_assert(sizeof(settings_apps_t) <= SETTINGS_DATA_MAX, "APPS fits one link message");
_Static_assert(sizeof(settings_refusals_t) <= SETTINGS_DATA_MAX, "REFUSALS fits one link message");

#endif /* SETTINGS_PROTO_H */
