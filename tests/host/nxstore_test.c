/*
 * Host unit test for what a machine knows about the store
 * (sdk/nxpkg/nxstore.c):
 *   - rollback: a lower serial, another file with the same serial and
 *     anything below the image's minimums are refused, also after a restart;
 *   - expiry and a clock that is wrong in either direction;
 *   - key states: active, retired, past not_after, revoked; a revoked key
 *     stays revoked when a later list omits or re-lists it, and overrides
 *     the image's keys;
 *   - a stolen catalogue key: whatever it signed, a new key list that revokes
 *     it restores the store; without one it works at most until the key list
 *     expires;
 *   - the catalogue of a replaced key still refuses withdrawn versions;
 *   - damaged saved files are dropped, a disk that fails is reported;
 *   - the rules reach the install engine (nxinstall_package_with).
 * Power cuts: store_powercut_test.c.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include "store_fixture.h"

static int checks = 0, failures = 0;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { failures++; printf("[NXSTORE] FAIL (line %d) ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* ============ Files in memory ============ */

typedef struct { char path[128]; uint8_t *data; uint32_t len; int dir; } node_t;
static node_t nodes[64];
static int node_count, writes, fail_at;     /* the fail_at-th change fails, and all after it */
static char last_log[NXINSTALL_LOG_MAX], all_log[16384];

static node_t *at(const char *p) {
    for (int i = 0; i < node_count; i++) if (!strcmp(nodes[i].path, p)) return &nodes[i];
    return NULL;
}
static int change(void) { writes++; return fail_at && writes >= fail_at; }
static int f_kind(void *c, const char *p) { (void)c; node_t *n = at(p); return !n ? 0 : n->dir ? 2 : 1; }
static node_t *add(const char *p, const void *d, uint32_t len, int dir) {
    if (node_count == 64) abort();
    node_t *n = &nodes[node_count++];
    snprintf(n->path, sizeof(n->path), "%s", p);
    n->data = malloc(len + 1u);
    if (len) memcpy(n->data, d, len);
    n->len = len;
    n->dir = dir;
    return n;
}
static int f_mkdir(void *c, const char *p) { (void)c; if (change() || at(p)) return -1; add(p, "", 0, 1); return 0; }
static int f_write(void *c, const char *p, const uint8_t *d, uint32_t n, int x) {
    (void)c; (void)x;
    if (change() || at(p)) return -1;
    add(p, d, n, 0);
    return 0;
}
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
    if (change() || !n || at(b)) return -1;
    snprintf(n->path, sizeof(n->path), "%s", b);
    return 0;
}
static int f_remove(void *c, const char *p) {
    (void)c;
    size_t len = strlen(p);
    if (!at(p)) return 0;
    if (change()) return -1;
    for (int i = node_count - 1; i >= 0; i--) {
        if (strncmp(nodes[i].path, p, len) || (nodes[i].path[len] && nodes[i].path[len] != '/')) continue;
        free(nodes[i].data);
        nodes[i] = nodes[--node_count];
    }
    return 0;
}
static int f_flush(void *c, const char *p) { (void)c; return change() || !at(p) ? -1 : 0; }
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
static void f_log(void *c, const char *l) {
    (void)c;
    snprintf(last_log, sizeof(last_log), "%s", l);
    if (strlen(all_log) + strlen(l) + 2 < sizeof(all_log)) { strcat(all_log, l); strcat(all_log, "\n"); }
}
static const nxinstall_fs_t FS = { NULL, f_kind, f_mkdir, f_write, f_read, f_rename, f_remove, f_flush, f_find, f_log };

static void put(const char *p, const void *d, size_t n) { f_remove(NULL, p); add(p, d, (uint32_t)n, 0); }

/* ============ A machine ============ */

#define KEYS_PATH  "/Library/Store/keys.nxk"
#define CAT_PATH   "/Library/Store/catalogue.nxc"
#define STATE_PATH "/Library/Store/state"
static nxstore_t st;
static char err[NXCAT_ERROR_MAX];

static int live;                       /* memory given out */
static void *t_alloc(size_t n) { live++; return malloc(n); }
static void t_free(void *p) { if (p) live--; free(p); }

static void boot(uint64_t rtc) {
    nxstore_close(&st);
    all_log[0] = last_log[0] = '\0';
    CHECK(nxstore_load(&st, &FS, t_alloc, t_free, NXSTORE_ROOTS_DIR, NXSTORE_IMAGE_DIR, NXSTORE_LIBRARY_DIR, 1, rtc) == 0, "loads");
}

static void new_machine(uint64_t rtc) {
    f_remove(NULL, "/System");
    f_remove(NULL, "/Library");
    fail_at = 0;
    add("/System", "", 0, 1);
    add("/Library", "", 0, 1);
    add(NXSTORE_ROOTS_DIR, "", 0, 1);
    put(NXSTORE_ROOTS_DIR "/test-root.pub", root_text(), strlen(root_text()));
    boot(rtc);
}

static nxstore_result_t keys(blob_t f, uint64_t rtc) { return nxstore_accept_keys(&st, f.b, f.len, rtc, err); }
static nxstore_result_t cata(blob_t f, uint64_t rtc) { return nxstore_accept_catalogue(&st, f.b, f.len, rtc, err); }
#define A NXKEYS_ACTIVE
#define RT NXKEYS_RETIRED
#define RV NXKEYS_REVOKED

static blob_t plain_cat(uint64_t serial, uint64_t issued) { return make_cat(serial, issued, 1, CAT, "0.0.0", PKG, 0, 1); }

static void test_rollback(void) {
    new_machine(T0);
    CHECK(nxstore_status(&st, T0) == NXSTORE_NO_KEYS, "nothing yet");
    CHECK(cata(plain_cat(5, T0), T0) == NXSTORE_ERR_NEEDS_KEYS, "a catalogue needs keys first");
    CHECK(keys(make_keys(3, T0, A, 0, A, 0), T0) == NXSTORE_OK, "first list: %s", err);
    CHECK(nxstore_status(&st, T0) == NXSTORE_NO_CATALOGUE, "keys only");
    CHECK(cata(plain_cat(5, T0), T0) == NXSTORE_OK, "first catalogue: %s", err);
    CHECK(nxstore_status(&st, T0) == NXSTORE_READY, "ready");
    CHECK(at(KEYS_PATH) && at(CAT_PATH) && at(STATE_PATH) && !at(KEYS_PATH ".old") && !at(KEYS_PATH ".new"), "saved, no leftovers");
    int w = writes;
    CHECK(keys(make_keys(3, T0, A, 0, A, 0), T0) == NXSTORE_SAME && cata(plain_cat(5, T0), T0) == NXSTORE_SAME && writes == w,
          "the same files again: nothing to do, nothing written");
    for (int restarted = 0; restarted < 2; restarted++) {
        CHECK(keys(make_keys(2, T0 + 5, A, 0, A, 0), T0) == NXSTORE_ERR_OLD && err[0], "lower key serial");
        CHECK(keys(make_keys(3, T0 + 5, A, 0, A, 0), T0) == NXSTORE_ERR_FORKED && strstr(last_log, "same serial"), "same key serial, other bytes");
        CHECK(cata(plain_cat(4, T0 + 5), T0) == NXSTORE_ERR_OLD, "lower catalogue serial");
        CHECK(cata(plain_cat(5, T0 + 5), T0) == NXSTORE_ERR_FORKED, "same catalogue serial, other bytes");
        CHECK(st.keys.serial == 3 && st.catalogue.serial == 5, "the accepted ones stay");
        w = writes;
        boot(T0);
        CHECK(writes == w, "a normal start writes nothing");
        CHECK(nxstore_status(&st, T0) == NXSTORE_READY, "ready after a restart");
    }
    /* Newer ones work; losing the lists does not lose the serials */
    CHECK(keys(make_keys(4, T0 + 9, A, 0, A, 0), T0) == NXSTORE_OK && cata(plain_cat(8, T0 + 9), T0) == NXSTORE_OK, "newer files");
    f_remove(NULL, KEYS_PATH);
    f_remove(NULL, CAT_PATH);
    boot(T0);
    CHECK(nxstore_status(&st, T0) == NXSTORE_NO_KEYS && strstr(all_log, "key list is gone"), "lists gone, said so");
    CHECK(keys(make_keys(3, T0, A, 0, A, 0), T0) == NXSTORE_ERR_OLD, "the serial is still known");
    CHECK(keys(make_keys(4, T0 + 9, A, 0, A, 0), T0) == NXSTORE_OK && cata(plain_cat(7, T0), T0) == NXSTORE_ERR_OLD &&
          cata(plain_cat(8, T0 + 9), T0) == NXSTORE_OK, "the same files are taken again");

    /* An old file put into /Library/Store by hand is not used either */
    blob_t old = make_keys(3, T0, A, 0, A, 0);
    put(KEYS_PATH, old.b, old.len);
    boot(T0);
    CHECK(st.keys_len == 0 && strstr(all_log, "dropped"), "an old saved list is dropped");

    /* The image's minimums and key list */
    new_machine(T0);
    static const char MIN[] = "# comment\nkeys-serial 10\ncatalogue-serial 20\nbuilt 1800000500\nunknown 7\n";
    put(NXSTORE_IMAGE_DIR "/minimums", MIN, sizeof(MIN) - 1);
    blob_t img = make_keys(10, T0, A, 0, A, 0);
    put(NXSTORE_IMAGE_DIR "/keys.nxk", img.b, img.len);
    boot(0);
    CHECK(st.min_keys == 10 && st.min_catalogue == 20 && st.built == 1800000500ull, "minimums read");
    CHECK(st.keys.serial == 10 && at(KEYS_PATH), "the image's key list is used and saved");
    CHECK(keys(make_keys(9, T0, A, 0, A, 0), T0) == NXSTORE_ERR_OLD && cata(plain_cat(19, T0), T0) == NXSTORE_ERR_OLD, "below the image");
    CHECK(cata(plain_cat(20, T0), T0) == NXSTORE_OK && keys(make_keys(11, T0, A, 0, A, 0), T0) == NXSTORE_OK, "from the image on");
    boot(0);
    CHECK(st.keys.serial == 11 && !strstr(all_log, "not usable"), "the newer saved list wins over the image's");
}

static void test_clock(void) {
    new_machine(T0);
    CHECK(keys(make_keys(1, T0, A, 0, A, 0), T0) == NXSTORE_OK && cata(plain_cat(1, T0), T0) == NXSTORE_OK, "start");
    CHECK(nxstore_status(&st, T0 + 14 * DAY) == NXSTORE_READY && nxstore_status(&st, T0 + 14 * DAY + 1) == NXSTORE_CATALOGUE_EXPIRED,
          "a catalogue lasts 14 days");
    CHECK(nxstore_status(&st, T0 + 90 * DAY + 1) == NXSTORE_KEYS_EXPIRED, "a key list lasts 90 days");
    CHECK(nxstore_status(&st, 1) == NXSTORE_READY && nxstore_now(&st, 1) == T0, "a clock set to 1970 counts as the newest file");
    CHECK(nxstore_now(&st, (uint64_t)-5) == T0, "a clock that reports an error too");

    /* Newer files move time on; a clock set back revives nothing */
    CHECK(keys(make_keys(2, T0 + 20 * DAY, A, 0, A, 0), 1) == NXSTORE_OK, "newer keys with a wrong clock");
    CHECK(nxstore_status(&st, 1) == NXSTORE_CATALOGUE_EXPIRED && nxstore_status(&st, T0) == NXSTORE_CATALOGUE_EXPIRED, "the old catalogue has expired");
    boot(1);
    CHECK(nxstore_now(&st, 1) == T0 + 20 * DAY && nxstore_status(&st, 1) == NXSTORE_CATALOGUE_EXPIRED, "also after a restart");
    CHECK(cata(plain_cat(2, T0 + 21 * DAY), 1) == NXSTORE_OK && nxstore_status(&st, 1) == NXSTORE_READY, "a current one works");

    /* A clock far ahead: expired, but nothing is lost when it is set right */
    uint64_t ahead = T0 + 4000 * DAY;
    CHECK(nxstore_status(&st, ahead) == NXSTORE_KEYS_EXPIRED, "far ahead");
    boot(ahead);
    CHECK(nxstore_status(&st, T0 + 21 * DAY) == NXSTORE_READY, "right again");

    /* A newer list that has expired still brings its revocations */
    CHECK(keys(make_keys(3, T0 + 30 * DAY, A, 0, RV, 0), ahead) == NXSTORE_OK, "expired but newer is taken");
    CHECK(nxstore_status(&st, ahead) == NXSTORE_KEYS_EXPIRED && nxstore_is_revoked(&st, key_of(PKG, "").id), "its revocation counts");
}

static nxmanifest_t man(const char *id, const char *version) {
    nxmanifest_t m;
    memset(&m, 0, sizeof(m));
    snprintf(m.bundle_id, sizeof(m.bundle_id), "%s", id);
    snprintf(m.version, sizeof(m.version), "%s", version);
    return m;
}

static char why[NXAPP_ERROR_MAX];
static int allow(const char *id, const char *version, const uint8_t *seed, uint8_t hash, uint64_t rtc) {
    uint8_t sha[32] = { hash };
    nxmanifest_t m = man(id, version);
    int r = nxstore_allow(&st, &m, key_of(seed, "").id, sha, rtc, why);
    CHECK(r == 1 ? why[0] == '\0' : why[0] != '\0', "a refusal has a reason, a yes has none");
    return r;
}
static int trusted(const uint8_t *seed) {
    nxsign_key_t image[1] = { key_of(PKG, "image") }, out[NXSTORE_PACKAGE_KEYS_MAX];
    size_t n = nxstore_package_keys(&st, image, 1, out);
    for (size_t i = 0; i < n; i++) if (!memcmp(out[i].id, key_of(seed, "").id, 32)) return 1;
    return 0;
}

static void test_key_states(void) {
    new_machine(T0);
    CHECK(trusted(PKG) && !trusted(PKG2) && allow("a.b", "1.0.0", PKG, 7, T0), "without a list: the image's keys");
    CHECK(keys(make_keys(1, T0, A, A, A, A), T0) == NXSTORE_OK, "list");
    CHECK(trusted(PKG) && trusted(PKG2) && !trusted(CAT) && !trusted(CAT2), "package keys of image and list, no catalogue key");
    CHECK(!allow("a.b", "1.0.0", CAT, 7, T0), "a catalogue key signs no package");
    CHECK(cata(make_cat(1, T0, 1, CAT, "2.0.0", PKG, 0, 7), T0) == NXSTORE_OK, "catalogue");
    CHECK(allow("org.neolyx.paint", "2.0.0", PKG, 9, T0), "the listed app, any file");
    CHECK(!allow("org.neolyx.paint", "2.0.0", PKG2, 9, T0) && strstr(why, "key the store names"), "another trusted signer than listed");
    CHECK(!allow("org.neolyx.paint", "1.9.9", PKG, 9, T0) && strstr(why, "2.0.0"), "below min_version");
    CHECK(!allow("org.neolyx.paint", "1.10.0", PKG, 9, T0 + 50 * DAY), "also when the catalogue has expired");
    CHECK(allow("not.listed", "0.0.1", PKG2, 9, T0), "an app the store does not list");
    nxmanifest_t m = man("a.b", "1.0.0");
    uint8_t z[32] = { 0 };
    CHECK(!nxstore_allow(NULL, &m, z, z, T0, why) && !nxstore_allow(&st, NULL, z, z, T0, why) && !nxstore_allow(&st, &m, z, z, T0, NULL), "NULL is no yes");

    /* Retired: only the exact file of a current catalogue */
    CHECK(keys(make_keys(2, T0, A, A, RT, A), T0) == NXSTORE_OK, "PKG retired");
    CHECK(st.catalogue_file != NULL && trusted(PKG), "the catalogue stays, the key can still verify");
    CHECK(allow("org.neolyx.paint", "2.0.0", PKG, 7, T0), "the listed file");
    CHECK(!allow("org.neolyx.paint", "2.0.0", PKG, 8, T0) && !allow("not.listed", "1.0.0", PKG, 7, T0), "nothing else");
    CHECK(!allow("org.neolyx.paint", "2.0.0", PKG, 7, T0 + 15 * DAY), "nor when the catalogue has expired");

    /* Without the catalogue's key nothing is offered (test_replaced_key) */
    CHECK(keys(make_keys(3, T0, RT, A, A, A), T0) == NXSTORE_OK && nxstore_status(&st, T0) == NXSTORE_NO_CATALOGUE, "catalogue key retired");
    CHECK(cata(make_cat(2, T0, 3, CAT, "0.0.0", PKG, 0, 7), T0) == NXSTORE_ERR_INVALID, "it signs nothing new");
    CHECK(cata(make_cat(1, T0, 1, CAT2, "0.0.0", PKG, 0, 7), T0) == NXSTORE_ERR_FORKED, "the serial is still remembered");
    CHECK(cata(make_cat(2, T0, 3, CAT2, "0.0.0", PKG, 0, 7), T0) == NXSTORE_OK, "the next key does");
    boot(T0);
    CHECK(st.catalogue.serial == 2 && nxstore_status(&st, T0) == NXSTORE_READY, "saved");
    CHECK(cata(make_cat(3, T0, 4, CAT2, "0.0.0", PKG, 0, 7), T0) == NXSTORE_ERR_NEEDS_KEYS, "a catalogue for a newer key list waits");

    /* Revoked is for good */
    CHECK(keys(make_keys(4, T0, RV, A, RV, A), T0) == NXSTORE_OK, "revoked");
    CHECK(!trusted(PKG) && !allow("a.b", "1.0.0", PKG, 7, T0) && strstr(why, "withdrawn"), "overrides the image's key");
    CHECK(!allow("org.neolyx.paint", "2.0.0", PKG, 7, T0), "the listed hash does not help");
    CHECK(keys(make_keys(5, T0, 0, A, 0, A), T0) == NXSTORE_OK && !trusted(PKG) && !allow("a.b", "1.0.0", PKG, 7, T0), "a list that omits it");
    CHECK(keys(make_keys(6, T0, A, A, A, A), T0) == NXSTORE_OK && !trusted(PKG) && !allow("a.b", "1.0.0", PKG, 7, T0) &&
          strstr(all_log, "stays revoked"), "a list that calls it active");
    CHECK(cata(make_cat(9, T0, 1, CAT, "0.0.0", PKG2, 0, 7), T0) == NXSTORE_ERR_INVALID, "nor the revoked catalogue key");
    boot(T0);
    CHECK(!trusted(PKG) && trusted(PKG2) && st.revoked_count == 2, "after a restart");
    f_remove(NULL, NXSTORE_ROOTS_DIR);
    boot(T0);
    CHECK(nxstore_status(&st, T0) == NXSTORE_NOT_SET_UP && !trusted(PKG), "also without a root key");
    CHECK(keys(make_keys(7, T0, A, A, A, A), T0) == NXSTORE_ERR_NOT_SET_UP && cata(plain_cat(9, T0), T0) == NXSTORE_ERR_NOT_SET_UP, "no store: refused");

    /* not_after */
    new_machine(T0);
    nxkeys_t l;
    blob_t f = make_keys(1, T0, A, 0, A, 0);
    nxsign_key_t root = key_of(ROOT, "r");
    CHECK(nxkeys_open(f.b, f.len, &root, 1, &l, err) == NXCAT_OK, "reopen");
    l.keys[1].not_after = T0 + 10;
    CHECK(nxkeys_write(&l, ROOT, f.b, sizeof(f.b), &f.len, err) == NXCAT_OK && keys(f, T0) == NXSTORE_OK, "a key with an end");
    CHECK(allow("a.b", "1.0.0", PKG, 7, T0 + 10) && !allow("a.b", "1.0.0", PKG, 7, T0 + 11), "is like retired after it");

    /* Withdrawn apps */
    CHECK(!nxstore_withdrawn(&st, "org.neolyx.paint", "1.0.0"), "nothing known");
    CHECK(cata(make_cat(1, T0, 1, CAT, "2.0.0", PKG, 0, 7), T0) == NXSTORE_OK, "catalogue");
    CHECK(nxstore_withdrawn(&st, "org.neolyx.paint", "1.0.0") && !nxstore_withdrawn(&st, "org.neolyx.paint", "2.0.0") &&
          !nxstore_withdrawn(&st, "a.b", "1.0.0"), "by version");
    CHECK(cata(make_cat(2, T0, 1, CAT, "0.0.0", PKG, NXCAT_FLAG_WITHDRAWN, 7), T0) == NXSTORE_OK &&
          nxstore_withdrawn(&st, "org.neolyx.paint", "9.0.0") && allow("org.neolyx.paint", "9.0.0", PKG, 7, T0), "by flag: a warning, not a block");
}

/* A stolen catalogue key, used as badly as it can be */
static void test_stolen_key(void) {
    const uint64_t top = ~0ull;
    for (int restart = 0; restart < 2; restart++) {
        for (int late = 0; late < 2; late++) {
            /* late: issued on the last day the key list allows */
            new_machine(T0);
            CHECK(keys(make_keys(1, T0, A, A, A, A), T0) == NXSTORE_OK && cata(plain_cat(5, T0), T0) == NXSTORE_OK, "start");
            CHECK(cata(make_cat(top, T0 + (late ? 90 : 1) * DAY, 1, CAT, "9.0.0", PKG2, 0, 1), T0) == NXSTORE_OK, "the thief's catalogue: %s", err);
            if (restart) boot(T0);
            CHECK(cata(make_cat(6, T0 + 2 * DAY, 1, CAT2, "0.0.0", PKG, 0, 1), T0) == NXSTORE_ERR_OLD, "it blocks the store, for now");
            CHECK(nxstore_now(&st, T0) <= st.keys.expires && nxstore_status(&st, T0) != NXSTORE_KEYS_EXPIRED, "it cannot make the key list expire");

            /* The remedy of the design: a new key list */
            CHECK(keys(make_keys(2, T0 + 2 * DAY, RV, A, A, A), T0 + 2 * DAY) == NXSTORE_OK, "new key list: %s", err);
            if (restart) boot(T0 + 2 * DAY);
            CHECK(!st.catalogue_file && allow("org.neolyx.paint", "1.0.0", PKG, 1, T0 + 2 * DAY), "nothing of the thief's catalogue is left");
            CHECK(nxstore_now(&st, T0 + 2 * DAY) == T0 + 2 * DAY, "nor its time");
            CHECK(cata(make_cat(6, T0 + 2 * DAY, 2, CAT2, "2.0.0", PKG, 0, 1), T0 + 2 * DAY) == NXSTORE_OK &&
                  nxstore_status(&st, T0 + 2 * DAY) == NXSTORE_READY, "an honest catalogue is accepted: %s", err);
            CHECK(!allow("org.neolyx.paint", "1.0.0", PKG, 1, T0 + 2 * DAY) && allow("org.neolyx.paint", "2.0.0", PKG, 1, T0 + 2 * DAY), "and counts");
            if (restart) boot(T0 + 2 * DAY);
            CHECK(nxstore_status(&st, T0 + 2 * DAY) == NXSTORE_READY && st.catalogue.serial == 6, "saved");
            CHECK(cata(make_cat(7, T0 + 3 * DAY, 1, CAT2, "0.0.0", PKG, 0, 1), T0 + 3 * DAY) == NXSTORE_ERR_OLD, "one for the older key list is a rollback");
            CHECK(cata(make_cat(5, T0 + 3 * DAY, 2, CAT2, "0.0.0", PKG, 0, 1), T0 + 3 * DAY) == NXSTORE_ERR_OLD, "and so is a lower serial");
            int w = writes;
            boot(T0 + 2 * DAY);
            CHECK(writes == w, "a normal start writes nothing");
        }
    }

    /* A catalogue key of its own stays trusted: only the thief's time goes */
    new_machine(T0);
    CHECK(keys(make_keys(1, T0, A, A, A, A), T0) == NXSTORE_OK && cata(make_cat(1, T0 + 80 * DAY, 1, CAT, "0.0.0", PKG, 0, 1), T0) == NXSTORE_OK &&
          cata(make_cat(2, T0 + 3 * DAY, 1, CAT2, "0.0.0", PKG, 0, 1), T0) == NXSTORE_OK && nxstore_now(&st, T0) == T0 + 80 * DAY, "two keys");
    CHECK(keys(make_keys(2, T0 + 2 * DAY, RV, A, A, A), T0) == NXSTORE_OK && nxstore_now(&st, T0) == T0 + 3 * DAY &&
          nxstore_status(&st, T0) == NXSTORE_READY, "back to the honest catalogue's time");

    /* New lists are blocked: no new catalogue once the key list expired */
    new_machine(T0);
    CHECK(keys(make_keys(1, T0, A, A, A, A), T0) == NXSTORE_OK && cata(make_cat(1, T0, 1, CAT, "2.0.0", PKG, 0, 1), T0) == NXSTORE_OK, "start");
    CHECK(cata(plain_cat(2, T0 + 90 * DAY), T0 + 90 * DAY + 1) == NXSTORE_ERR_NEEDS_KEYS && strstr(err, "expired"), "after 90 days: %s", err);
    CHECK(cata(plain_cat(2, T0 + 90 * DAY + 1), T0) == NXSTORE_ERR_NEEDS_KEYS && nxstore_now(&st, T0) == T0, "issued after that, with a clock that is behind");
    boot(T0 + 100 * DAY);
    CHECK(st.catalogue.serial == 1 && !allow("org.neolyx.paint", "1.0.0", PKG, 1, T0 + 100 * DAY), "the last one still refuses withdrawn versions");
    CHECK(keys(make_keys(2, T0 + 99 * DAY, A, A, A, A), T0 + 100 * DAY) == NXSTORE_OK &&
          cata(make_cat(2, T0 + 99 * DAY, 2, CAT, "0.0.0", PKG, 0, 1), T0 + 100 * DAY) == NXSTORE_OK, "a new key list, then a catalogue");
}

/* The key of the catalogue is retired, or its not_after has passed: the
 * catalogue offers nothing, and goes on refusing */
static void test_replaced_key(void) {
    for (int how = 0; how < 2; how++) {
        const char *what = how ? "not_after" : "retired";
        uint64_t t = how ? T0 + 11 : T0;
        new_machine(T0);
        blob_t f = make_keys(1, T0, A, A, RT, A);
        if (how) {
            nxkeys_t l;
            nxsign_key_t root = key_of(ROOT, "r");
            CHECK(nxkeys_open(f.b, f.len, &root, 1, &l, err) == NXCAT_OK, "reopen");
            l.keys[0].not_after = T0 + 10;
            CHECK(nxkeys_write(&l, ROOT, f.b, sizeof(f.b), &f.len, err) == NXCAT_OK, "write");
        }
        CHECK(keys(f, T0) == NXSTORE_OK && cata(make_cat(1, T0, 1, CAT, "2.0.0", PKG, 0, 7), T0) == NXSTORE_OK, "start");
        CHECK(allow("org.neolyx.paint", "2.0.0", PKG, 7, T0), "%s: before, the listed file of an old package key", what);
        if (!how) CHECK(keys(make_keys(2, T0, RT, A, RT, A), T0) == NXSTORE_OK, "retired");
        for (int restarted = 0; restarted < 2; restarted++) {
            CHECK(st.catalogue_file && nxstore_status(&st, t) == NXSTORE_NO_CATALOGUE, "%s: offers nothing", what);
            CHECK(!allow("org.neolyx.paint", "1.0.0", PKG2, 7, t) && strstr(why, "key the store names"), "%s: another signer: %s", what, why);
            CHECK(!allow("org.neolyx.paint", "2.0.0", PKG, 7, t) && strstr(why, "old key"), "%s: vouches for no file: %s", what, why);
            CHECK(nxstore_withdrawn(&st, "org.neolyx.paint", "1.0.0"), "%s: still warns", what);
            CHECK(cata(make_cat(2, T0, 1, CAT, "0.0.0", PKG, 0, 7), t) == NXSTORE_ERR_INVALID, "%s: signs nothing new", what);
            int w = writes;
            boot(t);
            CHECK(writes == w && !strstr(all_log, "dropped"), "%s: kept over a restart", what);
        }
        /* Revoked is another matter */
        CHECK(keys(make_keys(3, T0, RV, A, A, A), t) == NXSTORE_OK && !st.catalogue_file, "%s, then revoked", what);
    }

    /* The version rule, with an active package key */
    new_machine(T0);
    CHECK(keys(make_keys(1, T0, A, A, A, A), T0) == NXSTORE_OK && cata(make_cat(1, T0, 1, CAT, "2.0.0", PKG, 0, 7), T0) == NXSTORE_OK &&
          keys(make_keys(2, T0, RT, A, A, A), T0) == NXSTORE_OK, "start");
    CHECK(!allow("org.neolyx.paint", "1.9.0", PKG, 9, T0) && strstr(why, "2.0.0") && allow("org.neolyx.paint", "2.0.0", PKG, 9, T0), "min_version still counts");
    CHECK(cata(make_cat(2, T0, 2, CAT2, "1.0.0", PKG, 0, 7), T0) == NXSTORE_OK && nxstore_status(&st, T0) == NXSTORE_READY &&
          allow("org.neolyx.paint", "1.9.0", PKG, 9, T0), "until the next catalogue");
}

static void test_revoked_room(void) {
    new_machine(T0);
    nxkeys_t l;
    static blob_t f;
    uint64_t serial = 0;
    for (int round = 0; round < 17; round++) {
        memset(&l, 0, sizeof(l));
        l.serial = ++serial;
        l.issued = T0;
        l.expires = T0 + DAY;
        l.count = 16;
        for (int i = 0; i < 16; i++) {
            uint8_t seed[32] = { 77, (uint8_t)round, (uint8_t)i };
            l.keys[i] = (nxkeys_entry_t){ key_of(seed, "old"), NXKEYS_ROLE_PACKAGE, NXKEYS_REVOKED, 0 };
        }
        CHECK(nxkeys_write(&l, ROOT, f.b, sizeof(f.b), &f.len, err) == NXCAT_OK, "list");
        CHECK(keys(f, T0) == (round < 16 ? NXSTORE_OK : NXSTORE_ERR_INVALID), "round %d", round);
    }
    CHECK(st.revoked_count == 256 && st.keys.serial == 16 && strstr(last_log, "no room"), "a full memory refuses, it never forgets");
    boot(T0);
    CHECK(st.revoked_count == 256, "all saved");
}

static void test_damage(void) {
    new_machine(T0);
    CHECK(keys(make_keys(3, T0, A, 0, A, RV), T0) == NXSTORE_OK && cata(plain_cat(5, T0), T0) == NXSTORE_OK, "start");
    static const char *const paths[3] = { KEYS_PATH, CAT_PATH, STATE_PATH };
    int bad = 0;
    for (int p = 0; p < 3; p++) {
        node_t keep = *at(paths[p]);
        uint8_t *data = malloc(keep.len);
        memcpy(data, keep.data, keep.len);
        for (uint32_t i = 0; i < keep.len; i += p == 2 ? 1 : 13) {
            data[i] ^= 0x10;
            put(paths[p], data, keep.len);
            data[i] ^= 0x10;
            boot(T0);
            if (!strstr(all_log, "dropped") || (p == 0 && st.keys_len) || (p == 1 && st.catalogue_file)) bad++;
            /* The state comes back from the lists */
            if (p == 2 && (nxstore_status(&st, T0) != NXSTORE_READY || st.seen_keys.serial != 3 || st.revoked_count != 1)) bad++;
            put(paths[p], data, keep.len);
        }
        for (uint32_t n = 0; n < keep.len; n += 37) {
            put(paths[p], data, n);
            boot(T0);
            if (!strstr(all_log, "dropped")) bad++;
        }
        put(paths[p], data, keep.len);
        free(data);
        boot(T0);
        CHECK(nxstore_status(&st, T0) == NXSTORE_READY, "whole again");
    }
    CHECK(bad == 0, "every damaged saved file is dropped (%d were not)", bad);
    CHECK(keys((blob_t){ { 0 }, 0 }, T0) == NXSTORE_ERR_INVALID && cata((blob_t){ { 1 }, 5 }, T0) == NXSTORE_ERR_INVALID, "garbage from the network");
    CHECK(nxstore_accept_keys(&st, NULL, 5, T0, err) == NXSTORE_ERR_ARG && nxstore_accept_keys(NULL, st.keys_file, 5, T0, err) == NXSTORE_ERR_ARG, "NULL");

    /* A disk that fails at any point: said, and the next try saves it */
    for (int n = 1; n < 40; n++) {
        new_machine(T0);
        CHECK(keys(make_keys(1, T0, A, 0, A, 0), T0) == NXSTORE_OK, "start");
        writes = 0;
        fail_at = n;
        nxstore_result_t r = keys(make_keys(2, T0, A, 0, RV, 0), T0);
        int done = writes < n || r == NXSTORE_OK;
        fail_at = 0;
        CHECK(r == (done ? NXSTORE_OK : NXSTORE_ERR_IO) && nxstore_is_revoked(&st, key_of(PKG, "").id), "failure %d: it counts at once", n);
        if (!done) {
            CHECK(keys(make_keys(2, T0, A, 0, RV, 0), T0) == NXSTORE_SAME, "failure %d: saved on the next try", n);
        }
        boot(T0);
        CHECK(st.keys.serial == 2 && nxstore_is_revoked(&st, key_of(PKG, "").id) && !at(KEYS_PATH ".new") && !at(KEYS_PATH ".old"), "failure %d: on the disk", n);
        if (done && writes < n) break;
    }

    /* Read-only, as the Store app: sees it, changes nothing */
    nxstore_close(&st);
    int w = writes;
    CHECK(nxstore_load(&st, &FS, t_alloc, t_free, NXSTORE_ROOTS_DIR, NXSTORE_IMAGE_DIR, NXSTORE_LIBRARY_DIR, 0, T0) == 0 && st.keys.serial == 2, "read-only");
    CHECK(keys(make_keys(9, T0, A, 0, A, 0), T0) == NXSTORE_ERR_IO && writes == w, "and does not write");
}

/* The engine asks after the signature and before it writes */
static int asked;
static int policy(void *ctx, const nxmanifest_t *m, const uint8_t id[32], const uint8_t sha[32], char *text) {
    uint8_t want[32];
    const blob_t *p = ctx;
    asked++;
    CHECK(nxstore_hash(p->b, p->len, want) == 0 && !memcmp(want, sha, 32), "the hash of the whole file");
    CHECK(!memcmp(id, key_of(PKG, "").id, 32) && !strcmp(m->bundle_id, "org.neolyx.paint"), "key and manifest");
    return nxstore_allow(&st, m, id, sha, T0, text);
}

static void test_engine(void) {
    static uint8_t scratch[NXINSTALL_MANIFEST_READ_MAX], prog[1024], tmp[8192];
    static const char MAN[] = "{\n  \"name\": \"Paint\",\n  \"version\": \"1.0.0\",\n  \"bundle_id\": \"org.neolyx.paint\",\n"
                              "  \"category\": \"Utilities\",\n  \"binary\": \"bin/paint\",\n  \"icon\": \"resources/p.nxi\",\n  \"permissions\": []\n}\n";
    memcpy(prog, "\177ELF\2\1\1", 7);
    prog[16] = 2; prog[18] = 62; prog[20] = 1; prog[26] = 0x40; prog[32] = 64; prog[52] = 64; prog[54] = 56; prog[56] = 1;
    prog[64] = 1; prog[68] = 5; prog[82] = 0x40; prog[97] = 4; prog[105] = 4;
    const nxpkg_input_t files[] = { { "bin/paint", prog, sizeof(prog), NXPKG_MODE_EXEC },
                                    { "manifest.npa", (const uint8_t *)MAN, sizeof(MAN) - 1, NXPKG_MODE_FILE },
                                    { "resources/p.nxi", (const uint8_t *)"NXIB123", 7, NXPKG_MODE_FILE } };
    static blob_t p;
    size_t n = 0;
    CHECK(nxpkg_write((const uint8_t *)MAN, sizeof(MAN) - 1, files, 3, tmp, sizeof(tmp), &n) == NXPKG_OK &&
          nxsign_sign(tmp, n, PKG, p.b, sizeof(p.b), &p.len) == NXSIGN_OK, "package made");
    nxsign_key_t k = key_of(PKG, "test-pkg");
    nxinstall_policy_t pol = { &p, policy }, none = { NULL, NULL };
    nxinstall_result_t r;
    char e[NXAPP_ERROR_MAX];

    new_machine(T0);
    CHECK(keys(make_keys(1, T0, A, 0, A, 0), T0) == NXSTORE_OK && cata(make_cat(1, T0, 1, CAT, "1.0.1", PKG, 0, 1), T0) == NXSTORE_OK, "store");
    int w = writes;
    CHECK(nxinstall_package_with(p.b, p.len, "/Applications", &k, 1, &pol, &FS, scratch, &r, e) == NXINSTALL_ERR_POLICY &&
          strstr(e, "1.0.1") && writes == w && !r.changed, "a withdrawn version is refused, nothing written: %s", e);
    CHECK(nxinstall_package_with(p.b, p.len, "/Applications", &k, 1, &none, &FS, scratch, &r, e) == NXINSTALL_ERR_POLICY && writes == w, "a policy without a function refuses");
    p.b[60] ^= 1;
    asked = 0;
    CHECK(nxinstall_package_with(p.b, p.len, "/Applications", &k, 1, &pol, &FS, scratch, &r, e) != NXINSTALL_OK && asked == 0, "not asked about a damaged package");
    p.b[60] ^= 1;
    CHECK(cata(make_cat(2, T0, 1, CAT, "1.0.0", PKG, 0, 1), T0) == NXSTORE_OK &&
          nxinstall_package_with(p.b, p.len, "/Applications", &k, 1, &pol, &FS, scratch, &r, e) == NXINSTALL_OK && asked == 1, "allowed: installed: %s", e);
    CHECK(keys(make_keys(2, T0, A, 0, RV, 0), T0) == NXSTORE_OK &&
          nxinstall_package_with(p.b, p.len, "/Applications", &k, 1, &pol, &FS, scratch, &r, e) == NXINSTALL_ERR_POLICY, "revoked in between: refused");
    f_remove(NULL, "/Applications");
}

int main(void) {
    test_rollback();
    test_clock();
    test_key_states();
    test_stolen_key();
    test_replaced_key();
    test_revoked_room();
    test_damage();
    test_engine();
    nxstore_close(&st);
    CHECK(live == 0, "all memory given back (%d)", live);
    while (node_count) free(nodes[--node_count].data);
    CHECK(nxstore_load(NULL, &FS, t_alloc, t_free, "a", "b", "c", 1, 0) == -1 && nxstore_load(&st, NULL, t_alloc, t_free, "a", "b", "c", 1, 0) == -1, "NULL refused");
    for (int i = -1; i < 12; i++) CHECK(nxstore_strerror((nxstore_result_t)i)[0], "text %d", i);
    printf("[NXSTORE] %d checks, %d failures\n", checks, failures);
    printf("RESULT: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
