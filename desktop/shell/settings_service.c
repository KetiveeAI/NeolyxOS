/*
 * NeolyxOS - System Settings, desktop side (see settings_service.h)
 *
 * Trust: a link is given only to the Settings program the desktop started
 * (its PID, never a window title). The kernel stamps every message with the
 * sender's PID, so each request is checked again on arrival: same process,
 * still the Settings program. A request that changes something also needs
 * the Settings window to be active, the screen unlocked and a key or button
 * in that window just before (settings_check_change).
 *
 * Every applied change is written to the log by the store that keeps it
 * (settings_prefs.c, dock.c, nxpolicy.c), and every refusal here.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdint.h>
#include <stddef.h>
#include "settings_service.h"
#include "settings_check.h"
#include "nxbus/nxbus_broker.h"
#include "nxserver/nxserver.h"
#include "views/settings_internal.h"
#include "../include/desktop_shell.h"
#include "../include/nxsyscall.h"
#include "../include/nxui.h"
#include "../include/nxappearance.h"
#include "../include/control_center.h"
#include "../include/notification_center.h"
#include "../include/dock.h"
#include "../include/nxpolicy.h"
#include "../include/nxpassword.h"
#include "../include/nxnet.h"
#include "../include/lock_screen.h"
#include "../include/setup_assistant.h"

extern int desktop_launch_app(const char *name);

_Static_assert(SETTINGS_PERMS == NXPERM_COUNT, "settings_proto.h knows every permission");
_Static_assert(SETTINGS_APPID_MAX == NXPOLICY_ID_MAX && SETTINGS_NAME_MAX == NXPOLICY_NAME_MAX, "app id sizes");
_Static_assert(SETTINGS_SSID_MAX == NXNET_SSID_MAX + 1, "SSID size");
_Static_assert(SETTINGS_DATA_MAX == NXB_LINK_DATA_MAX, "link message size");

#define SS_LINKS           4        /* Settings has one window; a second copy may still be closing */
#define SS_MSGS_PER_POLL   16
#define SS_REFUSED_LOG_MS  1000u
#define SS_SHOW_WAIT_MS    30000u   /* a page asked for before Settings has connected */

typedef struct {
    nx_handle_t  link;              /* 0 = free */
    nxbus_peer_t peer;
    uint64_t     refused_log_ms;
} ss_link_t;

static ss_link_t       g_links[SS_LINKS];
static settings_show_t g_show;      /* page to show once Settings connects */
static uint64_t        g_show_ms;   /* 0 = none */

static void ss_zero(void *p, uint32_t n) {
    uint8_t *d = (uint8_t *)p;
    for (uint32_t i = 0; i < n; i++) d[i] = 0;
}

static void ss_bytes(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

/* ============ Links ============ */

static void link_drop(ss_link_t *l, const char *why) {
    if (!l->link) return;
    if (nx_handle_close(l->link) != 0) settings_log("service: closing a link failed");
    settings_log2("service: Settings disconnected: ", why);
    ss_zero(l, (uint32_t)sizeof(*l));
}

/* 0 sent, or a negative errno. */
static int link_send(ss_link_t *l, uint16_t flags, uint32_t id, uint32_t type, const void *data, uint32_t len) {
    static uint8_t tx[NXB_MSG_MAX];
    if (len > NXB_LINK_DATA_MAX) return -NXB_EMSGSIZE;
    nxb_hdr_t h = { NXB_MAGIC, NXB_OP_MSG, flags, id, (uint32_t)sizeof(nxb_msg_t) + len };
    nxb_msg_t m = { 0 };
    m.type = type;
    ss_bytes(tx, &h, (uint32_t)sizeof(h));
    ss_bytes(tx + sizeof(h), &m, (uint32_t)sizeof(m));
    if (len) ss_bytes(tx + sizeof(h) + sizeof(m), data, len);
    nx_chan_msg_t cm = { 0 };
    cm.data = (uint64_t)(uintptr_t)tx;
    cm.data_len = (uint32_t)(sizeof(h) + sizeof(m)) + len;
    return nx_chan_send(l->link, &cm);
}

/* The one reply a request gets. A Settings that does not read its replies
 * loses the link: it waits for each reply, so its queue is never full. */
static void link_reply(ss_link_t *l, uint32_t id, uint32_t type, const void *data, uint32_t len) {
    if (link_send(l, NXB_F_REPLY, id, type, data, len) != 0) link_drop(l, "it does not take replies");
}
static void link_error(ss_link_t *l, uint32_t id, int code) {
    if (link_send(l, NXB_F_REPLY | NXB_F_ERROR, id, (uint32_t)code, NULL, 0) != 0)
        link_drop(l, "it does not take replies");
}

static int svc_allow(const nxbus_peer_t *caller, void *ctx) {
    (void)ctx;
    return caller && desktop_app_started_pid(SETTINGS_APP_NAME, caller->pid);
}

static void send_show(ss_link_t *l) {
    if (g_show_ms == 0) return;
    int fresh = nx_gettime() - g_show_ms <= SS_SHOW_WAIT_MS;
    if (fresh && link_send(l, NXB_F_ONEWAY, 1, SETTINGS_MSG_SHOW, &g_show, (uint32_t)sizeof(g_show)) != 0)
        settings_log("service: could not tell Settings which page to show");
    g_show_ms = 0;
}

static int svc_accept(const nxbus_peer_t *caller, nx_handle_t link, void *ctx) {
    (void)ctx;
    for (int i = 0; i < SS_LINKS; i++) {
        if (g_links[i].link) continue;
        ss_zero(&g_links[i], (uint32_t)sizeof(g_links[i]));
        g_links[i].link = link;
        g_links[i].peer = *caller;
        send_show(&g_links[i]);
        return 0;
    }
    settings_log("service: too many copies of Settings");
    return -1;
}

/* ============ Who ============ */

/* The window of a process: the active one when it has several. */
static const desktop_window_t *window_of(uint32_t pid) {
    const desktop_window_t *found = NULL;
    if (pid == 0) return NULL;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        const desktop_window_t *w = desktop_window_slot(i);
        if (!w || !w->id || nxserver_window_pid(w->id) != pid) continue;
        if (!found || w->focused) found = w;
    }
    return found;
}

static void who_is(const ss_link_t *l, uint32_t sender_pid, settings_who_t *who) {
    const desktop_window_t *w = window_of(l->peer.pid);
    who->is_settings = desktop_app_started_pid(SETTINGS_APP_NAME, sender_pid);
    who->link_pid = l->peer.pid;
    who->sender_pid = sender_pid;
    who->locked = lock_screen_is_active() || setup_assistant_active();
    who->focused = w && w->focused && w->visible && !w->minimized;
    who->button_held = desktop_mouse_buttons() != 0;
    who->now_ms = nx_gettime();
    who->last_input_ms = w ? w->input_ms : 0;
}

static void log_refused(ss_link_t *l, const char *why) {
    uint64_t now = nx_gettime();
    if (l->refused_log_ms && now - l->refused_log_ms < SS_REFUSED_LOG_MS) return;
    l->refused_log_ms = now;
    settings_log2("service: request refused: ", why);
}

/* ============ Reading ============ */

static int32_t stored(uint32_t id) {
    const settings_def_t *d = settings_def(id);
    if (!d) return 0;
    switch (d->kind) {
        case SETTINGS_BOOL:   return sprefs_get_bool(d->section, d->key, d->def);
        case SETTINGS_CHOICE: return sprefs_get_choice(d->section, d->key, d->choices, d->max + 1, d->def);
        default:              return sprefs_get_int(d->section, d->key, d->def, d->min, d->max);
    }
}

/* What is in force now: live state where the desktop has it, else what is stored. */
static int32_t current(uint32_t id) {
    const settings_def_t *d = settings_def(id);
    int32_t v;
    const control_center_state_t *cc = control_center_get_state();
    const nxpw_policy_t *pw = nxpw_policy();
    int mag_on = 0;
    float mag = 0.0f;
    if (!d) return 0;
    switch (id) {
        case SET_APPEARANCE_MODE:    v = nxui_appearance() == NXUI_APPEARANCE_DARK ? 1 : 0; break;
        case SET_DISPLAY_NIGHT_MODE: v = desktop_get_night_mode() > 0.001f ? 1 : 0; break;
        case SET_SOUND_VOLUME:       v = cc ? cc->volume : stored(id); break;
        case SET_DOCK_LAYOUT:        v = (int32_t)dock_get_layout(); break;
        case SET_DOCK_POSITION:      v = (int32_t)dock_get_position(); break;
        case SET_DOCK_ICON_SIZE:     v = dock_get_icon_size(); break;
        case SET_DOCK_AUTOHIDE:      v = dock_get_autohide() ? 1 : 0; break;
        case SET_DOCK_MAGNIFICATION:
        case SET_DOCK_MAGNIFICATION_SIZE:
            if (dock_get_magnification(&mag_on, &mag) != DOCK_OK) return d->def;
            v = id == SET_DOCK_MAGNIFICATION ? (mag_on ? 1 : 0) : (int32_t)(mag * 100.0f + 0.5f);
            break;
        case SET_PASSWORDS_MIN_LENGTH:   v = pw->min_length; break;
        case SET_PASSWORDS_MAX_ATTEMPTS: v = pw->max_failed_attempts; break;
        case SET_PASSWORDS_AUTO_LOCK:    v = pw->auto_lock_minutes; break;
        default:                         v = stored(id); break;
    }
    return v < d->min || v > d->max ? d->def : v;
}

static void req_state(ss_link_t *l, uint32_t id) {
    static settings_state_t st;
    const control_center_state_t *cc = control_center_get_state();
    const dock_state_t *dock = dock_get_state();
    int load = 0, n;
    ss_zero(&st, (uint32_t)sizeof(st));
    st.version = SETTINGS_PROTO_VERSION;
    st.prefs_ok = sprefs_init() == 0;
    for (uint32_t i = 0; i < (uint32_t)SET_COUNT; i++) st.values[i] = current(i);
    st.night_percent = (uint32_t)(desktop_get_night_mode() * 100.0f + 0.5f);
    st.glass_active = nxui_wallpaper_blurred() != NULL;
    st.dock_available = dock != NULL;
    st.dock_apps = dock && dock->icon_count > 0 ? (uint32_t)dock->icon_count : 0;
    if (cc) {
        st.firewall_on = cc->firewall.enabled ? 1u : 0u;
        st.firewall_blocked = cc->blocked_count > 0 ? (uint32_t)cc->blocked_count : 0;
        st.firewall_active = cc->active_connections > 0 ? (uint32_t)cc->active_connections : 0;
    }
    n = notification_get_count();
    st.notifications = n > 0 ? (uint32_t)n : 0;
    n = nxpolicy_app_count();
    st.policy_apps = n > 0 ? (uint32_t)n : 0;
    n = nxpolicy_denial_count();
    st.policy_refusals = n > 0 ? (uint32_t)n : 0;
    st.policy_load = nxpolicy_loaded(&load) ? load : 0;
    link_reply(l, id, SETTINGS_REQ_STATE, &st, (uint32_t)sizeof(st));
}

static void req_apps(ss_link_t *l, uint32_t id, uint32_t first) {
    static settings_apps_t out;
    int total = nxpolicy_app_count();
    ss_zero(&out, (uint32_t)sizeof(out));
    out.total = total > 0 ? (uint32_t)total : 0;
    for (uint32_t i = first; i < out.total && out.count < SETTINGS_APPS_PAGE; i++) {
        nxpolicy_app_info_t info;
        if (nxpolicy_app_at((int)i, &info) != NXPOLICY_OK) break;
        settings_app_t *a = &out.app[out.count++];
        sx_strcpy(a->id, info.id, (int)sizeof(a->id));
        sx_strcpy(a->name, info.name, (int)sizeof(a->name));
        a->cls = (uint32_t)info.cls;
        a->registered = info.registered ? 1u : 0u;
        a->overrides = info.overrides > 0 ? (uint32_t)info.overrides : 0;
        for (int p = 0; p < NXPERM_COUNT; p++) {
            a->state[p] = (uint8_t)nxpolicy_query(info.id, (nxpolicy_perm_t)p);
            a->enforced[p] = nxpolicy_enforcer((nxpolicy_perm_t)p) != NXPOLICY_ENFORCER_NONE;
        }
    }
    link_reply(l, id, SETTINGS_REQ_APPS, &out, (uint32_t)sizeof(out));
}

static void req_refusals(ss_link_t *l, uint32_t id, uint32_t first) {
    static settings_refusals_t out;
    int total = nxpolicy_denial_count();
    ss_zero(&out, (uint32_t)sizeof(out));
    out.total = total > 0 ? (uint32_t)total : 0;
    for (uint32_t i = first; i < out.total && out.count < SETTINGS_REFUSALS_PAGE; i++) {
        nxpolicy_denial_t d;
        if (nxpolicy_denial_at((int)i, &d) != NXPOLICY_OK) break;
        settings_refusal_t *r = &out.refusal[out.count++];
        sx_strcpy(r->id, d.id, (int)sizeof(r->id));
        r->perm = (uint32_t)d.perm;
        r->count = d.count;
    }
    link_reply(l, id, SETTINGS_REQ_REFUSALS, &out, (uint32_t)sizeof(out));
}

/* ============ Changing ============ */

static void apply_appearance(int dark) {
    nxui_set_appearance(dark ? NXUI_APPEARANCE_DARK : NXUI_APPEARANCE_LIGHT);
    appearance_settings_t *a = nxappearance_get();
    if (a) a->theme = dark ? THEME_DARK : THEME_LIGHT;
    control_center_state_t *cc = control_center_get_state();
    if (cc) cc->dark_mode.enabled = dark;       /* keep the Control Center tile in step */
}

/* 0 saved (or unchanged), SETTINGS_NOT_SAVED. */
static int save(uint32_t id, int32_t v) {
    const settings_def_t *d = settings_def(id);
    int r;
    if (!d) return SETTINGS_NOT_SAVED;
    if (d->kind == SETTINGS_BOOL) r = sprefs_set_bool(d->section, d->key, v);
    else if (d->kind == SETTINGS_CHOICE) r = sprefs_set_choice(d->section, d->key, d->choices, d->max + 1, v);
    else r = sprefs_set_int(d->section, d->key, v, d->min, d->max);
    return r == 0 ? 0 : SETTINGS_NOT_SAVED;
}

static int apply_dock(uint32_t id, int32_t v) {
    int on = 0, r;
    float mag = DOCK_MAG_SIZE_DEFAULT;
    if (dock_get_magnification(&on, &mag) != DOCK_OK) return -NXB_EINVAL;
    switch (id) {
        case SET_DOCK_LAYOUT:             r = dock_set_layout((dock_layout_t)v); break;
        case SET_DOCK_POSITION:           r = dock_set_position((dock_position_t)v); break;
        case SET_DOCK_ICON_SIZE:          r = dock_set_icon_size(v); break;
        case SET_DOCK_MAGNIFICATION:      r = dock_set_magnification(v, mag); break;
        case SET_DOCK_MAGNIFICATION_SIZE: r = dock_set_magnification(on, (float)v / 100.0f); break;
        case SET_DOCK_AUTOHIDE:           r = dock_set_autohide(v); break;
        default:                          return -NXB_EINVAL;
    }
    if (r == DOCK_OK) return 0;
    return r == DOCK_ERR_PERSIST ? SETTINGS_NOT_SAVED : -NXB_EINVAL;
}

/* m passed settings_check_set. 0, SETTINGS_NOT_SAVED or a negative code. */
static int apply_set(const settings_set_t *m) {
    const settings_def_t *d = settings_def(m->id);
    int preview = (m->flags & SETTINGS_SET_PREVIEW) != 0;
    if (!d) return -NXB_EINVAL;
    if (d->flags & SETTINGS_F_DOCK) return apply_dock(m->id, m->value);
    switch (m->id) {
        case SET_APPEARANCE_MODE:
            apply_appearance(m->value);
            break;
        case SET_DISPLAY_NIGHT_MODE:
            desktop_set_night_mode(m->value ? (float)stored(SET_DISPLAY_NIGHT_WARMTH) / 100.0f : 0.0f);
            break;
        case SET_DISPLAY_NIGHT_WARMTH:
            if (desktop_get_night_mode() > 0.001f) desktop_set_night_mode((float)m->value / 100.0f);
            break;
        case SET_SOUND_VOLUME:
            control_center_set_volume(m->value);
            break;
        case SET_PASSWORDS_MIN_LENGTH:
        case SET_PASSWORDS_MAX_ATTEMPTS:
        case SET_PASSWORDS_AUTO_LOCK: {
            nxpw_policy_t p = *nxpw_policy();
            if (m->id == SET_PASSWORDS_MIN_LENGTH) p.min_length = m->value;
            else if (m->id == SET_PASSWORDS_MAX_ATTEMPTS) p.max_failed_attempts = m->value;
            else p.auto_lock_minutes = m->value;
            if (nxpw_policy_set(&p) != 0) {
                settings_log("passwords: rejected an out-of-range rule; the previous rules stay");
                return -NXB_EINVAL;
            }
            break;
        }
        default:
            break;
    }
    return preview ? 0 : save(m->id, m->value);
}

static int run_action(uint32_t action) {
    switch (action) {
        case SETTINGS_ACT_NOTIFY_TEST: {
            uint32_t id = notification_push("System Settings", "Test notification", "Notifications are working.",
                                            0xFF0A84FF);
            settings_log(id ? "notifications: test sent" : "notifications: test failed (center full?)");
            return id ? 0 : -NXB_EAGAIN;
        }
        case SETTINGS_ACT_NOTIFY_CLEAR:
            notification_clear_all();
            settings_log("notifications: cleared all");
            return 0;
        case SETTINGS_ACT_OPEN_TASK_MANAGER:
            return desktop_launch_app("Task Manager") == 0 ? 0 : -NXB_ENOENT;
        case SETTINGS_ACT_OPEN_FONT_MANAGER:
            for (int i = 0; i < MAX_WINDOWS; i++) {
                const desktop_window_t *w = desktop_window_slot(i);
                /* PID 0: drawn by the shell, not an app that took the name */
                if (w && w->id && nxserver_window_pid(w->id) == 0 && sx_streq(w->title, "Font Manager"))
                    return desktop_activate_window(w->id) == 0 ? 0 : -NXB_ENOENT;
            }
            return desktop_launch_app("Font Manager") == 0 ? 0 : -NXB_ENOENT;
        case SETTINGS_ACT_CLEAR_REFUSALS:
            nxpolicy_clear_denials();
            settings_log("app permissions: list of refusals cleared");
            return 0;
        default:
            return -NXB_EINVAL;
    }
}

/* ============ Requests ============ */

static void serve_one(ss_link_t *l, const void *data, uint32_t len, uint32_t handles, uint32_t sender_pid) {
    nxb_hdr_t h;
    uint32_t type = 0;
    const void *body = NULL;
    int changes = 0;
    const char *why = NULL;
    settings_who_t who;
    who_is(l, sender_pid, &who);
    if (settings_check_sender(&who, &why) != 0) {
        settings_log2("service: link closed: ", why);
        link_drop(l, "sender refused");
        return;
    }
    int r = settings_check_message(data, len, handles, &h, &type, &body, &changes);
    if (r == -NXB_EPROTO) {
        settings_log("service: malformed message; link closed");
        link_drop(l, "malformed message");
        return;
    }
    if (r != 0) {
        log_refused(l, "unknown request, wrong size or value out of range");
        link_error(l, h.id, r);
        return;
    }
    if (changes && (r = settings_check_change(&who, &why)) != 0) {
        log_refused(l, why);
        link_error(l, h.id, r);
        return;
    }
    /* Allowed on the same checks as the rest (owner's decision 2026-12-23,
     * docs/desktop/proposals/settings-process.md), with its own audit line. */
    if (changes && settings_is_protected(type, body))
        settings_log("service: AUDIT change of a security setting accepted");
    settings_done_t done = { 0, 0 };
    switch (type) {
        case SETTINGS_REQ_STATE:
            req_state(l, h.id);
            return;
        case SETTINGS_REQ_APPS:
        case SETTINGS_REQ_REFUSALS: {
            settings_page_t m;
            ss_bytes(&m, body, (uint32_t)sizeof(m));
            if (type == SETTINGS_REQ_APPS) req_apps(l, h.id, m.first);
            else req_refusals(l, h.id, m.first);
            return;
        }
        case SETTINGS_REQ_SET: {
            settings_set_t m;
            ss_bytes(&m, body, (uint32_t)sizeof(m));
            r = apply_set(&m);
            break;
        }
        case SETTINGS_REQ_ACTION: {
            settings_action_t m;
            ss_bytes(&m, body, (uint32_t)sizeof(m));
            r = run_action(m.action);
            break;
        }
        case SETTINGS_REQ_PERM_SET:
        case SETTINGS_REQ_PERM_RESET: {
            settings_perm_t m;
            ss_bytes(&m, body, (uint32_t)sizeof(m));
            done.result = type == SETTINGS_REQ_PERM_SET
                              ? nxpolicy_set(m.app_id, (nxpolicy_perm_t)m.perm, (nxpolicy_state_t)m.state)
                              : nxpolicy_reset_app(m.app_id);
            link_reply(l, h.id, type, &done, (uint32_t)sizeof(done));
            return;
        }
        default:
            r = -NXB_EINVAL;
            break;
    }
    if (r < 0) { link_error(l, h.id, r); return; }
    done.result = r;
    link_reply(l, h.id, type, &done, (uint32_t)sizeof(done));
}

void settings_service_poll(void) {
    static uint8_t rx[NX_CHAN_DATA_MAX];
    for (int i = 0; i < SS_LINKS; i++) {
        ss_link_t *l = &g_links[i];
        for (int n = 0; n < SS_MSGS_PER_POLL && l->link; n++) {
            nx_handle_t hs[NX_CHAN_HANDLES_MAX];
            nx_chan_msg_t m = { 0 };
            m.data = (uint64_t)(uintptr_t)rx;
            m.handles = (uint64_t)(uintptr_t)hs;
            m.data_len = (uint32_t)sizeof(rx);
            m.handle_count = NX_CHAN_HANDLES_MAX;
            int r = nx_chan_recv(l->link, &m);
            if (r == -NXB_EAGAIN) break;
            if (r != 0) { link_drop(l, r == -NXB_EPIPE ? "closed" : "receive failed"); break; }
            for (uint32_t k = 0; k < m.handle_count && k < NX_CHAN_HANDLES_MAX; k++)
                if (hs[k] > 0) (void)nx_handle_close(hs[k]);
            serve_one(l, rx, m.data_len <= sizeof(rx) ? m.data_len : 0, m.handle_count, m.sender_pid);
        }
    }
}

/* ============ Start ============ */

/* What Settings saved last time and nothing else applies at start. The
 * defaults of -1 mean "never set": the desktop then keeps its own. */
static void restore_saved(void) {
    if (sprefs_init() != 0) return;
    const settings_def_t *mode = settings_def(SET_APPEARANCE_MODE), *vol = settings_def(SET_SOUND_VOLUME);
    if (!mode || !vol) return;
    int dark = sprefs_get_choice(mode->section, mode->key, mode->choices, mode->max + 1, -1);
    if (dark >= 0) {
        apply_appearance(dark);
        settings_log(dark ? "restored appearance: dark" : "restored appearance: light");
    }
    if (stored(SET_DISPLAY_NIGHT_MODE)) {
        desktop_set_night_mode((float)stored(SET_DISPLAY_NIGHT_WARMTH) / 100.0f);
        settings_log("restored night mode: on");
    }
    int v = sprefs_get_int(vol->section, vol->key, -1, vol->min, vol->max);
    control_center_state_t *cc = control_center_get_state();
    if (v >= 0 && cc) cc->volume = v;       /* no volume indicator at start */
}

int settings_service_init(void) {
    restore_saved();
    static const nxbus_hosted_t svc = { SETTINGS_SERVICE, svc_allow, svc_accept, NULL };
    int r = nxbus_broker_host(&svc);
    if (r != 0) settings_log("service: ERROR: the message bus did not accept it; Settings can change nothing");
    return r;
}

/* ============ Opening pages ============ */

static int open_show(const char *pane, const char *ssid) {
    if (!settings_pane_valid(pane)) { settings_log("open: invalid page name"); return -1; }
    ss_zero(&g_show, (uint32_t)sizeof(g_show));
    sx_strcpy(g_show.pane, pane, (int)sizeof(g_show.pane));
    if (ssid) sx_strcpy(g_show.ssid, ssid, (int)sizeof(g_show.ssid));
    g_show_ms = nx_gettime();
    if (g_show_ms == 0) g_show_ms = 1;      /* 0 means none */
    settings_log2("open page: ", pane);
    for (int i = 0; i < SS_LINKS; i++) {
        ss_link_t *l = &g_links[i];
        const desktop_window_t *w = l->link ? window_of(l->peer.pid) : NULL;
        if (!w || !desktop_app_started_pid(SETTINGS_APP_NAME, l->peer.pid)) continue;
        send_show(l);
        return desktop_activate_window(w->id);
    }
    if (desktop_launch_app(SETTINGS_APP_NAME) != 0) {
        g_show_ms = 0;
        settings_log("open: Settings did not start");
        return -1;
    }
    return 0;
}

int settings_open_pane(const char *pane) { return open_show(pane, NULL); }
int settings_open_join(const char *ssid) { return open_show("network", ssid); }
