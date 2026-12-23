/*
 * NeolyxOS SDK - what a machine knows about the store (see nxstore.h)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxstore.h"
#include <nxcrypto/sha2.h>
#include <nxcrypto/common.h>

/* The state file: header, revoked key ids, then SHA-256 of all before it.
 * The hash finds damage; that only the system writes here is SIP's job.
 *   0 "NXSS"  4 u16 version 2  6 u16 0  8 u64 key list serial  16 32 hash
 *   48 u64 catalogue serial  56 32 hash  88 u64 key list serial it names
 *   96 u64 newest issued of a key list  104 u64 newest issued of a catalogue
 *   112 32 id of the key that signed that catalogue
 *   144 u32 revoked count  148 12 reserved 0 */
#define STATE_HEADER 160
#define STATE_VERSION 2

/* nxstore_t.unsaved: what the disk does not hold yet */
#define DIRTY_KEYS      1
#define DIRTY_CATALOGUE 2
#define DIRTY_STATE     4

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void wr64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static void clear(void *p, size_t n) {
    volatile uint8_t *b = p;
    while (n--) *b++ = 0;
}
static void copy(void *d, const void *s, size_t n) {
    uint8_t *a = d;
    const uint8_t *b = s;
    while (n--) *a++ = *b++;
}
static int same(const uint8_t *a, const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}
static uint64_t max64(uint64_t a, uint64_t b) { return a > b ? a : b; }
static uint64_t min64(uint64_t a, uint64_t b) { return a < b ? a : b; }

/* Append to @dst; cuts, always ends it */
static void cat(char *dst, size_t cap, const char *s) {
    size_t n = 0;
    while (n < cap - 1 && dst[n]) n++;
    while (s && *s && n < cap - 1) dst[n++] = *s++;
    dst[n] = '\0';
}

static void say(const nxstore_t *st, const char *a, const char *b, const char *c) {
    char line[NXINSTALL_LOG_MAX];
    if (!st->fs || !st->fs->log) return;
    line[0] = '\0';
    cat(line, sizeof(line), "nxstore: ");
    cat(line, sizeof(line), a);
    cat(line, sizeof(line), b);
    cat(line, sizeof(line), c);
    st->fs->log(st->fs->ctx, line);
}

static void dec(uint64_t v, char out[21]) {
    char t[21];
    int n = 0, k = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) out[k++] = t[--n];
    out[k] = '\0';
}

static void set_error(char *error, const char *text) {
    if (!error) return;
    error[0] = '\0';
    cat(error, NXCAT_ERROR_MAX, text);
}

const char *nxstore_strerror(nxstore_result_t r) {
    switch (r) {
    case NXSTORE_OK:             return "accepted";
    case NXSTORE_SAME:           return "already accepted";
    case NXSTORE_ERR_ARG:        return "invalid argument";
    case NXSTORE_ERR_NOT_SET_UP: return "this system has no store root key";
    case NXSTORE_ERR_INVALID:    return "the file is damaged or not signed by the store";
    case NXSTORE_ERR_NEEDS_KEYS: return "a newer key list is needed first";
    case NXSTORE_ERR_OLD:        return "the file is older than the one already accepted";
    case NXSTORE_ERR_FORKED:     return "another file with the same serial was accepted before";
    case NXSTORE_ERR_IO:         return "the disk could not save it";
    }
    return "unknown error";
}

/* ============ Files ============ */

/* "<dir>/<name><suffix>". 0 or -1 */
static int make_path(char out[NXINSTALL_PATH_MAX], const char *dir, const char *name, const char *suffix) {
    out[0] = '\0';
    cat(out, NXINSTALL_PATH_MAX, dir);
    cat(out, NXINSTALL_PATH_MAX, "/");
    cat(out, NXINSTALL_PATH_MAX, name);
    cat(out, NXINSTALL_PATH_MAX, suffix);
    size_t n = 0;
    while (out[n]) n++;
    return n < NXINSTALL_PATH_MAX - 1 ? 0 : -1;
}

/*
 * Replace <library>/<name>. A rename never overwrites, so the old file gets
 * out of the way first; both are whole on the disk while neither has the
 * name. nxstore_load looks at all three names.
 */
static int replace_file(const nxstore_t *st, const char *name, const uint8_t *data, size_t len) {
    const nxinstall_fs_t *fs = st->fs;
    char path[NXINSTALL_PATH_MAX], fresh[NXINSTALL_PATH_MAX], old[NXINSTALL_PATH_MAX];
    if (make_path(path, st->library, name, "") || make_path(fresh, st->library, name, ".new") ||
        make_path(old, st->library, name, ".old")) return -1;
    if (fs->remove_tree(fs->ctx, fresh) != 0 || fs->write_file(fs->ctx, fresh, data, (uint32_t)len, 0) != 0 ||
        fs->flush(fs->ctx, fresh) != 0) return -1;
    int kind = fs->kind(fs->ctx, path);
    if (kind < 0) return -1;
    if (kind != NXINSTALL_KIND_NONE) {
        if (fs->remove_tree(fs->ctx, old) != 0 || fs->rename(fs->ctx, path, old) != 0 || fs->flush(fs->ctx, old) != 0)
            return -1;
    }
    if (fs->rename(fs->ctx, fresh, path) != 0 || fs->flush(fs->ctx, path) != 0) return -1;
    /* Only now may the old one go. If that fails, the next load tidies up. */
    (void)fs->remove_tree(fs->ctx, old);
    return 0;
}

static size_t build_state(const nxstore_t *st, uint8_t *out) {
    size_t n = STATE_HEADER + (size_t)st->revoked_count * NXSIGN_ID_LEN;
    clear(out, STATE_HEADER);
    copy(out, "NXSS", 4);
    out[4] = STATE_VERSION;
    wr64(out + 8, st->seen_keys.serial);
    copy(out + 16, st->seen_keys.sha256, 32);
    wr64(out + 48, st->seen_catalogue.serial);
    copy(out + 56, st->seen_catalogue.sha256, 32);
    wr64(out + 88, st->seen_catalogue_keys);
    wr64(out + 96, st->newest_keys);
    wr64(out + 104, st->newest_catalogue);
    copy(out + 112, st->newest_signer, NXSIGN_ID_LEN);
    wr32(out + 144, st->revoked_count);
    copy(out + STATE_HEADER, st->revoked, (size_t)st->revoked_count * NXSIGN_ID_LEN);
    return nxc_sha256(out, n, out + n) == NXC_OK ? n + 32 : 0;
}

/* Put lists and state on the disk, lists first: a serial is remembered only
 * when the file that carries it is there. */
static int save_all(nxstore_t *st) {
    static uint8_t buf[NXSTORE_STATE_CAP];
    const nxinstall_fs_t *fs = st->fs;
    if (!st->writable) return -1;
    int kind = fs->kind(fs->ctx, st->library);
    if (kind == NXINSTALL_KIND_NONE && fs->mkdir(fs->ctx, st->library) != 0) kind = -1;
    size_t n = build_state(st, buf);
    int ok = kind >= 0 && kind != NXINSTALL_KIND_FILE && n != 0;
    if (ok && (st->unsaved & DIRTY_KEYS) && st->keys_len)
        ok = replace_file(st, NXSTORE_KEYS_NAME, st->keys_file, st->keys_len) == 0;
    if (ok) st->unsaved &= ~DIRTY_KEYS;
    if (ok && (st->unsaved & DIRTY_CATALOGUE) && st->catalogue_file)
        ok = replace_file(st, NXSTORE_CATALOGUE_NAME, st->catalogue_file, st->catalogue_len) == 0;
    if (ok) st->unsaved &= ~DIRTY_CATALOGUE;
    if (ok && (st->unsaved & DIRTY_STATE)) ok = replace_file(st, NXSTORE_STATE_NAME, buf, n) == 0;
    if (ok) st->unsaved = 0;
    else say(st, "the disk could not save the store's lists in ", st->library, 0);
    return ok ? 0 : -1;
}

/* ============ What may never go back ============ */

int nxstore_is_revoked(const nxstore_t *st, const uint8_t id[NXSIGN_ID_LEN]) {
    if (!st || !id) return 1;
    for (uint32_t i = 0; i < st->revoked_count; i++) {
        if (same(st->revoked[i], id, NXSIGN_ID_LEN)) return 1;
    }
    return 0;
}

/* 0, or -1 when there is no room (nothing is dropped) */
static int remember_revoked(nxstore_t *st, const uint8_t id[NXSIGN_ID_LEN]) {
    if (nxstore_is_revoked(st, id)) return 0;
    if (st->revoked_count >= NXSTORE_REVOKED_MAX) return -1;
    copy(st->revoked[st->revoked_count++], id, NXSIGN_ID_LEN);
    return 0;
}

/* A key once revoked stays revoked, whatever a later list says */
static void apply_revoked(nxstore_t *st) {
    for (uint32_t i = 0; i < st->keys.count; i++) {
        nxkeys_entry_t *e = &st->keys.keys[i];
        if (e->state == NXKEYS_REVOKED || !nxstore_is_revoked(st, e->key.id)) continue;
        say(st, "a revoked key is listed as usable again; it stays revoked: ", e->key.name, 0);
        e->state = NXKEYS_REVOKED;
    }
}

/* Catalogues are ordered by the key list they name, then by serial. So one
 * that names a newer key list always counts as newer: whoever had a catalogue
 * key cannot block the store beyond the key list that replaces the key, not
 * even with the highest serial there is. <0, 0 or >0 against what was seen */
static int catalogue_order(const nxstore_t *st, uint64_t keys_serial, uint64_t serial) {
    if (keys_serial != st->seen_catalogue_keys) return keys_serial < st->seen_catalogue_keys ? -1 : 1;
    return serial == st->seen_catalogue.serial ? 0 : serial < st->seen_catalogue.serial ? -1 : 1;
}

/* A catalogue's part of the time. 1 when it moved */
static int catalogue_time(nxstore_t *st, uint64_t issued, const uint8_t signer[NXSIGN_ID_LEN]) {
    if (issued <= st->newest_catalogue) return 0;
    st->newest_catalogue = issued;
    copy(st->newest_signer, signer, NXSIGN_ID_LEN);
    return 1;
}

/* Take what a state file remembers; several copies add up. 0 or -1 */
static int merge_state(nxstore_t *st, const uint8_t *b, size_t len) {
    uint8_t hash[32];
    if (len < STATE_HEADER + 32 || !same(b, (const uint8_t *)"NXSS", 4) || b[4] != STATE_VERSION || b[5] || b[6] || b[7])
        return -1;
    uint32_t count = rd32(b + 144);
    if (count > NXSTORE_REVOKED_MAX || len != STATE_HEADER + (size_t)count * NXSIGN_ID_LEN + 32) return -1;
    if (nxc_sha256(b, len - 32, hash) != NXC_OK || !same(hash, b + len - 32, 32)) return -1;
    if (rd64(b + 8) > st->seen_keys.serial) {
        st->seen_keys.serial = rd64(b + 8);
        copy(st->seen_keys.sha256, b + 16, 32);
    }
    if (catalogue_order(st, rd64(b + 88), rd64(b + 48)) > 0) {
        st->seen_catalogue_keys = rd64(b + 88);
        st->seen_catalogue.serial = rd64(b + 48);
        copy(st->seen_catalogue.sha256, b + 56, 32);
    }
    st->newest_keys = max64(st->newest_keys, rd64(b + 96));
    (void)catalogue_time(st, rd64(b + 104), b + 112);
    for (uint32_t i = 0; i < count; i++) {
        if (remember_revoked(st, b + STATE_HEADER + (size_t)i * NXSIGN_ID_LEN) != 0) return -1;
    }
    return 0;
}

/* Serial against what was seen. @sha: of the whole file */
static nxstore_result_t check_serial(const nxstore_seen_t *seen, uint64_t min, uint64_t serial, const uint8_t *sha) {
    if (serial < min || serial < seen->serial) return NXSTORE_ERR_OLD;
    if (serial == seen->serial && !same(seen->sha256, sha, 32)) return NXSTORE_ERR_FORKED;
    return NXSTORE_OK;
}

/* ============ Time ============ */

uint64_t nxstore_now(const nxstore_t *st, uint64_t rtc) {
    if (!st) return rtc;
    if (rtc > 0x7FFFFFFFFFFFFFFFull) rtc = 0;            /* the clock call failed */
    return max64(max64(rtc, st->built), max64(st->newest_keys, st->newest_catalogue));
}

/* Whether the key that signed the catalogue may still sign one. If not, the
 * catalogue only serves to refuse packages. */
static int catalogue_current(const nxstore_t *st, uint64_t now) {
    if (!st->catalogue_file) return 0;
    const nxkeys_entry_t *e = nxkeys_find(&st->keys, st->catalogue.signer);
    return e && e->role == NXKEYS_ROLE_CATALOGUE && e->state == NXKEYS_ACTIVE && (!e->not_after || now <= e->not_after);
}

nxstore_status_t nxstore_status(const nxstore_t *st, uint64_t rtc) {
    if (!st || st->root_count == 0) return NXSTORE_NOT_SET_UP;
    uint64_t now = nxstore_now(st, rtc);
    if (st->keys_len == 0) return NXSTORE_NO_KEYS;
    if (now > st->keys.expires) return NXSTORE_KEYS_EXPIRED;
    if (!catalogue_current(st, now)) return NXSTORE_NO_CATALOGUE;
    return now > st->catalogue.expires ? NXSTORE_CATALOGUE_EXPIRED : NXSTORE_READY;
}

/* ============ Taking a list ============ */

static void drop_catalogue(nxstore_t *st) {
    if (st->catalogue_file) st->release(st->catalogue_file);
    st->catalogue_file = 0;
    st->catalogue_len = 0;
    clear(&st->catalogue, sizeof(st->catalogue));
}

/*
 * Check a catalogue that was accepted before. Its key may have been retired
 * since, or be past its not_after: it still says which packages to refuse.
 * One signed by a revoked key, or by one that is not listed, says nothing.
 */
static nxcat_status_t open_accepted(const nxstore_t *st, const uint8_t *buf, size_t len, nxcat_t *out, char *error) {
    static nxkeys_t keys;
    keys = st->keys;
    for (uint32_t i = 0; i < keys.count; i++) {
        nxkeys_entry_t *e = &keys.keys[i];
        if (e->role != NXKEYS_ROLE_CATALOGUE || e->state == NXKEYS_REVOKED) continue;
        e->state = NXKEYS_ACTIVE;
        e->not_after = 0;
    }
    return nxcat_open(buf, len, &keys, 0, out, error);
}

/* Check a key list and use it. Does not save. */
static nxstore_result_t use_keys(nxstore_t *st, const uint8_t *buf, size_t len, uint64_t rtc, char *error) {
    static nxkeys_t list;
    uint8_t sha[32];
    if (st->root_count == 0) return NXSTORE_ERR_NOT_SET_UP;
    if (len > sizeof(st->keys_file)) {
        set_error(error, "the key list has an impossible size");
        return NXSTORE_ERR_INVALID;
    }
    if (nxkeys_open(buf, len, st->roots, st->root_count, &list, error) != NXCAT_OK) return NXSTORE_ERR_INVALID;
    if (nxc_sha256(buf, len, sha) != NXC_OK) return NXSTORE_ERR_INVALID;
    nxstore_result_t r = check_serial(&st->seen_keys, st->min_keys, list.serial, sha);
    if (r != NXSTORE_OK) return r;
    if (st->keys_len && list.serial == st->seen_keys.serial && list.serial == st->keys.serial) return NXSTORE_SAME;

    int known = list.serial == st->seen_keys.serial && list.issued <= st->newest_keys;
    uint32_t more = 0;
    for (uint32_t i = 0; i < list.count; i++)
        more += list.keys[i].state == NXKEYS_REVOKED && !nxstore_is_revoked(st, list.keys[i].key.id);
    known = known && more == 0;
    if (more > NXSTORE_REVOKED_MAX - st->revoked_count) {
        set_error(error, "there is no room to remember more revoked keys");
        return NXSTORE_ERR_INVALID;
    }
    for (uint32_t i = 0; i < list.count; i++)
        if (list.keys[i].state == NXKEYS_REVOKED) (void)remember_revoked(st, list.keys[i].key.id);
    copy(st->keys_file, buf, len);
    st->keys_len = (uint32_t)len;
    st->keys = list;
    st->seen_keys.serial = list.serial;
    copy(st->seen_keys.sha256, sha, 32);
    st->newest_keys = max64(st->newest_keys, list.issued);
    st->unsaved |= DIRTY_KEYS | (known ? 0 : DIRTY_STATE);
    apply_revoked(st);

    if (st->catalogue_file) {
        nxcat_t again;
        char why[NXCAT_ERROR_MAX];
        if (open_accepted(st, st->catalogue_file, st->catalogue_len, &again, why) != NXCAT_OK) {
            say(st, "the saved catalogue is no longer valid: ", why, 0);
            drop_catalogue(st);
        } else if (!catalogue_current(st, nxstore_now(st, rtc))) {
            say(st, "the key of the saved catalogue was replaced; it only serves to refuse packages now", 0, 0);
        }
    }
    /* Nor does a revoked key keep its word about the time */
    if (st->newest_catalogue && nxstore_is_revoked(st, st->newest_signer)) {
        st->newest_catalogue = 0;
        clear(st->newest_signer, sizeof(st->newest_signer));
        if (st->catalogue_file)
            (void)catalogue_time(st, min64(st->catalogue.issued, st->keys.expires), st->catalogue.signer);
        st->unsaved |= DIRTY_STATE;
    }
    return NXSTORE_OK;
}

/* @saved: it comes from the library, so it was accepted before */
static nxstore_result_t take_catalogue(nxstore_t *st, const uint8_t *buf, size_t len, uint64_t rtc, char *error, int saved) {
    uint8_t sha[32];
    nxcat_t c;
    if (st->root_count == 0) return NXSTORE_ERR_NOT_SET_UP;
    if (st->keys_len == 0) return NXSTORE_ERR_NEEDS_KEYS;
    uint64_t now = nxstore_now(st, rtc);
    nxcat_status_t cs = saved ? open_accepted(st, buf, len, &c, error) : nxcat_open(buf, len, &st->keys, now, &c, error);
    if (cs != NXCAT_OK) return cs == NXCAT_ERR_NEEDS_KEYS ? NXSTORE_ERR_NEEDS_KEYS : NXSTORE_ERR_INVALID;
    if (nxc_sha256(buf, len, sha) != NXC_OK) return NXSTORE_ERR_INVALID;
    int order = catalogue_order(st, c.keys_serial, c.serial);
    if (c.serial < st->min_catalogue || order < 0) return NXSTORE_ERR_OLD;
    if (order == 0 && !same(st->seen_catalogue.sha256, sha, 32)) return NXSTORE_ERR_FORKED;
    if (order == 0 && st->catalogue_file) return NXSTORE_SAME;
    /* A key list vouches for its catalogue keys until it expires, no longer:
     * that is what ends the use of a stolen key where new lists are blocked.
     * It also keeps a catalogue from moving the time past that day. */
    if (!saved && max64(now, c.issued) > st->keys.expires) {
        set_error(error, "the key list has expired; a newer one is needed first");
        return NXSTORE_ERR_NEEDS_KEYS;
    }
    uint8_t *mine = st->alloc(len);
    if (!mine) {
        set_error(error, "not enough memory for the catalogue");
        return NXSTORE_ERR_IO;
    }
    copy(mine, buf, len);
    drop_catalogue(st);
    st->catalogue_file = mine;
    st->catalogue_len = (uint32_t)len;
    st->catalogue = c;
    st->catalogue.base = mine;
    st->seen_catalogue_keys = c.keys_serial;
    st->seen_catalogue.serial = c.serial;
    copy(st->seen_catalogue.sha256, sha, 32);
    int moved = catalogue_time(st, min64(c.issued, st->keys.expires), c.signer);
    st->unsaved |= DIRTY_CATALOGUE | (order == 0 && !moved ? 0 : DIRTY_STATE);
    return NXSTORE_OK;
}

static nxstore_result_t use_catalogue(nxstore_t *st, const uint8_t *buf, size_t len, uint64_t rtc, char *error) {
    return take_catalogue(st, buf, len, rtc, error, 0);
}
static nxstore_result_t use_saved_catalogue(nxstore_t *st, const uint8_t *buf, size_t len, uint64_t rtc, char *error) {
    return take_catalogue(st, buf, len, rtc, error, 1);
}

typedef nxstore_result_t (*use_fn)(nxstore_t *, const uint8_t *, size_t, uint64_t, char *);

static nxstore_result_t accept(nxstore_t *st, const uint8_t *buf, size_t len, uint64_t rtc, char *error,
                               use_fn use, const char *what, const nxstore_seen_t *seen) {
    if (error) error[0] = '\0';
    if (!st || !st->fs || !buf) return NXSTORE_ERR_ARG;
    char why[NXCAT_ERROR_MAX], serial[21];
    why[0] = '\0';
    nxstore_result_t r = use(st, buf, len, rtc, why);
    if (r != NXSTORE_OK && r != NXSTORE_SAME) {
        if (!why[0]) set_error(why, nxstore_strerror(r));
        say(st, what, " refused: ", why);
        set_error(error, why);
        return r;
    }
    if (st->unsaved && save_all(st) != 0) {
        set_error(error, nxstore_strerror(NXSTORE_ERR_IO));
        return NXSTORE_ERR_IO;
    }
    if (r == NXSTORE_OK) {
        dec(seen->serial, serial);
        say(st, what, " accepted, serial ", serial);
    }
    return r;
}

nxstore_result_t nxstore_accept_keys(nxstore_t *st, const uint8_t *buf, size_t len, uint64_t rtc, char *error) {
    return accept(st, buf, len, rtc, error, use_keys, "key list", st ? &st->seen_keys : 0);
}

nxstore_result_t nxstore_accept_catalogue(nxstore_t *st, const uint8_t *buf, size_t len, uint64_t rtc, char *error) {
    return accept(st, buf, len, rtc, error, use_catalogue, "catalogue", st ? &st->seen_catalogue : 0);
}

/* ============ Loading ============ */

static void load_roots(nxstore_t *st, const char *dir) {
    const nxinstall_fs_t *fs = st->fs;
    if (fs->kind(fs->ctx, dir) != NXINSTALL_KIND_DIR) return;
    for (uint32_t i = 0; i < 64; i++) {
        char name[64], path[NXINSTALL_PATH_MAX];
        uint8_t text[NXSIGN_KEY_TEXT_MAX], pub[NXSIGN_KEY_LEN];
        if (fs->find(fs->ctx, dir, "", i, name, sizeof(name)) != 1) return;
        size_t n = 0;
        while (name[n]) n++;
        if (n < 5 || name[0] == '.' || name[n - 4] != '.' || (name[n - 3] | 32) != 'p' || (name[n - 2] | 32) != 'u' ||
            (name[n - 1] | 32) != 'b') continue;
        long got = make_path(path, dir, name, "") == 0 ? fs->read_file(fs->ctx, path, text, sizeof(text)) : -1;
        name[n - 4] = '\0';
        if (st->root_count == NXSTORE_ROOTS_MAX || got <= 0 ||
            nxsign_parse_public((const char *)text, (size_t)got, pub) != NXSIGN_OK ||
            nxsign_key_init(&st->roots[st->root_count], pub, name) != NXSIGN_OK) {
            say(st, "ignored a root key file: ", path, 0);
            continue;
        }
        st->root_count++;
        say(st, "store root key: ", name, 0);
    }
}

/* "<word> <number>" lines; unknown words are skipped */
static void load_minimums(nxstore_t *st, const char *dir) {
    uint8_t text[512];
    char path[NXINSTALL_PATH_MAX];
    if (make_path(path, dir, NXSTORE_MINIMUMS_NAME, "") != 0) return;
    if (st->fs->kind(st->fs->ctx, path) != NXINSTALL_KIND_FILE) return;
    long n = st->fs->read_file(st->fs->ctx, path, text, sizeof(text));
    static const char *const words[3] = { "built ", "keys-serial ", "catalogue-serial " };
    uint64_t *const slots[3] = { &st->built, &st->min_keys, &st->min_catalogue };
    for (long i = 0; i < n;) {
        for (int w = 0; w < 3; w++) {
            long k = 0;
            while (words[w][k] && i + k < n && text[i + k] == (uint8_t)words[w][k]) k++;
            if (words[w][k]) continue;
            uint64_t v = 0;
            for (int d = 0; d < 18 && i + k < n && text[i + k] >= '0' && text[i + k] <= '9'; d++, k++)
                v = v * 10 + (uint64_t)(text[i + k] - '0');
            *slots[w] = v;
        }
        while (i < n && text[i] != '\n') i++;
        i++;
    }
    if (n <= 0) say(st, "cannot read ", path, 0);
}

/*
 * End a replace_file() that a power cut interrupted. Nothing is logged
 * before: a half written .new may use clusters the disk lists as free, so it
 * goes before anything else is written.
 *   .new with the name in place, or with no .old: the new file was not taken
 *        into use, and may be incomplete: removed
 *   .new with .old and no name: .new was flushed before the first rename, so
 *        it is whole: it gets the name
 *   .old alone: it gets the name back
 * Returns 0, or -1 when something is left for the next start.
 */
static int settle(const nxstore_t *st, const char *name) {
    const nxinstall_fs_t *fs = st->fs;
    char path[NXINSTALL_PATH_MAX], fresh[NXINSTALL_PATH_MAX], old[NXINSTALL_PATH_MAX];
    if (make_path(path, st->library, name, "") || make_path(fresh, st->library, name, ".new") ||
        make_path(old, st->library, name, ".old")) return -1;
    int has = fs->kind(fs->ctx, path), has_new = fs->kind(fs->ctx, fresh), has_old = fs->kind(fs->ctx, old);
    if (has < 0 || has_new < 0 || has_old < 0) return -1;
    if (has_new == NXINSTALL_KIND_NONE && has_old == NXINSTALL_KIND_NONE) return 0;
    if (has == NXINSTALL_KIND_NONE && has_old != NXINSTALL_KIND_NONE) {
        const char *from = has_new != NXINSTALL_KIND_NONE ? fresh : old;
        if (fs->rename(fs->ctx, from, path) != 0 || fs->flush(fs->ctx, path) != 0) return -1;
    }
    int rc = fs->remove_tree(fs->ctx, fresh) == 0 && fs->remove_tree(fs->ctx, old) == 0 ? 0 : -1;
    say(st, "ended an interrupted save of ", path, 0);
    return rc;
}

/* Read a saved file through @use (NULL: the state). @dirty: its bit, set
 * when it is damaged so that a good copy replaces it */
static void load_saved(nxstore_t *st, const char *name, uint8_t *buf, uint32_t cap, uint64_t rtc, use_fn use, int dirty) {
    char path[NXINSTALL_PATH_MAX], why[NXCAT_ERROR_MAX];
    if (make_path(path, st->library, name, "") != 0) return;
    int kind = st->fs->kind(st->fs->ctx, path);
    /* A reader can look while the desktop replaces the file */
    if (kind == NXINSTALL_KIND_NONE && !st->writable && make_path(path, st->library, name, ".old") == 0)
        kind = st->fs->kind(st->fs->ctx, path);
    if (kind == NXINSTALL_KIND_NONE) return;
    long n = kind == NXINSTALL_KIND_FILE ? st->fs->read_file(st->fs->ctx, path, buf, cap) : -1;
    why[0] = '\0';
    nxstore_result_t r = NXSTORE_ERR_INVALID;
    int before = st->unsaved;
    if (n <= 0) set_error(why, "it cannot be read");
    else if (use) r = use(st, buf, (size_t)n, rtc, why);
    else if (merge_state(st, buf, (size_t)n) == 0) r = NXSTORE_OK;
    if (r == NXSTORE_OK) {
        /* It is on the disk already; only what the state did not know yet is new */
        st->unsaved = before | (st->unsaved & ~dirty);
        return;
    }
    say(st, path, " was dropped: ", why[0] ? why : nxstore_strerror(r));
    st->unsaved |= dirty;
}

int nxstore_load(nxstore_t *st, const nxinstall_fs_t *fs, void *(*alloc)(size_t), void (*release)(void *),
                 const char *roots_dir, const char *image_dir, const char *library_dir, int writable, uint64_t rtc) {
    if (!st) return -1;
    clear(st, sizeof(*st));
    if (!fs || !fs->kind || !fs->read_file || !fs->find || !alloc || !release || !roots_dir || !image_dir || !library_dir ||
        (writable && (!fs->mkdir || !fs->write_file || !fs->rename || !fs->remove_tree || !fs->flush))) return -1;
    st->fs = fs;
    st->alloc = alloc;
    st->release = release;
    st->library = library_dir;
    st->writable = writable;
    if (writable) {
        static const char *const names[3] = { NXSTORE_KEYS_NAME, NXSTORE_CATALOGUE_NAME, NXSTORE_STATE_NAME };
        int left = 0;
        for (int i = 0; i < 3; i++) left |= settle(st, names[i]);
        if (left) say(st, "an interrupted save could not be cleaned up; the next start tries again", 0, 0);
    }
    load_roots(st, roots_dir);
    load_minimums(st, image_dir);

    uint8_t *buf = alloc(NXCAT_FILE_MAX);
    if (!buf) {
        say(st, "not enough memory to read the saved lists", 0, 0);
        return 0;
    }
    /* The state is read even without a root key: revocations stay */
    load_saved(st, NXSTORE_STATE_NAME, buf, NXSTORE_STATE_CAP, rtc, 0, DIRTY_STATE);
    if (st->root_count) {
        char path[NXINSTALL_PATH_MAX], why[NXCAT_ERROR_MAX];
        uint64_t remembered = st->seen_keys.serial;
        load_saved(st, NXSTORE_KEYS_NAME, buf, NXSTORE_KEYS_FILE_CAP, rtc, use_keys, DIRTY_KEYS);
        long n = make_path(path, image_dir, NXSTORE_KEYS_NAME, "") == 0 && fs->kind(fs->ctx, path) == NXINSTALL_KIND_FILE
                     ? fs->read_file(fs->ctx, path, buf, NXSTORE_KEYS_FILE_CAP) : 0;
        if (n != 0) {
            nxstore_result_t r = n < 0 ? NXSTORE_ERR_INVALID : use_keys(st, buf, (size_t)n, rtc, why);
            /* Older than the saved one is what is expected later on */
            if (r != NXSTORE_OK && r != NXSTORE_SAME && r != NXSTORE_ERR_OLD) say(st, "the image's key list is not usable: ", nxstore_strerror(r), 0);
        }
        if (st->keys_len == 0 && remembered) say(st, "the accepted key list is gone; a new one is needed", 0, 0);
        load_saved(st, NXSTORE_CATALOGUE_NAME, buf, NXCAT_FILE_MAX, rtc, use_saved_catalogue, DIRTY_CATALOGUE);
    }
    release(buf);
    if (st->unsaved && writable) (void)save_all(st);
    return 0;
}

void nxstore_close(nxstore_t *st) {
    if (st && st->release) drop_catalogue(st);
}

/* ============ Deciding about a package ============ */

static int add_key(const nxstore_t *st, const nxsign_key_t *key, nxsign_key_t *out, size_t n) {
    if (nxstore_is_revoked(st, key->id)) return 0;
    const nxkeys_entry_t *e = nxkeys_find(&st->keys, key->id);
    if (e && (e->role != NXKEYS_ROLE_PACKAGE || e->state == NXKEYS_REVOKED)) return 0;
    for (size_t i = 0; i < n; i++) if (same(out[i].id, key->id, NXSIGN_ID_LEN)) return 0;
    out[n] = *key;
    return 1;
}

size_t nxstore_package_keys(const nxstore_t *st, const nxsign_key_t *image_keys, size_t image_count,
                            nxsign_key_t *out) {
    if (!st || !out || (image_count && !image_keys)) return 0;
    size_t n = 0;
    for (size_t i = 0; i < image_count && i < NXSIGN_MAX_KEYS; i++) n += (size_t)add_key(st, &image_keys[i], out, n);
    for (uint32_t i = 0; i < st->keys.count; i++) n += (size_t)add_key(st, &st->keys.keys[i].key, out, n);
    return n;
}

int nxstore_allow(const nxstore_t *st, const nxmanifest_t *m, const uint8_t key_id[NXSIGN_ID_LEN],
                  const uint8_t file_sha256[NXCAT_HASH_LEN], uint64_t rtc, char *why) {
    if (!why) return 0;
    why[0] = '\0';
    if (!st || !m || !key_id || !file_sha256) {
        cat(why, NXAPP_ERROR_MAX, "invalid argument");
        return 0;
    }
    uint64_t now = nxstore_now(st, rtc);
    const nxkeys_entry_t *e = nxkeys_find(&st->keys, key_id);
    if (nxstore_is_revoked(st, key_id) || (e && (e->state == NXKEYS_REVOKED || e->role != NXKEYS_ROLE_PACKAGE))) {
        cat(why, NXAPP_ERROR_MAX, "it is signed with a key that was withdrawn");
        return 0;
    }
    nxcat_app_t app;
    int listed = st->catalogue_file && nxcat_find(&st->catalogue, m->bundle_id, &app) == 0;
    int retired = e && (e->state != NXKEYS_ACTIVE || (e->not_after && now > e->not_after));
    if (retired && !(listed && nxstore_status(st, rtc) == NXSTORE_READY && same(app.package_sha256, file_sha256, NXCAT_HASH_LEN))) {
        cat(why, NXAPP_ERROR_MAX, "it is signed with an old key and is not the copy the store lists now");
        return 0;
    }
    if (!listed) return 1;
    if (!same(app.signer, key_id, NXSIGN_ID_LEN)) {
        cat(why, NXAPP_ERROR_MAX, "it is not signed with the key the store names for this app");
        return 0;
    }
    int order = 0;
    if (nxmanifest_version_compare(m->version, app.min_version, &order) != 0 || order < 0) {
        cat(why, NXAPP_ERROR_MAX, "version ");
        cat(why, NXAPP_ERROR_MAX, m->version);
        cat(why, NXAPP_ERROR_MAX, " was withdrawn; the oldest allowed version is ");
        cat(why, NXAPP_ERROR_MAX, app.min_version);
        return 0;
    }
    return 1;
}

int nxstore_hash(const uint8_t *data, size_t len, uint8_t out[NXCAT_HASH_LEN]) {
    return data && out && nxc_sha256(data, len, out) == NXC_OK ? 0 : -1;
}

int nxstore_withdrawn(const nxstore_t *st, const char *bundle_id, const char *version) {
    nxcat_app_t app;
    int order = 0;
    if (!st || !st->catalogue_file || !bundle_id || !version || nxcat_find(&st->catalogue, bundle_id, &app) != 0) return 0;
    if (app.flags & NXCAT_FLAG_WITHDRAWN) return 1;
    return nxmanifest_version_compare(version, app.min_version, &order) == 0 && order < 0;
}
