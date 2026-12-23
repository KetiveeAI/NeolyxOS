/*
 * NeolyxOS Store - what it knows and does, without a window (store_model.h)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "store_model.h"
#include "nxbus_proto.h"
#include <nxcrypto/sha2.h>

/* ============ Text ============ */

static int len_of(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int same(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

static void cat(char *dst, int cap, const char *src) {
    int n = len_of(dst);
    while (*src && n < cap - 1) dst[n++] = *src++;
    dst[n] = '\0';
}

static void copy(char *dst, int cap, const char *src) { dst[0] = '\0'; cat(dst, cap, src); }

static void cat_num(char *dst, int cap, uint64_t v) {
    char t[21];
    int n = 20;
    t[n] = '\0';
    do { t[--n] = (char)('0' + v % 10); v /= 10; } while (v);
    cat(dst, cap, t + n);
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

static int order_ci(const char *a, const char *b) {
    while (*a && lower(*a) == lower(*b)) { a++; b++; }
    return (int)(uint8_t)lower(*a) - (int)(uint8_t)lower(*b);
}

/* @len bytes of @hay contain @needle, ASCII case ignored */
static int contains(const char *hay, uint32_t len, const char *needle) {
    uint32_t n = (uint32_t)len_of(needle);
    for (uint32_t i = 0; i + n <= len; i++) {
        uint32_t k = 0;
        while (k < n && lower(hay[i + k]) == lower(needle[k])) k++;
        if (k == n) return 1;
    }
    return 0;
}

static void hex(const uint8_t *b, int n, char *out) {
    static const char d[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) { out[2 * i] = d[b[i] >> 4]; out[2 * i + 1] = d[b[i] & 15]; }
    out[2 * n] = '\0';
}

void store_date(uint64_t t, char *out, int cap) {
    static const char *const months[12] = { "January", "February", "March", "April", "May", "June", "July",
                                            "August", "September", "October", "November", "December" };
    uint64_t days = t / 86400;
    if (days > 2932896) days = 2932896;              /* end of the year 9999 */
    /* Civil date from days since 1970-03-01-based eras */
    uint64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    uint64_t month = mp < 10 ? mp + 3 : mp - 9, year = yoe + era * 400 + (month <= 2);
    out[0] = '\0';
    cat_num(out, cap, doy - (153 * mp + 2) / 5 + 1);
    cat(out, cap, " ");
    cat(out, cap, months[month - 1]);
    cat(out, cap, " ");
    cat_num(out, cap, year);
}

void store_size(uint64_t b, char *out, int cap) {
    out[0] = '\0';
    if (b >= 1048576) {
        uint64_t x10 = (b * 10 + 524288) / 1048576;
        cat_num(out, cap, x10 / 10);
        cat(out, cap, ".");
        cat_num(out, cap, x10 % 10);
        cat(out, cap, " MB");
    } else {
        cat_num(out, cap, (b + 1023) / 1024);
        cat(out, cap, " KB");
    }
}

static void note(store_model_t *m, store_note_t kind, const char *a, const char *b, const char *c) {
    m->note_kind = kind;
    copy(m->note, STORE_TEXT_MAX, a);
    cat(m->note, STORE_TEXT_MAX, b);
    cat(m->note, STORE_TEXT_MAX, c);
}

/* ============ Lists and installed apps ============ */

static const store_installed_t *find_installed(const store_model_t *m, const char *id) {
    for (int i = 0; i < m->installed_count; i++)
        if (same(m->installed[i].bundle_id, id)) return &m->installed[i];
    return 0;
}

/* 1 when version @a is above @b */
static int above(const char *a, const char *b) {
    int order = 0;
    return nxmanifest_version_compare(a, b, &order) == 0 && order > 0;
}

static void judge(const store_model_t *m, store_row_t *r) {
    const nxcat_app_t *a = &r->app;
    int gone = (a->flags & NXCAT_FLAG_WITHDRAWN) != 0, ready = m->status == NXSTORE_READY;
    r->installed = find_installed(m, a->bundle_id);
    r->withdrawn = r->installed && nxstore_withdrawn(&m->lists, a->bundle_id, r->installed->version);
    int newer = !r->installed || above(a->version, r->installed->version);
    if (store_getting(m) && same(m->get_id, a->bundle_id)) r->action = STORE_ACT_BUSY;
    else if (r->installed && (!newer || gone || !ready)) r->action = STORE_ACT_INSTALLED;
    else if (gone || !ready) r->action = STORE_ACT_NONE;
    else if (a->min_abi > m->ops->abi) r->action = STORE_ACT_NEEDS_OS;
    else r->action = r->installed ? STORE_ACT_UPDATE : STORE_ACT_INSTALL;
}

static int record(const store_model_t *m, uint32_t i, store_row_t *out) {
    if (!m->lists.catalogue_file || nxcat_app(&m->lists.catalogue, i, &out->app) != 0) return -1;
    judge(m, out);
    return 0;
}

static int before(const store_model_t *m, uint16_t a, uint16_t b) {
    nxcat_app_t x, y;
    if (nxcat_app(&m->lists.catalogue, a, &x) != 0 || nxcat_app(&m->lists.catalogue, b, &y) != 0) return 0;
    int c = order_ci(x.category, y.category);
    if (!c) c = order_ci(x.name, y.name);
    return c < 0 || (c == 0 && a < b);
}

static void sift(store_model_t *m, int root, int n) {
    for (;;) {
        int big = root, l = 2 * root + 1;
        for (int k = l; k < l + 2 && k < n; k++) if (before(m, m->shown[big], m->shown[k])) big = k;
        if (big == root) return;
        uint16_t t = m->shown[root];
        m->shown[root] = m->shown[big];
        m->shown[big] = t;
        root = big;
    }
}

/* Work out what is shown, after a change of lists, apps or search */
static void arrange(store_model_t *m) {
    m->shown_count = m->updates = m->category_count = 0;
    m->status = nxstore_status(&m->lists, m->ops->rtc(m->ops->ctx));
    uint32_t count = m->lists.catalogue_file ? m->lists.catalogue.count : 0;
    for (uint32_t i = 0; i < count && i < NXCAT_MAX_APPS; i++) {
        store_row_t r;
        if (record(m, i, &r) != 0) continue;
        int update = r.withdrawn || (r.installed && (r.action == STORE_ACT_UPDATE || r.action == STORE_ACT_BUSY));
        if (update) m->updates++;
        /* A withdrawn app is only shown to those who have it */
        if ((r.app.flags & NXCAT_FLAG_WITHDRAWN) && !r.installed) continue;
        int k = 0;
        while (k < m->category_count && !same(m->categories[k], r.app.category)) k++;
        if (k == m->category_count && k < STORE_CATEGORIES_MAX) m->categories[m->category_count++] = r.app.category;
        if (m->updates_only ? !update : (m->category[0] && !same(m->category, r.app.category))) continue;
        if (m->search[0] && !contains(r.app.name, (uint32_t)len_of(r.app.name), m->search) &&
            !contains(r.app.developer, (uint32_t)len_of(r.app.developer), m->search) &&
            !contains(r.app.summary, (uint32_t)len_of(r.app.summary), m->search) &&
            !contains(r.app.category, (uint32_t)len_of(r.app.category), m->search) &&
            !contains(r.app.description, r.app.description_len, m->search)) continue;
        m->shown[m->shown_count++] = (uint16_t)i;
    }
    for (int i = m->shown_count / 2 - 1; i >= 0; i--) sift(m, i, m->shown_count);
    for (int n = m->shown_count - 1; n > 0; n--) {
        uint16_t t = m->shown[0];
        m->shown[0] = m->shown[n];
        m->shown[n] = t;
        sift(m, 0, n);
    }
    for (int i = 1; i < m->category_count; i++)
        for (int k = i; k > 0 && order_ci(m->categories[k - 1], m->categories[k]) > 0; k--) {
            const char *t = m->categories[k];
            m->categories[k] = m->categories[k - 1];
            m->categories[k - 1] = t;
        }
}

static int scan(store_model_t *m) {
    const nxinstall_fs_t *fs = m->ops->fs;
    uint8_t *buf = m->ops->alloc(NXINSTALL_MANIFEST_READ_MAX);
    if (!buf) return -1;
    m->installed_count = 0;
    for (uint32_t skip = 0; m->installed_count < STORE_INSTALLED_MAX; skip++) {
        char name[NXINSTALL_NAME_MAX + 5], path[NXINSTALL_PATH_MAX];
        if (fs->find(fs->ctx, STORE_APPS_DIR, "", skip, name, sizeof(name)) != 1) break;
        int n = len_of(name);
        if (name[0] == '.' || n < 5 || !same(name + n - 4, ".app")) continue;
        copy(path, sizeof(path), STORE_APPS_DIR "/");
        cat(path, sizeof(path), name);
        cat(path, sizeof(path), "/manifest.npa");
        long got = fs->read_file(fs->ctx, path, buf, NXINSTALL_MANIFEST_READ_MAX);
        nxmanifest_t mf;
        if (got <= 0 || nxmanifest_parse((const char *)buf, (size_t)got, &mf, 0) != NXMANIFEST_OK) continue;
        name[n - 4] = '\0';
        if (!same(name, mf.name)) continue;           /* the installer never makes such a folder */
        store_installed_t *a = &m->installed[m->installed_count++];
        copy(a->bundle_id, sizeof(a->bundle_id), mf.bundle_id);
        copy(a->name, sizeof(a->name), mf.name);
        copy(a->version, sizeof(a->version), mf.version);
    }
    m->ops->release(buf);
    return 0;
}

static void icons_path(const nxcat_t *c, char *out, int cap) {
    char h[17];
    hex(c->icons_sha256, 8, h);
    copy(out, cap, STORE_DOWNLOADS "/.store-icons-");
    cat(out, cap, h);
    cat(out, cap, ".bin");
}

/* The icon file of this catalogue, if it is on the disk and right. 0 or -1 */
static int load_icons(store_model_t *m) {
    const nxcat_t *c = &m->lists.catalogue;
    char path[FETCH_PATH_MAX];
    uint8_t h[NXCAT_HASH_LEN];
    if (m->icons) m->ops->release(m->icons);
    m->icons = 0;
    m->icons_len = 0;
    m->icons_version++;
    if (!m->lists.catalogue_file || !c->icons_size) return 0;
    if (c->icons_size > NXCAT_ICONS_MAX) return -1;
    icons_path(c, path, sizeof(path));
    if (m->ops->fs->kind(m->ops->fs->ctx, path) != NXINSTALL_KIND_FILE) return -1;
    uint8_t *buf = m->ops->alloc(c->icons_size);
    if (!buf) return -1;
    if (m->ops->fs->read_file(m->ops->fs->ctx, path, buf, c->icons_size) != (long)c->icons_size ||
        nxstore_hash(buf, c->icons_size, h) != 0) goto bad;
    for (int i = 0; i < NXCAT_HASH_LEN; i++) if (h[i] != c->icons_sha256[i]) goto bad;
    m->icons = buf;
    m->icons_len = c->icons_size;
    return 0;
bad:
    m->ops->release(buf);
    return -1;
}

static void load_lists(store_model_t *m) {
    const store_ops_t *o = m->ops;
    if (m->lists_open) nxstore_close(&m->lists);
    m->shown_count = m->category_count = 0;           /* they point into the old catalogue */
    m->lists_open = nxstore_load(&m->lists, o->fs, o->alloc, o->release, NXSTORE_ROOTS_DIR, NXSTORE_IMAGE_DIR,
                                 NXSTORE_LIBRARY_DIR, 0, o->rtc(o->ctx)) == 0;
}

int store_init(store_model_t *m, const store_ops_t *ops) {
    if (!m || !ops || !ops->fs || !ops->fs->read_file || !ops->fs->find || !ops->fs->kind || !ops->alloc ||
        !ops->release || !ops->now_ms || !ops->rtc || !ops->fetch_start || !ops->fetch_poll || !ops->fetch_stop ||
        !ops->invoke || !ops->remove_file) return -1;
    for (size_t i = 0; i < sizeof(*m); i++) ((volatile uint8_t *)m)[i] = 0;
    m->ops = ops;
    load_lists(m);
    (void)load_icons(m);
    (void)scan(m);
    arrange(m);
    return m->lists_open ? 0 : -1;
}

void store_close(store_model_t *m) {
    if (!m || !m->ops) return;
    if (fetch_active(&m->fetch)) m->ops->fetch_stop(&m->fetch);
    if (m->icons) m->ops->release(m->icons);
    m->icons = 0;
    if (m->lists_open) nxstore_close(&m->lists);
    m->lists_open = 0;
    m->step = STORE_IDLE;
}

void store_rescan(store_model_t *m) {
    (void)scan(m);
    arrange(m);
}

void store_set_search(store_model_t *m, const char *text) {
    copy(m->search, sizeof(m->search), text ? text : "");
    arrange(m);
}

void store_set_category(store_model_t *m, const char *category, int updates_only) {
    char keep[NXMANIFEST_CATEGORY_MAX];
    copy(keep, sizeof(keep), category ? category : "");   /* it may point into m */
    copy(m->category, sizeof(m->category), keep);
    m->updates_only = updates_only;
    arrange(m);
}

int store_row(const store_model_t *m, int i, store_row_t *out) {
    return i >= 0 && i < m->shown_count ? record(m, m->shown[i], out) : -1;
}

int store_find(const store_model_t *m, const char *id, store_row_t *out) {
    if (!id || !m->lists.catalogue_file || nxcat_find(&m->lists.catalogue, id, &out->app) != 0) return -1;
    judge(m, out);
    return 0;
}

const uint8_t *store_icon(const store_model_t *m, const nxcat_app_t *a, uint32_t *size) {
    if (!m->icons || !a->icon_size || a->icon_off > m->icons_len || a->icon_size > m->icons_len - a->icon_off) return 0;
    *size = a->icon_size;
    return m->icons + a->icon_off;
}

int store_icon_pixels(const uint8_t *f, uint32_t size, uint32_t *out) {
    const uint32_t count = STORE_ICON_DIM * STORE_ICON_DIM;
    if (!f || size != 10 + count * 4 || f[0] != 'N' || f[1] != 'X' || f[2] != 'I' || f[3] != 'B' || f[4] != 1 ||
        (f[5] | f[6] << 8) != STORE_ICON_DIM || (f[7] | f[8] << 8) != STORE_ICON_DIM || f[9] != 0) return -1;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *s = f + 10 + i * 4;
        uint32_t a = s[3], r = (s[0] * a + 127) / 255, g = (s[1] * a + 127) / 255, b = (s[2] * a + 127) / 255;
        out[i] = a << 24 | r << 16 | g << 8 | b;
    }
    return 0;
}

const char *store_signer(const store_model_t *m, const nxcat_app_t *a) {
    const nxkeys_entry_t *k = m->lists.keys_len ? nxkeys_find(&m->lists.keys, a->signer) : 0;
    return k && k->role == NXKEYS_ROLE_PACKAGE ? k->key.name : "";
}

/* ============ Downloads ============ */

int store_getting(const store_model_t *m) { return m->step == STORE_GET_PACKAGE || m->step == STORE_GIVE_PACKAGE; }
int store_checking(const store_model_t *m) { return m->step != STORE_IDLE && !store_getting(m); }

static int fetch(store_model_t *m, store_step_t step, const char *const *args, int count) {
    m->step = step;
    m->next_ms = 0;
    m->tries = 0;
    return m->ops->fetch_start(&m->fetch, args, count);
}

/* The check is over; @word: why it failed, or "" */
static void check_ends(store_model_t *m, const char *word) {
    m->step = STORE_IDLE;
    copy(m->refresh_word, sizeof(m->refresh_word), word);
    arrange(m);
}

int store_check(store_model_t *m) {
    static const char *const args[] = { "keys" };
    if (m->step != STORE_IDLE || !m->lists_open || m->status == NXSTORE_NOT_SET_UP) return -1;
    store_rescan(m);
    m->refused = 0;
    m->refresh_word[0] = '\0';
    if (fetch(m, STORE_GET_KEYS, args, 1) != 0) { check_ends(m, "start"); return -1; }
    return 0;
}

int store_get(store_model_t *m, const char *id) {
    store_row_t r;
    char h[2 * NXCAT_HASH_LEN + 1], size[21] = "", name[NXMANIFEST_NAME_MAX + NXMANIFEST_VERSION_MAX + 8];
    if (m->step != STORE_IDLE) return -1;
    arrange(m);                                       /* the lists may have run out since */
    if (store_find(m, id, &r) != 0 || (r.action != STORE_ACT_INSTALL && r.action != STORE_ACT_UPDATE)) return -1;
    m->note_kind = STORE_NOTE_NONE;
    copy(m->get_id, sizeof(m->get_id), r.app.bundle_id);
    copy(m->get_name, sizeof(m->get_name), r.app.name);
    copy(m->get_version, sizeof(m->get_version), r.app.version);
    m->get_size = r.app.package_size;
    hex(r.app.package_sha256, NXCAT_HASH_LEN, h);
    cat_num(size, sizeof(size), r.app.package_size);
    copy(name, sizeof(name), r.app.name);
    cat(name, sizeof(name), "-");
    cat(name, sizeof(name), r.app.version);
    cat(name, sizeof(name), ".nxpkg");
    const char *const args[] = { "package", h, size, name };
    if (fetch(m, STORE_GET_PACKAGE, args, 4) != 0) {
        m->step = STORE_IDLE;
        note(m, STORE_NOTE_WARNING, "The download could not be started. Restart the computer and try again.", "", "");
        return -1;
    }
    return 0;
}

void store_cancel(store_model_t *m) {
    if (m->step != STORE_GET_PACKAGE) return;
    m->ops->fetch_stop(&m->fetch);
    m->step = STORE_IDLE;
    note(m, STORE_NOTE_INFO, "Download stopped. It goes on from there when you try again within 7 days.", "", "");
    arrange(m);
}

static void package_failed(store_model_t *m) {
    const char *w = m->fetch.word;
    m->step = STORE_IDLE;
    if (same(w, "offline"))
        note(m, STORE_NOTE_WARNING, "The connection was lost. What arrived of ", m->get_name, " is kept. Try again when you are online.");
    else if (same(w, "certificate"))
        note(m, STORE_NOTE_WARNING, "The server could not prove that it is the store. Check the date and time in Settings, then try again.", "", "");
    else if (same(w, "server"))
        note(m, STORE_NOTE_WARNING, "The store's server has a problem. Try again later.", "", "");
    else if (same(w, "damaged"))
        note(m, STORE_NOTE_WARNING, "The download of ", m->get_name, " was damaged and was deleted. Try again later.");
    else if (same(w, "full")) {
        char need[24];
        store_size(2ull * m->get_size + 8u * 1048576u, need, sizeof(need));
        note(m, STORE_NOTE_WARNING, "The disk is full. Free at least ", need, ", then try again.");
    } else if (same(w, "disk"))
        note(m, STORE_NOTE_WARNING, "The disk could not save the download.", "", "");
    else
        note(m, STORE_NOTE_WARNING, "The download stopped because of a problem. Try again.", "", "");
}

static int invoke(store_model_t *m, const char *verb, const char *path) {
    int r = m->ops->invoke(m->ops->ctx, verb, path);
    m->last_invoke_ms = m->ops->now_ms(m->ops->ctx);
    return r;
}

/* A package is here: ask the desktop to install it */
static void give_package(store_model_t *m) {
    int r = invoke(m, NXB_VERB_INSTALL, m->fetch.path);
    m->step = STORE_IDLE;
    if (r == (int)NXB_INVOKED_SYSTEM) {
        copy(m->wait_id, sizeof(m->wait_id), m->get_id);
        copy(m->wait_name, sizeof(m->wait_name), m->get_name);
        copy(m->wait_version, sizeof(m->wait_version), m->get_version);
        copy(m->wait_path, sizeof(m->wait_path), m->fetch.path);
        m->wait_until = m->last_invoke_ms + STORE_CONFIRM_MS;
        m->wait_next = m->last_invoke_ms + 1000;
        note(m, STORE_NOTE_INFO, "NeolyxOS asks you before it installs ", m->get_name, ".");
    } else if (r == -NXB_EAGAIN) {
        note(m, STORE_NOTE_WARNING, "Another install is waiting for your answer. Answer it, then try again.", "", "");
    } else if (r == -NXB_EPERM) {
        note(m, STORE_NOTE_WARNING, "NeolyxOS did not accept ", m->get_name, ". Check in Settings that the Store may talk to other apps.");
    } else {
        note(m, STORE_NOTE_WARNING, "NeolyxOS could not be asked to install ", m->get_name, ". Try again.");
    }
}

/* Hand a list over. 1 = the step is done, 0 = again later */
static int give_list(store_model_t *m, const char *verb, uint64_t now) {
    int r = invoke(m, verb, m->fetch.path);
    if (r == -NXB_EAGAIN && ++m->tries <= 2) {
        m->next_ms = now + STORE_VERB_GAP_MS;
        return 0;
    }
    if (r != (int)NXB_INVOKED_SYSTEM) m->refused = 1;
    return 1;
}

static void get_catalogue(store_model_t *m) {
    static const char *const args[] = { "catalogue" };
    if (fetch(m, STORE_GET_CATALOGUE, args, 1) != 0) check_ends(m, "start");
}

static void get_icons(store_model_t *m) {
    char h[2 * NXCAT_HASH_LEN + 1], size[21] = "";
    if (load_icons(m) == 0) { check_ends(m, ""); return; }
    hex(m->lists.catalogue.icons_sha256, NXCAT_HASH_LEN, h);
    cat_num(size, sizeof(size), m->lists.catalogue.icons_size);
    const char *const args[] = { "icons", h, size };
    arrange(m);
    if (fetch(m, STORE_GET_ICONS, args, 3) != 0) check_ends(m, "");
}

/* A download has ended, well or not */
static void fetched(store_model_t *m) {
    int ok = m->fetch.state == FETCH_DONE;
    switch (m->step) {
    case STORE_GET_KEYS:
        if (ok) m->step = STORE_GIVE_KEYS;
        else check_ends(m, m->fetch.word);
        break;
    case STORE_GET_CATALOGUE:
        if (ok) m->step = STORE_GIVE_CATALOGUE;
        else check_ends(m, m->fetch.word);
        break;
    case STORE_GET_ICONS:                 /* without icons everything still works */
        (void)load_icons(m);
        check_ends(m, "");
        break;
    case STORE_GET_PACKAGE:
        if (ok) m->step = STORE_GIVE_PACKAGE;
        else package_failed(m);
        arrange(m);
        break;
    default:
        break;
    }
}

/* Has the desktop installed what we handed over? */
static int watch(store_model_t *m, uint64_t now) {
    if (!m->wait_id[0] || now < m->wait_next) return 0;
    m->wait_next = now + 1000;
    if (scan(m) != 0) return 0;
    const store_installed_t *a = find_installed(m, m->wait_id);
    if (a && same(a->version, m->wait_version)) {
        m->ops->remove_file(m->ops->ctx, m->wait_path);
        m->wait_id[0] = '\0';
        note(m, STORE_NOTE_INFO, m->wait_name, " is installed.", "");
        arrange(m);
        return 1;
    }
    if (now >= m->wait_until) m->wait_id[0] = '\0';
    return 0;
}

int store_tick(store_model_t *m) {
    if (!m || !m->ops) return 0;
    uint64_t now = m->ops->now_ms(m->ops->ctx);
    int changed = 0;
    if (m->step == STORE_GET_KEYS || m->step == STORE_GET_CATALOGUE || m->step == STORE_GET_ICONS ||
        m->step == STORE_GET_PACKAGE) {
        changed = m->ops->fetch_poll(&m->fetch);
        if (!fetch_active(&m->fetch)) { fetched(m); changed = 1; }
    } else if (m->step != STORE_IDLE && now >= m->next_ms &&
               (!m->last_invoke_ms || now - m->last_invoke_ms >= STORE_INVOKE_GAP_MS)) {
        changed = 1;
        if (m->step == STORE_GIVE_PACKAGE) {
            give_package(m);
            arrange(m);
        } else if (m->step == STORE_GIVE_KEYS) {
            if (give_list(m, NXB_VERB_STORE_KEYS, now)) { load_lists(m); arrange(m); get_catalogue(m); }
        } else if (give_list(m, NXB_VERB_STORE_CATALOGUE, now)) {
            load_lists(m);
            get_icons(m);
        }
    }
    return watch(m, now) || changed;
}

uint32_t store_tick_in(const store_model_t *m) {
    if (m->step != STORE_IDLE) return 100;
    return m->wait_id[0] ? 1000 : 0;
}

/* ============ What to say ============ */

store_note_t store_banner(const store_model_t *m, char *title, char *text) {
    const char *w = m->refresh_word;
    int busy = store_checking(m), have = m->lists.catalogue_file != 0, trouble = w[0] && !busy;
    title[0] = text[0] = '\0';
    if (m->status == NXSTORE_NOT_SET_UP) {
        copy(title, STORE_TEXT_MAX, "The store is not open yet");
        copy(text, STORE_TEXT_MAX, "This NeolyxOS has no key to check the store with. Apps from files still install.");
        return STORE_NOTE_INFO;
    }
    if (m->status != NXSTORE_READY && busy) return STORE_NOTE_NONE;
    if (trouble && same(w, "certificate")) {
        copy(title, STORE_TEXT_MAX, "Check the date and time");
        copy(text, STORE_TEXT_MAX, "The server could not prove that it is the store. A wrong clock can cause this; see Settings.");
        return STORE_NOTE_WARNING;
    }
    if (trouble && same(w, "full")) {
        copy(title, STORE_TEXT_MAX, "The disk is full");
        copy(text, STORE_TEXT_MAX, "Free some space, then check again.");
        return STORE_NOTE_WARNING;
    }
    if (m->refused && !busy && !trouble && m->status != NXSTORE_READY) {
        copy(title, STORE_TEXT_MAX, "The store's list was not accepted");
        copy(text, STORE_TEXT_MAX, "It is not signed as it must be, or it is older than the one here. Try again later.");
        return STORE_NOTE_WARNING;
    }
    if (have && m->status != NXSTORE_READY) {
        copy(title, STORE_TEXT_MAX, "This list is out of date");
        copy(text, STORE_TEXT_MAX, trouble ? "Nothing can be installed from it. Go online and check again. If that does not help, check the date in Settings."
                                           : "Nothing can be installed from it. Check the date in Settings, or try again later.");
        return STORE_NOTE_WARNING;
    }
    if (trouble) {
        int offline = same(w, "offline");
        copy(title, STORE_TEXT_MAX, offline ? "The store cannot be reached" : "The store has a problem");
        if (have) {
            char d[32];
            store_date(m->lists.catalogue.issued, d, sizeof(d));
            copy(text, STORE_TEXT_MAX, "Showing the list from ");
            cat(text, STORE_TEXT_MAX, d);
            cat(text, STORE_TEXT_MAX, offline ? ". Check your internet connection." : ". Try again later.");
        } else {
            copy(text, STORE_TEXT_MAX, offline ? "Check your internet connection, then check again." : "Try again later.");
        }
        return STORE_NOTE_WARNING;
    }
    if (m->refused && !busy) {
        copy(title, STORE_TEXT_MAX, "The store's new list was not accepted");
        copy(text, STORE_TEXT_MAX, "It is not signed as it must be, or it is older than the one here. The last good list is shown.");
        return STORE_NOTE_WARNING;
    }
    return STORE_NOTE_NONE;
}
