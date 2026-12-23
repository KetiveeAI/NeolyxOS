/*
 * Host unit test for what the Store knows and does
 * (desktop/apps/Store.app/src/store_model.c). The test plays the server and
 * the desktop; the desktop's part uses its real code for the lists
 * (sdk/nxpkg/nxstore.c). Checked: the order of a check for updates, what
 * each app's button does, search and categories, every way a download or a
 * hand-over can fail and what the user is told, the watch for an install's
 * result, and that nothing is asked of the server that the user did not ask
 * for.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "store_fixture.h"
#include "store_model.h"
#include "nxbus_proto.h"

static int checks = 0, failures = 0;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { failures++; printf("[STORE] FAIL (line %d) ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* ============ Files in memory ============ */

typedef struct { char path[200]; uint8_t *data; uint32_t len; int dir; } node_t;
static node_t nodes[400];
static int node_count;

static node_t *at(const char *p) {
    for (int i = 0; i < node_count; i++) if (!strcmp(nodes[i].path, p)) return &nodes[i];
    return NULL;
}
static void add(const char *p, const void *d, uint32_t len, int dir) {
    if (node_count == 400) abort();
    node_t *n = &nodes[node_count++];
    snprintf(n->path, sizeof(n->path), "%s", p);
    n->data = malloc(len + 1u);
    if (len) memcpy(n->data, d, len);
    n->len = len;
    n->dir = dir;
}
static int f_kind(void *c, const char *p) { (void)c; node_t *n = at(p); return !n ? 0 : n->dir ? 2 : 1; }
static int f_mkdir(void *c, const char *p) { (void)c; if (at(p)) return -1; add(p, "", 0, 1); return 0; }
static int f_write(void *c, const char *p, const uint8_t *d, uint32_t n, int x) { (void)c; (void)x; if (at(p)) return -1; add(p, d, n, 0); return 0; }
static long f_read(void *c, const char *p, uint8_t *b, uint32_t cap) {
    (void)c;
    node_t *n = at(p);
    if (!n || n->dir || n->len > cap) return -1;
    memcpy(b, n->data, n->len);
    return n->len;
}
static int f_rename(void *c, const char *a, const char *b) {
    (void)c;
    node_t *n = at(a);
    if (!n || at(b)) return -1;
    snprintf(n->path, sizeof(n->path), "%s", b);
    return 0;
}
static int f_remove(void *c, const char *p) {
    (void)c;
    size_t len = strlen(p);
    for (int i = node_count - 1; i >= 0; i--) {
        if (strncmp(nodes[i].path, p, len) || (nodes[i].path[len] && nodes[i].path[len] != '/')) continue;
        free(nodes[i].data);
        nodes[i] = nodes[--node_count];
    }
    return 0;
}
static int f_flush(void *c, const char *p) { (void)c; return at(p) ? 0 : -1; }
static int f_find(void *c, const char *dir, const char *pre, uint32_t skip, char *name, uint32_t cap) {
    (void)c;
    size_t len = strlen(dir);
    for (int i = 0; i < node_count; i++) {
        const char *p = nodes[i].path;
        if (strncmp(p, dir, len) || p[len] != '/' || strchr(p + len + 1, '/')) continue;
        if (strncmp(p + len + 1, pre, strlen(pre)) || strlen(p + len + 1) >= cap) continue;
        if (skip--) continue;
        strcpy(name, p + len + 1);
        return 1;
    }
    return 0;
}
static const nxinstall_fs_t FS = { NULL, f_kind, f_mkdir, f_write, f_read, f_rename, f_remove, f_flush, f_find, NULL };
static void put(const char *p, const void *d, size_t n) { f_remove(NULL, p); add(p, d, (uint32_t)n, 0); }

static int live;
static void *t_alloc(size_t n) { live++; return malloc(n); }
static void t_free(void *p) { if (p) live--; free(p); }

/* ============ Server and desktop ============ */

static uint64_t clock_ms, clock_rtc;
static blob_t srv_keys;
static uint8_t srv_cat[65536], srv_icons[64];
static size_t srv_cat_len;
static uint32_t srv_icons_len;
static const char *fail_kind, *fail_word;       /* this download fails with this word */
static int fail_start, polls_left, stops, busy_verbs, install_reply;
static char asked[8192], invoked[8192], last_install[300];   /* everything asked of the server, of the desktop */
static nxstore_t desk;
static uint64_t last_invoke, last_keys, last_catalogue;

static uint64_t o_now(void *c) { (void)c; return clock_ms; }
static uint64_t o_rtc(void *c) { (void)c; return clock_rtc; }

static int o_start(fetch_client_t *f, const char *const *args, int count) {
    if (fail_start) { f->state = FETCH_FAILED; strcpy(f->word, "start"); return -1; }
    CHECK(!fetch_active(f), "one download at a time");
    memset(f, 0, sizeof(*f));
    for (int i = 0; i < count; i++) {
        strncat(asked, args[i], sizeof(asked) - strlen(asked) - 2);
        strcat(asked, i == count - 1 ? "\n" : " ");
    }
    f->state = FETCH_RUNNING;
    f->pid = args[0][0];
    if (args[0][0] == 'i') snprintf(f->path, sizeof(f->path), STORE_DOWNLOADS "/.store-icons-%.16s.bin", args[1]);
    else if (args[0][0] == 'p') snprintf(f->path, sizeof(f->path), STORE_DOWNLOADS "/%s", args[3]);
    else snprintf(f->path, sizeof(f->path), STORE_DOWNLOADS "/%s", args[0][0] == 'k' ? ".store-keys.nxk" : ".store-catalogue.nxc");
    polls_left = 3;
    return 0;
}
static int o_poll(fetch_client_t *f) {
    if (!f->pid) return 0;
    if (--polls_left > 0) { f->done += 100; return 1; }
    if (fail_kind && fail_kind[0] == f->pid) {
        f->state = FETCH_FAILED;
        strcpy(f->word, fail_word);
    } else {
        f->state = FETCH_DONE;
        if (f->pid == 'k') put(f->path, srv_keys.b, srv_keys.len);
        else if (f->pid == 'c') put(f->path, srv_cat, srv_cat_len);
        else if (f->pid == 'i') put(f->path, srv_icons, srv_icons_len);
        else put(f->path, "package", 7);
    }
    f->pid = 0;
    return 1;
}
static void o_stop(fetch_client_t *f) { stops++; f->pid = 0; f->state = FETCH_IDLE; }

static int o_invoke(void *c, const char *verb, const char *path) {
    static uint8_t buf[65536];
    (void)c;
    strncat(invoked, verb, sizeof(invoked) - strlen(invoked) - 2);
    strcat(invoked, "\n");
    CHECK(!last_invoke || clock_ms - last_invoke >= 500, "the bus would refuse this: %llu ms", (unsigned long long)(clock_ms - last_invoke));
    last_invoke = clock_ms;
    CHECK(at(path) != NULL, "%s: no such file", path);
    if (!strcmp(verb, "install")) {
        snprintf(last_install, sizeof(last_install), "%s", path);
        return install_reply;
    }
    uint64_t *last = !strcmp(verb, "store-keys") ? &last_keys : &last_catalogue;
    if (busy_verbs > 0 || (*last && clock_ms - *last < 10000)) { if (busy_verbs) busy_verbs--; return -NXB_EAGAIN; }
    *last = clock_ms;
    long n = f_read(NULL, path, buf, sizeof(buf));
    nxstore_result_t r = verb[6] == 'k' ? nxstore_accept_keys(&desk, buf, (size_t)n, clock_rtc, NULL)
                                        : nxstore_accept_catalogue(&desk, buf, (size_t)n, clock_rtc, NULL);
    return r == NXSTORE_OK || r == NXSTORE_SAME ? (int)NXB_INVOKED_SYSTEM : -NXB_EPERM;
}
static void o_remove(void *c, const char *p) { (void)c; f_remove(NULL, p); }

static store_ops_t OPS = { NULL, &FS, t_alloc, t_free, o_now, o_rtc, o_start, o_poll, o_stop, o_invoke, o_remove, 1u << 16 | 4 };
static store_model_t m;
static char title[STORE_TEXT_MAX], text[STORE_TEXT_MAX];

/* The apps of the server's catalogue, sorted by bundle id */
typedef struct { const char *id, *name, *version, *category, *min, *summary, *description; uint32_t flags, abi; } item_t;
static const item_t ITEMS[] = {
    { "org.test.alpha", "Alpha", "1.2.0", "Utilities", "1.1.0", "Counts things", "A long text about numbers.", 0, 1u << 16 },
    { "org.test.beta", "beta", "2.0.0", "Graphics", "0.0.0", "Draws", "", 0, 1u << 16 | 4 },
    { "org.test.gone", "Gone", "1.0.0", "Utilities", "0.0.0", "No longer offered", "", NXCAT_FLAG_WITHDRAWN, 1u << 16 },
    { "org.test.new", "Newer", "1.0.0", "Graphics", "0.0.0", "Needs more", "", 0, 1u << 16 | 5 },
    { "org.test.zeta", "Zeta", "10.0.0", "Utilities", "0.0.0", "The last", "", 0, 1u << 16 },
};

static void serve(uint64_t serial, uint64_t issued, int icons) {
    nxcat_t h;
    nxcat_app_t a[5];
    char err[NXCAT_ERROR_MAX];
    memset(&h, 0, sizeof(h));
    memset(a, 0, sizeof(a));
    h.serial = serial;
    h.issued = issued;
    h.expires = issued + 14 * DAY;
    h.keys_serial = 1;
    srv_icons_len = icons ? 40 : 0;
    for (uint32_t i = 0; i < srv_icons_len; i++) srv_icons[i] = (uint8_t)(i + serial);
    h.icons_size = srv_icons_len;
    if (icons) nxstore_hash(srv_icons, srv_icons_len, h.icons_sha256);
    for (int i = 0; i < 5; i++) {
        const item_t *it = &ITEMS[i];
        a[i].bundle_id = it->id; a[i].name = it->name; a[i].version = it->version; a[i].category = it->category;
        a[i].min_version = it->min; a[i].developer = "NeolyxOS"; a[i].summary = it->summary;
        a[i].description = it->description; a[i].description_len = (uint32_t)strlen(it->description);
        a[i].package_sha256[0] = (uint8_t)(0xa0 + i);
        memcpy(a[i].signer, key_of(PKG, "x").id, 32);
        a[i].package_size = 3000000;
        a[i].flags = it->flags;
        a[i].min_abi = it->abi;
        a[i].icon_off = icons ? (uint32_t)i * 8 : 0;
        a[i].icon_size = icons ? 8 : 0;
    }
    if (nxcat_write(&h, a, 5, CAT, srv_cat, sizeof(srv_cat), &srv_cat_len, err) != NXCAT_OK) { printf("catalogue: %s\nRESULT: FAIL\n", err); exit(1); }
}

static void install(const char *name, const char *id, const char *version) {
    char p[200], j[400];
    snprintf(p, sizeof(p), "/Applications/%s.app/manifest.npa", name);
    snprintf(j, sizeof(j), "{\"name\":\"%s\",\"version\":\"%s\",\"bundle_id\":\"%s\",\"category\":\"Utilities\",\"binary\":\"bin/app\",\"permissions\":[]}",
             name, version, id);
    put(p, j, strlen(j));
    *strrchr(p, '/') = '\0';
    if (!at(p)) add(p, "", 0, 1);
}

static void machine(int with_root) {
    nxstore_close(&desk);
    store_close(&m);
    f_remove(NULL, "/System"); f_remove(NULL, "/Library"); f_remove(NULL, "/Users"); f_remove(NULL, "/Applications");
    add("/System", "", 0, 1); add("/Library", "", 0, 1); add("/Applications", "", 0, 1); add(NXSTORE_ROOTS_DIR, "", 0, 1);
    if (with_root) put(NXSTORE_ROOTS_DIR "/test-root.pub", root_text(), strlen(root_text()));
    clock_ms = 1000; clock_rtc = T0; last_invoke = last_keys = last_catalogue = 0;
    fail_kind = NULL; fail_start = 0; busy_verbs = 0; install_reply = (int)NXB_INVOKED_SYSTEM;
    asked[0] = invoked[0] = last_install[0] = '\0';
    srv_keys = make_keys(1, T0, NXKEYS_ACTIVE, 0, NXKEYS_ACTIVE, 0);
    serve(1, T0, 1);
    nxstore_load(&desk, &FS, t_alloc, t_free, NXSTORE_ROOTS_DIR, NXSTORE_IMAGE_DIR, NXSTORE_LIBRARY_DIR, 1, clock_rtc);
    CHECK(store_init(&m, &OPS) == 0, "starts");
}

/* Time goes on until nothing runs. Returns the seconds it took */
static int settle(void) {
    uint64_t t = clock_ms;
    for (int i = 0; m.step != STORE_IDLE; i++) {
        if (i > 1000) { CHECK(0, "never ends, step %d", m.step); break; }
        CHECK(store_tick_in(&m) > 0, "it asks to be called again");
        clock_ms += store_tick_in(&m);
        store_tick(&m);
    }
    return (int)((clock_ms - t) / 1000);
}
static void refresh(void) { CHECK(store_check(&m) == 0, "check starts"); settle(); }

static const char *shown(void) {
    static char s[400];
    store_row_t r;
    s[0] = '\0';
    for (int i = 0; store_row(&m, i, &r) == 0; i++) { strcat(s, r.app.name); strcat(s, " "); }
    return s;
}
static store_action_t action(const char *id) { store_row_t r; return store_find(&m, id, &r) == 0 ? r.action : (store_action_t)-1; }

/* ============ Tests ============ */

static void test_first_check(void) {
    machine(1);
    CHECK(!asked[0] && !invoked[0], "opening the model asks nobody");
    CHECK(m.status == NXSTORE_NO_KEYS && m.shown_count == 0, "nothing to show");
    CHECK(store_check(&m) == 0 && store_checking(&m) && !store_getting(&m), "check");
    CHECK(store_check(&m) == -1 && store_get(&m, "org.test.alpha") == -1, "one thing at a time");
    CHECK(store_banner(&m, title, text) == STORE_NOTE_NONE, "no complaint while it is checking");
    settle();
    CHECK(!strncmp(asked, "keys\ncatalogue\nicons ", 21), "asked: %s", asked);
    CHECK(!strcmp(invoked, "store-keys\nstore-catalogue\n"), "handed over: %s", invoked);
    CHECK(m.status == NXSTORE_READY && store_banner(&m, title, text) == STORE_NOTE_NONE, "ready: %s", title);
    CHECK(!strcmp(shown(), "beta Newer Alpha Zeta "), "by category, then name, without the withdrawn one: %s", shown());
    store_row_t r;
    uint32_t n = 0;
    CHECK(store_find(&m, "org.test.beta", &r) == 0 && store_icon(&m, &r.app, &n) && n == 8 &&
          !memcmp(store_icon(&m, &r.app, &n), srv_icons + 8, 8), "the icon is the right piece");
    CHECK(!strcmp(store_signer(&m, &r.app), "test-pkg"), "signer: %s", store_signer(&m, &r.app));

    /* Again: the same lists, and the icons are not fetched twice */
    asked[0] = '\0';
    clock_ms += 20000;
    refresh();
    CHECK(!strcmp(asked, "keys\ncatalogue\n"), "asked: %s", asked);

    /* A new start shows the saved list at once */
    asked[0] = '\0';
    store_close(&m);
    CHECK(store_init(&m, &OPS) == 0, "again");
    CHECK(!asked[0] && m.status == NXSTORE_READY && m.shown_count == 4 && m.icons, "offline start: list and icons are here");

    /* Two checks at once: the desktop says "too soon", the Store waits */
    clock_ms += 20000;
    busy_verbs = 1;
    invoked[0] = '\0';
    CHECK(store_check(&m) == 0, "check");
    CHECK(settle() >= 10 && !m.refused && !strcmp(invoked, "store-keys\nstore-keys\nstore-catalogue\n"), "waits: %s", invoked);
    clock_ms += 20000;
    busy_verbs = 99;
    refresh();
    CHECK(m.refused && m.status == NXSTORE_READY, "gives up in the end");
}

static void test_buttons(void) {
    machine(1);
    install("Alpha", "org.test.alpha", "1.1.0");
    install("beta", "org.test.beta", "2.0.0");
    install("Zeta", "org.test.zeta", "9.0.0");
    install("Elsewhere", "org.test.file", "1.0.0");
    put("/Applications/Broken.app/manifest.npa", "{", 1);
    add("/Applications/Broken.app", "", 0, 1);
    add("/Applications/.staging-New.app", "", 0, 1);
    refresh();
    CHECK(m.installed_count == 4, "installed: %d", m.installed_count);
    CHECK(action("org.test.alpha") == STORE_ACT_UPDATE && action("org.test.beta") == STORE_ACT_INSTALLED &&
          action("org.test.zeta") == STORE_ACT_UPDATE && action("org.test.new") == STORE_ACT_NEEDS_OS, "10.0.0 is above 9.0.0");
    CHECK(m.updates == 2, "updates: %d", m.updates);
    store_set_category(&m, NULL, 1);
    CHECK(!strcmp(shown(), "Alpha Zeta "), "updates page: %s", shown());
    store_set_category(&m, "Graphics", 0);
    CHECK(!strcmp(shown(), "beta Newer "), "category: %s", shown());
    CHECK(m.category_count == 2 && !strcmp(m.categories[0], "Graphics"), "categories");
    store_set_category(&m, m.categories[1], 0);
    CHECK(!strcmp(shown(), "Alpha Zeta "), "its own pointer: %s", shown());
    store_set_category(&m, NULL, 0);
    asked[0] = '\0';
    static const char *const SEARCH[][2] = { { "ALPHA", "Alpha " }, { "numbers", "Alpha " }, { "graph", "beta Newer " },
                                             { "neolyx", "beta Newer Alpha Zeta " }, { "nothing", "" }, { "gone", "" } };
    for (int i = 0; i < 6; i++) {
        store_set_search(&m, SEARCH[i][0]);
        CHECK(!strcmp(shown(), SEARCH[i][1]), "search '%s': %s", SEARCH[i][0], shown());
    }
    store_set_search(&m, "a search text that is longer than the field can hold, by far");
    CHECK(strlen(m.search) == STORE_SEARCH_MAX, "cut");
    store_set_search(&m, NULL);
    CHECK(!asked[0], "a search stays here");

    /* Withdrawn: the version, and the whole app */
    install("Alpha", "org.test.alpha", "1.0.0");
    install("Gone", "org.test.gone", "1.0.0");
    store_rescan(&m);
    store_row_t r;
    CHECK(store_find(&m, "org.test.alpha", &r) == 0 && r.withdrawn && r.action == STORE_ACT_UPDATE, "below min_version");
    CHECK(store_find(&m, "org.test.gone", &r) == 0 && r.withdrawn && r.action == STORE_ACT_INSTALLED, "withdrawn, but it stays");
    CHECK(store_get(&m, "org.test.gone") == -1 && !asked[0], "a withdrawn app is not fetched");
    CHECK(strstr(shown(), "Gone") && m.updates == 3, "shown to those who have it: %s", shown());

    /* Out of date: what is here opens, nothing is offered */
    clock_rtc = T0 + 15 * DAY;
    CHECK(store_get(&m, "org.test.zeta") == -1 && !asked[0], "no install from an old list");
    CHECK(m.status == NXSTORE_CATALOGUE_EXPIRED && action("org.test.zeta") == STORE_ACT_INSTALLED && action("org.test.new") == STORE_ACT_NONE, "old list");
    CHECK(store_banner(&m, title, text) == STORE_NOTE_WARNING && strstr(title, "out of date"), "%s", title);
    clock_rtc = 0;
    store_rescan(&m);
    CHECK(m.status == NXSTORE_READY, "a clock without a battery is no reason to stop: the list's own date counts");
}

static void test_get(void) {
    machine(1);
    refresh();
    asked[0] = invoked[0] = '\0';
    CHECK(store_get(&m, "org.test.nobody") == -1 && store_get(&m, "org.test.new") == -1 && !asked[0], "not offered");
    CHECK(store_get(&m, "org.test.zeta") == 0 && store_getting(&m) && action("org.test.zeta") == STORE_ACT_BUSY, "fetching");
    CHECK(!strcmp(asked, "package a400000000000000000000000000000000000000000000000000000000000000 3000000 Zeta-10.0.0.nxpkg\n"), "%s", asked);
    CHECK(store_check(&m) == -1, "no check meanwhile");
    settle();
    CHECK(!strcmp(invoked, "install\n") && !strcmp(last_install, STORE_DOWNLOADS "/Zeta-10.0.0.nxpkg"), "%s", last_install);
    CHECK(m.note_kind == STORE_NOTE_INFO && strstr(m.note, "asks you before it installs Zeta"), "%s", m.note);
    CHECK(action("org.test.zeta") == STORE_ACT_INSTALL, "cancelled in the dialog? The button works again");
    for (int i = 0; i < 5; i++) { clock_ms += store_tick_in(&m); store_tick(&m); }
    CHECK(at(last_install) && m.wait_id[0], "nothing is deleted before it is installed");
    install("Zeta", "org.test.zeta", "9.9.9");
    clock_ms += 1000;
    store_tick(&m);
    CHECK(at(last_install) && m.wait_id[0], "another version is not it");
    install("Zeta", "org.test.zeta", "10.0.0");
    clock_ms += 1000;
    CHECK(store_tick(&m) == 1 && !at(last_install) && !m.wait_id[0], "installed: the download goes");
    CHECK(strstr(m.note, "Zeta is installed") && action("org.test.zeta") == STORE_ACT_INSTALLED && store_tick_in(&m) == 0, "%s", m.note);

    /* Nobody answers: it stops looking and keeps the file */
    CHECK(store_get(&m, "org.test.beta") == 0, "next");
    settle();
    for (int i = 0; i < 700 && store_tick_in(&m); i++) { clock_ms += store_tick_in(&m); store_tick(&m); }
    CHECK(store_tick_in(&m) == 0 && at(last_install), "after ten minutes");

    /* The desktop refuses */
    static const struct { int reply; const char *says; } REPLY[] = {
        { -NXB_EAGAIN, "waiting for your answer" }, { -NXB_EPERM, "did not accept beta" }, { -NXB_EPIPE, "could not be asked" }, { 1, "could not be asked" } };
    for (int i = 0; i < 4; i++) {
        install_reply = REPLY[i].reply;
        clock_ms += 1000;
        CHECK(store_get(&m, "org.test.beta") == 0, "try %d", i);
        settle();
        CHECK(m.note_kind == STORE_NOTE_WARNING && strstr(m.note, REPLY[i].says) && at(last_install) && !m.wait_id[0], "%d: %s", i, m.note);
    }

    /* The download fails */
    static const char *const FAIL[][2] = { { "offline", "What arrived of beta is kept" }, { "certificate", "date and time" }, { "server", "server has a problem" },
        { "damaged", "was deleted" }, { "full", "Free at least 13.7 MB" }, { "disk", "could not save" }, { "ended", "Try again" }, { "unknown", "Try again" } };
    invoked[0] = '\0';
    for (int i = 0; i < 8; i++) {
        fail_kind = "package";
        fail_word = FAIL[i][0];
        CHECK(store_get(&m, "org.test.beta") == 0, "start");
        settle();
        CHECK(m.note_kind == STORE_NOTE_WARNING && strstr(m.note, FAIL[i][1]) && action("org.test.beta") == STORE_ACT_INSTALL, "%s: %s", FAIL[i][0], m.note);
        CHECK(strlen(m.note) < STORE_TEXT_MAX - 1, "the sentence fits");
    }
    fail_start = 1;
    CHECK(store_get(&m, "org.test.beta") == -1 && m.step == STORE_IDLE && strstr(m.note, "could not be started"), "%s", m.note);
    fail_start = 0;
    CHECK(store_get(&m, "org.test.beta") == 0, "start");
    store_cancel(&m);
    CHECK(stops == 1 && m.step == STORE_IDLE && strstr(m.note, "goes on from there"), "%s", m.note);
    store_cancel(&m);
    CHECK(stops == 1 && !invoked[0], "nothing to cancel, nothing handed over");
}

static void test_trouble(void) {
    machine(0);
    CHECK(store_check(&m) == -1 && !asked[0], "without a root key nobody is asked");
    CHECK(store_banner(&m, title, text) == STORE_NOTE_INFO && strstr(title, "not open yet"), "%s", title);

    static const struct { const char *kind, *word, *fresh, *with_list; } W[] = {
        { "keys", "offline", "cannot be reached", "Showing the list from 15 January 2027" },
        { "catalogue", "offline", "cannot be reached", "Check your internet" },
        { "keys", "certificate", "date and time", "clock" },
        { "catalogue", "server", "has a problem", "Try again later" },
        { "keys", "full", "disk is full", "Free some space" },
        { "keys", "ended", "has a problem", "Showing the list" },
    };
    for (int i = 0; i < 6; i++) {
        machine(1);
        fail_kind = W[i].kind;
        fail_word = W[i].word;
        refresh();
        CHECK(store_banner(&m, title, text) == STORE_NOTE_WARNING && strstr(title, W[i].fresh) && text[0], "%s: %s / %s", W[i].word, title, text);
        fail_kind = NULL;
        clock_ms += 20000;
        refresh();
        CHECK(store_banner(&m, title, text) == STORE_NOTE_NONE && m.status == NXSTORE_READY, "%s: over", title);
        fail_kind = W[i].kind;
        clock_ms += 20000;
        refresh();
        CHECK(store_banner(&m, title, text) == STORE_NOTE_WARNING && strstr(text, W[i].with_list) && m.shown_count == 4, "%s: %s / %s", W[i].word, title, text);
        CHECK(action("org.test.alpha") == STORE_ACT_INSTALL, "a list that is still good is still good");
    }

    /* No icons: everything else works */
    machine(1);
    fail_kind = "icons";
    fail_word = "damaged";
    refresh();
    CHECK(!m.icons && m.shown_count == 4 && store_banner(&m, title, text) == STORE_NOTE_NONE, "no icons");
    store_row_t r;
    uint32_t n;
    CHECK(store_find(&m, "org.test.beta", &r) == 0 && !store_icon(&m, &r.app, &n), "none");
    fail_kind = NULL;
    clock_ms += 20000;
    srv_icons[3] ^= 1;
    refresh();
    CHECK(!m.icons, "wrong icons are not shown");

    /* Lists the desktop does not take */
    clock_ms += 20000;
    srv_cat[100] ^= 1;
    refresh();
    CHECK(m.refused && m.shown_count == 4 && store_banner(&m, title, text) == STORE_NOTE_WARNING && strstr(title, "not accepted"), "%s", title);
    machine(1);
    srv_keys.b[50] ^= 1;
    refresh();
    CHECK(m.refused && m.shown_count == 0 && store_banner(&m, title, text) == STORE_NOTE_WARNING && strstr(title, "not accepted"), "%s", title);
    machine(1);
    serve(1, T0 - 20 * DAY, 0);
    refresh();
    CHECK(m.status == NXSTORE_CATALOGUE_EXPIRED && store_banner(&m, title, text) == STORE_NOTE_WARNING && strstr(title, "out of date"), "a server nobody signs for: %s", title);

    /* A saved file somebody changed is not shown */
    machine(1);
    refresh();
    at("/Library/Store/catalogue.nxc")->data[200] ^= 1;
    store_close(&m);
    store_init(&m, &OPS);
    CHECK(m.shown_count == 0 && m.status == NXSTORE_NO_CATALOGUE, "checked again here");
    fail_start = 1;
    CHECK(store_check(&m) == -1 && m.step == STORE_IDLE && store_banner(&m, title, text) == STORE_NOTE_WARNING, "helper missing: %s", title);
}

static void test_text(void) {
    static const struct { uint64_t t; const char *s; } D[] = { { 0, "1 January 1970" }, { 951782400, "29 February 2000" }, { 1798675200, "31 December 2026" },
        { 1798761600, "1 January 2027" }, { 4107542400ull, "1 March 2100" }, { ~0ull, "31 December 9999" } };
    static const struct { uint64_t n; const char *s; } S[] = { { 0, "0 KB" }, { 1, "1 KB" }, { 1025, "2 KB" }, { 1048576, "1.0 MB" }, { 33554432, "32.0 MB" } };
    char b[32], tiny[6];
    for (size_t i = 0; i < sizeof(D) / sizeof(D[0]); i++) { store_date(D[i].t, b, sizeof(b)); CHECK(!strcmp(b, D[i].s), "%s, not %s", b, D[i].s); }
    for (size_t i = 0; i < sizeof(S) / sizeof(S[0]); i++) { store_size(S[i].n, b, sizeof(b)); CHECK(!strcmp(b, S[i].s), "%s, not %s", b, S[i].s); }
    store_date(951782400, tiny, sizeof(tiny));
    CHECK(!strcmp(tiny, "29 Fe"), "cut: %s", tiny);

    static uint8_t icon[10 + 128 * 128 * 4] = { 'N', 'X', 'I', 'B', 1, 128, 0, 128, 0, 0, 255, 128, 0, 128 };
    static uint32_t px[128 * 128];
    CHECK(store_icon_pixels(icon, sizeof(icon), px) == 0 && px[0] == 0x80804000u, "premultiplied: %08x", px[0]);
    CHECK(store_icon_pixels(icon, sizeof(icon) - 1, px) == -1 && store_icon_pixels(NULL, sizeof(icon), px) == -1, "size");
    for (int i = 0; i < 10; i++) { icon[i] ^= 1; CHECK(store_icon_pixels(icon, sizeof(icon), px) == -1, "header byte %d", i); icon[i] ^= 1; }
}

int main(void) {
    test_text();
    test_first_check();
    test_buttons();
    test_get();
    test_trouble();
    store_close(&m);
    nxstore_close(&desk);
    CHECK(live == 0, "memory: %d", live);
    printf("[STORE] %d checks, %d failures\nRESULT: %s\n", checks, failures, failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
