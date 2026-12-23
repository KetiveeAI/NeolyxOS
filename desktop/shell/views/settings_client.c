/*
 * NeolyxOS - System Settings: the program's side of "sys.settings"
 *
 * Settings changes nothing itself. This file holds the link to the desktop
 * (settings_proto.h), a copy of the state the desktop last sent, and the
 * sprefs_* calls the panes use, answered from that copy. Requests wait for
 * their reply (one desktop frame, at most SC_REPLY_MS); drawing never sends
 * any.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "settings_internal.h"
#include "../settings_check.h"
#include "nxbus.h"
#include "nxsyscall.h"
#include "network_indicator.h"

#define SC_REPLY_MS     1000u
#define SC_REFRESH_MS   1000u
#define SC_RETRY_MS     5000u

static struct {
    nxbus_conn_t     bus;
    nx_handle_t      link;          /* 0 = not connected */
    uint32_t         next_id;
    int              have_state;
    settings_state_t st;
    uint64_t         state_ms;      /* time of the last STATE, 0 = ask again soon */
    uint64_t         retry_ms;      /* time of the last connection attempt */
    int              result;        /* of the last change: 0, SETTINGS_NOT_SAVED or negative */
    int              show_pending;
    settings_show_t  show;
    nxbus_msg_t      msg;
    uint32_t         app_count;
    settings_app_t   apps[SC_APPS_MAX];
    uint32_t         refusal_count;
    settings_refusal_t refusals[SETTINGS_REFUSALS_PAGE];
} C;

static void sc_bytes(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

/* ============ Link ============ */

static void disconnect(const char *why) {
    if (C.link > 0) (void)nx_handle_close(C.link);
    C.link = 0;
    nxbus_close(&C.bus);
    settings_log2("not connected to the desktop: ", why);
}

static int connect(void) {
    C.retry_ms = nx_gettime();
    int r = nxbus_open(&C.bus);
    if (r != 0) { settings_log("the message bus did not answer"); return r; }
    r = nxbus_connect(&C.bus, SETTINGS_SERVICE, &C.link, 0);
    if (r != 0 || C.link <= 0) {
        C.link = 0;
        disconnect("the desktop refused; open Settings from the Dock or the App Drawer");
        return r != 0 ? r : -NXB_ENOENT;
    }
    return 0;
}

/* A message that is not the reply being waited for. */
static void take_other(const nxbus_msg_t *m) {
    if ((m->flags & NXB_F_ONEWAY) && m->type == SETTINGS_MSG_SHOW && m->len == sizeof(settings_show_t)) {
        sc_bytes(&C.show, m->data, (uint32_t)sizeof(C.show));
        C.show.pane[SETTINGS_PANE_MAX - 1] = '\0';
        C.show.ssid[SETTINGS_SSID_MAX - 1] = '\0';
        C.show_pending = settings_pane_valid(C.show.pane);
    }
}

/* Send and wait. 0 with out filled, or a negative code. */
static int request(uint32_t type, const void *data, uint32_t len, void *out, uint32_t out_len) {
    if (C.link <= 0) return -NXB_EPIPE;
    if (++C.next_id == 0) C.next_id = 1;
    uint32_t id = C.next_id;
    int r = nxbus_link_send(C.link, 0, id, type, data, len);
    uint64_t start = nx_gettime();
    while (r == 0) {
        uint64_t spent = nx_gettime() - start;
        if (spent >= SC_REPLY_MS) { settings_log("the desktop did not answer in time"); return -NXB_ETIMEDOUT; }
        r = nxbus_link_recv(C.link, &C.msg, (uint32_t)(SC_REPLY_MS - spent));
        if (r == 0) continue;           /* timed out: the check above ends it */
        if (r < 0) break;
        r = 0;
        if (!(C.msg.flags & NXB_F_REPLY) || C.msg.id != id) { take_other(&C.msg); continue; }
        if (C.msg.flags & NXB_F_ERROR) {
            int code = (int)(int32_t)C.msg.type;
            return code < 0 ? code : -NXB_EPROTO;
        }
        if (C.msg.type != type || C.msg.len != out_len) { r = -NXB_EPROTO; break; }
        sc_bytes(out, C.msg.data, out_len);
        return 0;
    }
    disconnect(r == -NXB_EPIPE ? "the link closed" : "the link failed");
    return r;
}

/* ============ State ============ */

static int refresh(void) {
    settings_state_req_t q = { SETTINGS_PROTO_VERSION, 0 };
    static settings_state_t st;
    int r = request(SETTINGS_REQ_STATE, &q, (uint32_t)sizeof(q), &st, (uint32_t)sizeof(st));
    if (r != 0) return r;
    if (st.version != SETTINGS_PROTO_VERSION) { disconnect("another version of the desktop"); return -NXB_EPROTO; }
    for (uint32_t i = 0; i < (uint32_t)SET_COUNT; i++) {
        const settings_def_t *d = settings_def(i);
        if (st.values[i] < d->min || st.values[i] > d->max) st.values[i] = d->def;
    }
    C.st = st;
    C.have_state = 1;
    C.state_ms = nx_gettime();
    nxui_appearance_t want = st.values[SET_APPEARANCE_MODE] ? NXUI_APPEARANCE_DARK : NXUI_APPEARANCE_LIGHT;
    if (nxui_appearance() != want) nxui_set_appearance(want);
    return 0;
}

int sset_start(void) {
    for (uint32_t i = 0; i < (uint32_t)SET_COUNT; i++) C.st.values[i] = settings_def(i)->def;
    int r = connect();
    return r != 0 ? r : refresh();
}

int sset_poll(void) {
    uint64_t now = nx_gettime();
    if (C.link <= 0) {
        if (now - C.retry_ms < SC_RETRY_MS) return 0;
        return connect() == 0 && refresh() == 0;
    }
    int r;
    while ((r = nxbus_link_recv(C.link, &C.msg, 0)) == 1) take_other(&C.msg);
    if (r < 0) { disconnect("the link closed"); return 1; }
    int changed = 0;
    if (C.state_ms == 0 || now - C.state_ms >= SC_REFRESH_MS) { (void)refresh(); changed = 1; }
    if (C.show_pending) {
        C.show_pending = 0;
        changed = 1;
        if (settings_navigate(C.show.pane) == 0 && C.show.ssid[0] && network_pane_begin_join(C.show.ssid) != 0)
            settings_log("the Wi-Fi network is no longer listed");
        sc_bytes(C.show.ssid, "", 1);
    }
    return changed;
}

int sset_connected(void) { return C.link > 0 && C.have_state; }
const settings_state_t *sset_state(void) { return &C.st; }
int sset_last_result(void) { return C.result; }
void sset_forget_result(void) { C.result = 0; }

int32_t sset_get(settings_id_t id) {
    return (uint32_t)id < (uint32_t)SET_COUNT ? C.st.values[id] : 0;
}

/* ============ Changes ============ */

static int change(uint32_t type, const void *data, uint32_t len) {
    settings_done_t d = { 0, 0 };
    int r = request(type, data, len, &d, (uint32_t)sizeof(d));
    C.state_ms = 0;                     /* show what the desktop has now */
    return r != 0 ? r : d.result;
}

int sset_set(settings_id_t id, int32_t value, int preview) {
    settings_set_t m = { (uint32_t)id, value, preview ? SETTINGS_SET_PREVIEW : 0u, 0 };
    if (settings_check_set(&m) != 0) { C.result = -NXB_EINVAL; return C.result; }
    int r = change(SETTINGS_REQ_SET, &m, (uint32_t)sizeof(m));
    C.result = r;
    if (r >= 0) {
        C.st.values[id] = value;
        if (id == SET_APPEARANCE_MODE) nxui_set_appearance(value ? NXUI_APPEARANCE_DARK : NXUI_APPEARANCE_LIGHT);
    }
    return r;
}

int sset_action(settings_action_id_t action) {
    settings_action_t m = { (uint32_t)action, 0 };
    C.result = change(SETTINGS_REQ_ACTION, &m, (uint32_t)sizeof(m));
    return C.result;
}

int settings_open_app(const char *name) {
    if (sx_streq(name, "Task Manager")) return sset_action(SETTINGS_ACT_OPEN_TASK_MANAGER);
    if (sx_streq(name, "Font Manager")) return sset_action(SETTINGS_ACT_OPEN_FONT_MANAGER);
    settings_log2("open app: not one Settings may open: ", name ? name : "(null)");
    return -1;
}

/* ============ App permissions ============ */

int sset_apps_refresh(void) {
    static settings_apps_t page;
    static settings_refusals_t ref;
    uint32_t n = 0, total = 1;
    while (n < total && n < SC_APPS_MAX) {
        settings_page_t q = { n, 0 };
        int r = request(SETTINGS_REQ_APPS, &q, (uint32_t)sizeof(q), &page, (uint32_t)sizeof(page));
        if (r != 0) return r;
        if (page.count > SETTINGS_APPS_PAGE) return -NXB_EPROTO;
        total = page.total;
        if (page.count == 0) break;
        for (uint32_t i = 0; i < page.count && n < SC_APPS_MAX; i++) {
            settings_app_t *a = &C.apps[n++];
            *a = page.app[i];
            a->id[SETTINGS_APPID_MAX - 1] = '\0';
            a->name[SETTINGS_NAME_MAX - 1] = '\0';
        }
    }
    C.app_count = n;
    settings_page_t q = { 0, 0 };
    int r = request(SETTINGS_REQ_REFUSALS, &q, (uint32_t)sizeof(q), &ref, (uint32_t)sizeof(ref));
    if (r != 0) return r;
    if (ref.count > SETTINGS_REFUSALS_PAGE) return -NXB_EPROTO;
    for (uint32_t i = 0; i < ref.count; i++) {
        C.refusals[i] = ref.refusal[i];
        C.refusals[i].id[SETTINGS_APPID_MAX - 1] = '\0';
    }
    C.refusal_count = ref.count;
    return 0;
}

int sset_app_count(void) { return (int)C.app_count; }
const settings_app_t *sset_app_at(int i) { return i >= 0 && (uint32_t)i < C.app_count ? &C.apps[i] : 0; }
int sset_refusal_count(void) { return (int)C.refusal_count; }
const settings_refusal_t *sset_refusal_at(int i) {
    return i >= 0 && (uint32_t)i < C.refusal_count ? &C.refusals[i] : 0;
}

static int perm_change(uint32_t type, const char *app_id, uint32_t perm, uint32_t state) {
    settings_perm_t m = { { 0 }, perm, state };
    sx_strcpy(m.app_id, app_id, (int)sizeof(m.app_id));
    int r = change(type, &m, (uint32_t)sizeof(m));
    (void)sset_apps_refresh();
    return r;
}
int sset_perm_set(const char *app_id, uint32_t perm, uint32_t state) {
    return perm_change(SETTINGS_REQ_PERM_SET, app_id, perm, state);
}
int sset_perm_reset(const char *app_id) { return perm_change(SETTINGS_REQ_PERM_RESET, app_id, 0, 0); }

/* ============ Preferences, as the panes know them ============ */
/* The desktop has checked the stored values; def, min, max and the lists
 * are the panes' own and match settings_check.c. */

static int pref_id(const char *sec, const char *key) {
    int id = settings_find(sec, key);
    if (id < 0) settings_log2("no such setting: ", key ? key : "(null)");
    return id;
}

int sprefs_init(void) { return sprefs_available() ? 0 : -1; }
int sprefs_available(void) { return sset_connected() && C.st.prefs_ok; }

int sprefs_get_int(const char *sec, const char *key, int def, int min, int max) {
    int id = pref_id(sec, key);
    int v = id < 0 ? def : sset_get((settings_id_t)id);
    return v < min || v > max ? def : v;
}
int sprefs_get_bool(const char *sec, const char *key, int def) {
    return sprefs_get_int(sec, key, def ? 1 : 0, 0, 1);
}
int sprefs_get_choice(const char *sec, const char *key, const char *const *allowed, int n, int def) {
    (void)allowed;
    return sprefs_get_int(sec, key, def, 0, n - 1);
}

static int pref_set(const char *sec, const char *key, int value) {
    int id = pref_id(sec, key);
    return id >= 0 && sset_set((settings_id_t)id, value, 0) == 0 ? 0 : -1;
}
int sprefs_set_int(const char *sec, const char *key, int value, int min, int max) {
    return value < min || value > max ? -1 : pref_set(sec, key, value);
}
int sprefs_set_bool(const char *sec, const char *key, int value) { return pref_set(sec, key, value ? 1 : 0); }
int sprefs_set_choice(const char *sec, const char *key, const char *const *allowed, int n, int index) {
    return !allowed || index < 0 || index >= n ? -1 : pref_set(sec, key, index);
}
