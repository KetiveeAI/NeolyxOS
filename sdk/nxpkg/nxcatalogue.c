/*
 * NeolyxOS SDK - the store's key list and catalogue (see nxcatalogue.h)
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxcatalogue.h"
#include "nxmanifest.h"
#include <nxcrypto/sha2.h>
#include <nxcrypto/curve25519.h>
#include <nxcrypto/common.h>

#define FORMAT_VERSION 1

/* ============ Bytes ============ */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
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
static int all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) if (p[i]) return 0;
    return 1;
}
static int magic_is(const uint8_t *p, const char *m) {
    return p[0] == (uint8_t)m[0] && p[1] == (uint8_t)m[1] && p[2] == (uint8_t)m[2] && p[3] == (uint8_t)m[3];
}
static size_t s_len(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}
/* As strcmp on unsigned bytes */
static int s_cmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

/* ============ Errors ============ */

/* "@a@b" into @error; @index >= 0 adds " (record N)" */
static nxcat_status_t fail(char *error, nxcat_status_t st, const char *a, const char *b, long index) {
    if (!error) return st;
    size_t n = 0;
    const char *parts[2] = { a, b };
    for (int i = 0; i < 2; i++) {
        for (const char *s = parts[i]; s && *s && n < NXCAT_ERROR_MAX - 1; s++) error[n++] = *s;
    }
    if (index >= 0 && n < NXCAT_ERROR_MAX - 24) {
        char digits[12];
        int d = 0;
        unsigned long v = (unsigned long)index;
        do { digits[d++] = (char)('0' + v % 10); v /= 10; } while (v && d < 11);
        for (const char *s = " (record "; *s; s++) error[n++] = *s;
        while (d) error[n++] = digits[--d];
        error[n++] = ')';
    }
    error[n] = '\0';
    return st;
}

const char *nxcat_strerror(nxcat_status_t status) {
    switch (status) {
    case NXCAT_OK:             return "valid";
    case NXCAT_ERR_ARG:        return "invalid argument";
    case NXCAT_ERR_FORMAT:     return "the file is damaged or malformed";
    case NXCAT_ERR_SIGNATURE:  return "the file is not signed by a trusted key";
    case NXCAT_ERR_NEEDS_KEYS: return "the catalogue needs a newer key list";
    }
    return "unknown error";
}

/* ============ Text ============ */

int nxcat_text_ok(const uint8_t *s, size_t len) {
    if (!s) return len == 0;
    size_t i = 0;
    while (i < len) {
        uint32_t c = s[i];
        size_t more;
        uint32_t min;
        if (c < 0x80) { more = 0; min = 0; }
        else if ((c & 0xE0) == 0xC0) { more = 1; min = 0x80; c &= 0x1F; }
        else if ((c & 0xF0) == 0xE0) { more = 2; min = 0x800; c &= 0x0F; }
        else if ((c & 0xF8) == 0xF0) { more = 3; min = 0x10000; c &= 0x07; }
        else return 0;
        if (more > len - i - 1) return 0;
        for (size_t k = 1; k <= more; k++) {
            if ((s[i + k] & 0xC0) != 0x80) return 0;
            c = (c << 6) | (s[i + k] & 0x3F);
        }
        if (c < min || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) return 0;
        if (c < 0x20 || (c >= 0x7F && c <= 0x9F)) return 0;                 /* control */
        if (c == 0x2028 || c == 0x2029) return 0;                           /* line and paragraph ends */
        if (c == 0x061C || c == 0x200E || c == 0x200F || (c >= 0x202A && c <= 0x202E) ||
            (c >= 0x2066 && c <= 0x2069)) return 0;                         /* text direction */
        i += more + 1;
    }
    return 1;
}

/* A text field of @cap bytes: ended, only zeros after the end, valid text */
static int field_ok(const uint8_t *p, size_t cap) {
    size_t n = 0;
    while (n < cap && p[n]) n++;
    return n < cap && all_zero(p + n, cap - n) && nxcat_text_ok(p, n);
}

/* Write @s into a field of @cap zeroed bytes. 0, or -1 when it does not fit. */
static int put_field(uint8_t *p, size_t cap, const char *s) {
    if (!s) return -1;
    size_t n = s_len(s);
    if (n >= cap) return -1;
    copy(p, s, n);
    return 0;
}

/* Times both files share. @max: longest time from issued to expires */
static int times_ok(uint64_t issued, uint64_t expires, uint64_t max) {
    return issued > 0 && expires > issued && expires - issued <= max && expires <= 0x7FFFFFFFFFFFFFFFull;
}

/* ============ Key list ============ */

const nxkeys_entry_t *nxkeys_find(const nxkeys_t *list, const uint8_t id[NXSIGN_ID_LEN]) {
    if (!list || !id) return 0;
    for (uint32_t i = 0; i < list->count && i < NXKEYS_MAX; i++) {
        if (same(list->keys[i].key.id, id, NXSIGN_ID_LEN)) return &list->keys[i];
    }
    return 0;
}

static nxcat_status_t keys_read(const uint8_t *buf, size_t len, const nxsign_key_t *roots, size_t root_count,
                                nxkeys_t *out, char *error) {
    if (len < NXKEYS_HEADER_SIZE + NXSIGN_BLOCK_SIZE || len > NXKEYS_FILE_MAX)
        return fail(error, NXCAT_ERR_FORMAT, "the key list has an impossible size", 0, -1);
    if (!magic_is(buf, "NXKL")) return fail(error, NXCAT_ERR_FORMAT, "this is not a key list", 0, -1);
    if (rd16(buf + 4) != FORMAT_VERSION || rd16(buf + 6) != 0)
        return fail(error, NXCAT_ERR_FORMAT, "the key list has an unknown version or flag", 0, -1);
    uint32_t total = rd32(buf + 8), count = rd32(buf + 12);
    if (count == 0 || count > NXKEYS_MAX) return fail(error, NXCAT_ERR_FORMAT, "the key list has a bad number of keys", 0, -1);
    if (total != NXKEYS_HEADER_SIZE + count * NXKEYS_RECORD_SIZE || len != (size_t)total + NXSIGN_BLOCK_SIZE)
        return fail(error, NXCAT_ERR_FORMAT, "the key list does not have the size it states", 0, -1);

    nxsign_status_t st = nxsign_block_verify(NXSIGN_MAGIC_KEYS, buf, total, buf + total, roots, root_count, 0);
    if (st != NXSIGN_OK) return fail(error, NXCAT_ERR_SIGNATURE, "key list: ", nxsign_strerror(st), -1);

    out->serial = rd64(buf + 16);
    out->issued = rd64(buf + 24);
    out->expires = rd64(buf + 32);
    if (out->serial == 0) return fail(error, NXCAT_ERR_FORMAT, "the key list has no serial", 0, -1);
    if (!times_ok(out->issued, out->expires, NXKEYS_VALID_MAX))
        return fail(error, NXCAT_ERR_FORMAT, "the key list has impossible dates or is valid for too long", 0, -1);

    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *r = buf + NXKEYS_HEADER_SIZE + i * NXKEYS_RECORD_SIZE;
        nxkeys_entry_t *e = &out->keys[i];
        if (!field_ok(r + 32, NXKEYS_NAME_MAX) || !nxmanifest_name_ok((const char *)r + 32))
            return fail(error, NXCAT_ERR_FORMAT, "a key has a bad name", 0, (long)i);
        e->role = r[64];
        e->state = r[65];
        e->not_after = rd64(r + 72);
        if (e->role != NXKEYS_ROLE_CATALOGUE && e->role != NXKEYS_ROLE_PACKAGE)
            return fail(error, NXCAT_ERR_FORMAT, "a key has an unknown role", 0, (long)i);
        if (e->state != NXKEYS_ACTIVE && e->state != NXKEYS_RETIRED && e->state != NXKEYS_REVOKED)
            return fail(error, NXCAT_ERR_FORMAT, "a key has an unknown state", 0, (long)i);
        if (!all_zero(r + 66, 6)) return fail(error, NXCAT_ERR_FORMAT, "a key has reserved bytes set", 0, (long)i);
        if (nxsign_key_init(&e->key, r, (const char *)r + 32) != NXSIGN_OK)
            return fail(error, NXCAT_ERR_FORMAT, "a key cannot be used", 0, (long)i);
        /* One key, one role: a catalogue key must never sign a package. A
         * root key is not in the list at all. */
        if (nxkeys_find(out, e->key.id)) return fail(error, NXCAT_ERR_FORMAT, "a key is listed twice", 0, (long)i);
        for (size_t k = 0; k < root_count; k++) {
            if (same(roots[k].id, e->key.id, NXSIGN_ID_LEN))
                return fail(error, NXCAT_ERR_FORMAT, "a root key is listed for daily use", 0, (long)i);
        }
        out->count = i + 1;
    }
    return NXCAT_OK;
}

nxcat_status_t nxkeys_open(const uint8_t *buf, size_t len, const nxsign_key_t *roots, size_t root_count,
                           nxkeys_t *out, char *error) {
    if (error) error[0] = '\0';
    if (!out) return NXCAT_ERR_ARG;
    clear(out, sizeof(*out));
    if (!buf || (root_count && !roots)) return fail(error, NXCAT_ERR_ARG, "invalid argument", 0, -1);
    nxcat_status_t st = keys_read(buf, len, roots, root_count, out, error);
    if (st != NXCAT_OK) clear(out, sizeof(*out));
    return st;
}

nxcat_status_t nxkeys_write(const nxkeys_t *list, const uint8_t root_seed[NXSIGN_KEY_LEN],
                            uint8_t *out, size_t cap, size_t *out_len, char *error) {
    if (error) error[0] = '\0';
    if (!list || !root_seed || !out || !out_len || list->count == 0 || list->count > NXKEYS_MAX)
        return fail(error, NXCAT_ERR_ARG, "invalid argument", 0, -1);
    size_t total = NXKEYS_HEADER_SIZE + (size_t)list->count * NXKEYS_RECORD_SIZE;
    if (cap < total + NXSIGN_BLOCK_SIZE) return fail(error, NXCAT_ERR_ARG, "the buffer is too small", 0, -1);
    clear(out, total + NXSIGN_BLOCK_SIZE);
    copy(out, "NXKL", 4);
    wr16(out + 4, FORMAT_VERSION);
    wr32(out + 8, (uint32_t)total);
    wr32(out + 12, list->count);
    wr64(out + 16, list->serial);
    wr64(out + 24, list->issued);
    wr64(out + 32, list->expires);
    for (uint32_t i = 0; i < list->count; i++) {
        const nxkeys_entry_t *e = &list->keys[i];
        uint8_t *r = out + NXKEYS_HEADER_SIZE + i * NXKEYS_RECORD_SIZE;
        copy(r, e->key.pub, NXSIGN_KEY_LEN);
        if (put_field(r + 32, NXKEYS_NAME_MAX, e->key.name) != 0)
            return fail(error, NXCAT_ERR_FORMAT, "a key name is too long", 0, (long)i);
        r[64] = e->role;
        r[65] = e->state;
        wr64(r + 72, e->not_after);
    }
    uint8_t pub[NXSIGN_KEY_LEN];
    nxsign_key_t root;
    if (nxsign_block_make(NXSIGN_MAGIC_KEYS, out, total, root_seed, out + total) != NXSIGN_OK ||
        nxc_ed25519_public(pub, root_seed) != NXC_OK || nxsign_key_init(&root, pub, "") != NXSIGN_OK)
        return fail(error, NXCAT_ERR_SIGNATURE, "the key list could not be signed", 0, -1);
    nxkeys_t check;
    nxcat_status_t st = nxkeys_open(out, total + NXSIGN_BLOCK_SIZE, &root, 1, &check, error);
    if (st == NXCAT_OK) *out_len = total + NXSIGN_BLOCK_SIZE;
    return st;
}

/* ============ Catalogue ============ */

/* Offsets inside a record */
#define R_BUNDLE_ID   0
#define R_NAME        128
#define R_VERSION     192
#define R_CATEGORY    224
#define R_MIN_VERSION 256
#define R_DEVELOPER   288
#define R_SUMMARY     352
#define R_HASH        512
#define R_SIGNER      544
#define R_SIZE        576
#define R_FLAGS       580
#define R_MIN_ABI     584
#define R_TEXT        588
#define R_ICON        596
#define R_RESERVED    604

static const uint8_t *record(const nxcat_t *cat, uint32_t i) {
    return cat->base + NXCAT_HEADER_SIZE + (size_t)i * NXCAT_RECORD_SIZE;
}

/* Fill @a from a record whose fields were checked */
static void decode(const nxcat_t *cat, const uint8_t *r, nxcat_app_t *a) {
    const char *t = (const char *)r;
    a->bundle_id = t + R_BUNDLE_ID;
    a->name = t + R_NAME;
    a->version = t + R_VERSION;
    a->category = t + R_CATEGORY;
    a->min_version = t + R_MIN_VERSION;
    a->developer = t + R_DEVELOPER;
    a->summary = t + R_SUMMARY;
    copy(a->package_sha256, r + R_HASH, NXCAT_HASH_LEN);
    copy(a->signer, r + R_SIGNER, NXSIGN_ID_LEN);
    a->package_size = rd32(r + R_SIZE);
    a->flags = rd32(r + R_FLAGS);
    a->min_abi = rd32(r + R_MIN_ABI);
    a->description = (const char *)cat->base + cat->text_off + rd32(r + R_TEXT);
    a->description_len = rd32(r + R_TEXT + 4);
    a->icon_off = rd32(r + R_ICON);
    a->icon_size = rd32(r + R_ICON + 4);
}

/* Check one record. @text_at and @icon_at: where its description and icon
 * must start, so that nothing overlaps and nothing is left unnamed. */
static const char *check_record(const nxcat_t *cat, const uint8_t *r, uint32_t *text_at, uint32_t *icon_at) {
    if (!field_ok(r + R_BUNDLE_ID, 128) || !nxmanifest_bundle_id_ok((const char *)r + R_BUNDLE_ID)) return "a bad bundle_id";
    if (!field_ok(r + R_NAME, 64) || !nxmanifest_name_ok((const char *)r + R_NAME)) return "a bad name";
    if (!field_ok(r + R_VERSION, 32) || !nxmanifest_version_ok((const char *)r + R_VERSION)) return "a bad version";
    if (!field_ok(r + R_CATEGORY, 32) || !nxmanifest_category_ok((const char *)r + R_CATEGORY)) return "a bad category";
    if (!field_ok(r + R_MIN_VERSION, 32) || !nxmanifest_version_ok((const char *)r + R_MIN_VERSION)) return "a bad min_version";
    if (!field_ok(r + R_DEVELOPER, 64) || r[R_DEVELOPER] == 0) return "a bad developer";
    if (!field_ok(r + R_SUMMARY, 160)) return "a bad summary";
    if (all_zero(r + R_HASH, NXCAT_HASH_LEN) || all_zero(r + R_SIGNER, NXSIGN_ID_LEN)) return "no package hash or signer";
    uint32_t size = rd32(r + R_SIZE), flags = rd32(r + R_FLAGS);
    if (size <= NXSIGN_BLOCK_SIZE || size > NXCAT_PACKAGE_MAX) return "a bad package size";
    if (flags & ~NXCAT_FLAG_WITHDRAWN) return "an unknown flag";
    int order = 0;
    if (nxmanifest_version_compare((const char *)r + R_VERSION, (const char *)r + R_MIN_VERSION, &order) != 0 ||
        (order < 0 && !(flags & NXCAT_FLAG_WITHDRAWN))) return "a version it withdraws itself";
    uint32_t text_off = rd32(r + R_TEXT), text_size = rd32(r + R_TEXT + 4);
    if (text_off != *text_at || text_size > cat->text_size - *text_at) return "a description outside its place";
    if (!nxcat_text_ok(cat->base + cat->text_off + text_off, text_size)) return "a description that is not plain text";
    uint32_t icon_off = rd32(r + R_ICON), icon_size = rd32(r + R_ICON + 4);
    if (icon_off != *icon_at || icon_size > cat->icons_size - *icon_at) return "an icon outside its place";
    if (!all_zero(r + R_RESERVED, NXCAT_RECORD_SIZE - R_RESERVED)) return "reserved bytes set";
    *text_at += text_size;
    *icon_at += icon_size;
    return 0;
}

static nxcat_status_t cat_read(const uint8_t *buf, size_t len, const nxkeys_t *keys, uint64_t now,
                               nxcat_t *out, char *error) {
    if (len < NXCAT_HEADER_SIZE + NXSIGN_BLOCK_SIZE || len > NXCAT_FILE_MAX)
        return fail(error, NXCAT_ERR_FORMAT, "the catalogue has an impossible size", 0, -1);
    if (!magic_is(buf, "NXCT")) return fail(error, NXCAT_ERR_FORMAT, "this is not a catalogue", 0, -1);
    if (rd16(buf + 4) != FORMAT_VERSION || rd16(buf + 6) != 0)
        return fail(error, NXCAT_ERR_FORMAT, "the catalogue has an unknown version or flag", 0, -1);
    uint32_t total = rd32(buf + 12);
    if (len != (size_t)total + NXSIGN_BLOCK_SIZE)
        return fail(error, NXCAT_ERR_FORMAT, "the catalogue does not have the size it states", 0, -1);

    /* The signature, before any record is looked at */
    nxsign_key_t signers[NXKEYS_MAX];
    size_t n = 0, which = 0;
    for (uint32_t i = 0; i < keys->count && i < NXKEYS_MAX; i++) {
        const nxkeys_entry_t *e = &keys->keys[i];
        if (e->role == NXKEYS_ROLE_CATALOGUE && e->state == NXKEYS_ACTIVE && (e->not_after == 0 || e->not_after >= now))
            signers[n++] = e->key;
    }
    nxsign_status_t st = nxsign_block_verify(NXSIGN_MAGIC_CATALOGUE, buf, total, buf + total, signers, n, &which);
    if (st == NXSIGN_ERR_UNKNOWN_KEY && rd32(buf + 40) > keys->serial)
        return fail(error, NXCAT_ERR_NEEDS_KEYS, nxcat_strerror(NXCAT_ERR_NEEDS_KEYS), 0, -1);
    if (st != NXSIGN_OK) return fail(error, NXCAT_ERR_SIGNATURE, "catalogue: ", nxsign_strerror(st), -1);
    copy(out->signer, signers[which].id, NXSIGN_ID_LEN);

    out->base = buf;
    out->total_size = total;
    out->serial = rd64(buf + 16);
    out->issued = rd64(buf + 24);
    out->expires = rd64(buf + 32);
    out->keys_serial = rd32(buf + 40);
    out->count = rd32(buf + 44);
    out->text_off = rd32(buf + 52);
    out->text_size = rd32(buf + 56);
    out->icons_size = rd32(buf + 60);
    copy(out->icons_sha256, buf + 64, NXCAT_HASH_LEN);

    if (rd32(buf + 8) != NXCAT_HEADER_SIZE || rd32(buf + 48) != NXCAT_HEADER_SIZE)
        return fail(error, NXCAT_ERR_FORMAT, "the catalogue has a bad header", 0, -1);
    if (out->serial == 0) return fail(error, NXCAT_ERR_FORMAT, "the catalogue has no serial", 0, -1);
    if (!times_ok(out->issued, out->expires, NXCAT_VALID_MAX))
        return fail(error, NXCAT_ERR_FORMAT, "the catalogue has impossible dates or is valid for too long", 0, -1);
    if (out->count > NXCAT_MAX_APPS || out->text_off != NXCAT_HEADER_SIZE + out->count * NXCAT_RECORD_SIZE ||
        out->text_off > total || out->text_size != total - out->text_off)
        return fail(error, NXCAT_ERR_FORMAT, "the catalogue's parts do not fit together", 0, -1);
    if (out->icons_size > NXCAT_ICONS_MAX || (out->icons_size == 0 && !all_zero(out->icons_sha256, NXCAT_HASH_LEN)))
        return fail(error, NXCAT_ERR_FORMAT, "the catalogue names a bad icon file", 0, -1);
    if (out->keys_serial > keys->serial)
        return fail(error, NXCAT_ERR_NEEDS_KEYS, nxcat_strerror(NXCAT_ERR_NEEDS_KEYS), 0, -1);

    uint32_t text_at = 0, icon_at = 0;
    for (uint32_t i = 0; i < out->count; i++) {
        const char *bad = check_record(out, record(out, i), &text_at, &icon_at);
        if (bad) return fail(error, NXCAT_ERR_FORMAT, "an app has ", bad, (long)i);
        if (i && s_cmp((const char *)record(out, i - 1), (const char *)record(out, i)) >= 0)
            return fail(error, NXCAT_ERR_FORMAT, "the apps are not sorted or one is listed twice", 0, (long)i);
    }
    if (text_at != out->text_size || icon_at != out->icons_size)
        return fail(error, NXCAT_ERR_FORMAT, "the catalogue carries data that no app names", 0, -1);
    return NXCAT_OK;
}

nxcat_status_t nxcat_open(const uint8_t *buf, size_t len, const nxkeys_t *keys, uint64_t now,
                          nxcat_t *out, char *error) {
    if (error) error[0] = '\0';
    if (!out) return NXCAT_ERR_ARG;
    clear(out, sizeof(*out));
    if (!buf || !keys) return fail(error, NXCAT_ERR_ARG, "invalid argument", 0, -1);
    nxcat_status_t st = cat_read(buf, len, keys, now, out, error);
    if (st != NXCAT_OK) clear(out, sizeof(*out));
    return st;
}

int nxcat_app(const nxcat_t *cat, uint32_t i, nxcat_app_t *out) {
    if (!cat || !cat->base || !out || i >= cat->count) return -1;
    decode(cat, record(cat, i), out);
    return 0;
}

int nxcat_find(const nxcat_t *cat, const char *bundle_id, nxcat_app_t *out) {
    if (!cat || !cat->base || !bundle_id || !out) return -1;
    uint32_t lo = 0, hi = cat->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int c = s_cmp(bundle_id, (const char *)record(cat, mid));
        if (c == 0) return nxcat_app(cat, mid, out);
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    return -1;
}

size_t nxcat_size(const nxcat_app_t *apps, uint32_t count) {
    if ((count && !apps) || count > NXCAT_MAX_APPS) return 0;
    size_t n = NXCAT_HEADER_SIZE + (size_t)count * NXCAT_RECORD_SIZE + NXSIGN_BLOCK_SIZE;
    for (uint32_t i = 0; i < count; i++) {
        if (apps[i].description_len > NXCAT_FILE_MAX - n) return 0;
        n += apps[i].description_len;
    }
    return n;
}

nxcat_status_t nxcat_write(const nxcat_t *head, const nxcat_app_t *apps, uint32_t count,
                           const uint8_t catalogue_seed[NXSIGN_KEY_LEN],
                           uint8_t *out, size_t cap, size_t *out_len, char *error) {
    if (error) error[0] = '\0';
    if (!head || !catalogue_seed || !out || !out_len) return fail(error, NXCAT_ERR_ARG, "invalid argument", 0, -1);
    size_t size = nxcat_size(apps, count);
    if (size == 0) return fail(error, NXCAT_ERR_FORMAT, "the catalogue would be too large", 0, -1);
    if (cap < size) return fail(error, NXCAT_ERR_ARG, "the buffer is too small", 0, -1);
    clear(out, size);
    size_t total = size - NXSIGN_BLOCK_SIZE;
    uint32_t text_off = NXCAT_HEADER_SIZE + count * NXCAT_RECORD_SIZE;
    copy(out, "NXCT", 4);
    wr16(out + 4, FORMAT_VERSION);
    wr32(out + 8, NXCAT_HEADER_SIZE);
    wr32(out + 12, (uint32_t)total);
    wr64(out + 16, head->serial);
    wr64(out + 24, head->issued);
    wr64(out + 32, head->expires);
    wr32(out + 40, head->keys_serial);
    wr32(out + 44, count);
    wr32(out + 48, NXCAT_HEADER_SIZE);
    wr32(out + 52, text_off);
    wr32(out + 56, (uint32_t)(total - text_off));
    wr32(out + 60, head->icons_size);
    copy(out + 64, head->icons_sha256, NXCAT_HASH_LEN);

    uint32_t text_at = 0;
    for (uint32_t i = 0; i < count; i++) {
        const nxcat_app_t *a = &apps[i];
        uint8_t *r = out + NXCAT_HEADER_SIZE + (size_t)i * NXCAT_RECORD_SIZE;
        if (put_field(r + R_BUNDLE_ID, 128, a->bundle_id) || put_field(r + R_NAME, 64, a->name) ||
            put_field(r + R_VERSION, 32, a->version) || put_field(r + R_CATEGORY, 32, a->category) ||
            put_field(r + R_MIN_VERSION, 32, a->min_version) || put_field(r + R_DEVELOPER, 64, a->developer) ||
            put_field(r + R_SUMMARY, 160, a->summary) || (a->description_len && !a->description))
            return fail(error, NXCAT_ERR_FORMAT, "a text is missing or too long", 0, (long)i);
        copy(r + R_HASH, a->package_sha256, NXCAT_HASH_LEN);
        copy(r + R_SIGNER, a->signer, NXSIGN_ID_LEN);
        wr32(r + R_SIZE, a->package_size);
        wr32(r + R_FLAGS, a->flags);
        wr32(r + R_MIN_ABI, a->min_abi);
        wr32(r + R_TEXT, text_at);
        wr32(r + R_TEXT + 4, a->description_len);
        wr32(r + R_ICON, a->icon_off);
        wr32(r + R_ICON + 4, a->icon_size);
        copy(out + text_off + text_at, a->description, a->description_len);
        text_at += a->description_len;
    }

    /* Sign, then read it back with a key list that holds only this key */
    static const uint32_t any_serial = 0xFFFFFFFFu;
    uint8_t pub[NXSIGN_KEY_LEN];
    nxkeys_t keys;
    clear(&keys, sizeof(keys));
    if (nxsign_block_make(NXSIGN_MAGIC_CATALOGUE, out, total, catalogue_seed, out + total) != NXSIGN_OK ||
        nxc_ed25519_public(pub, catalogue_seed) != NXC_OK || nxsign_key_init(&keys.keys[0].key, pub, "") != NXSIGN_OK)
        return fail(error, NXCAT_ERR_SIGNATURE, "the catalogue could not be signed", 0, -1);
    keys.serial = any_serial;
    keys.count = 1;
    keys.keys[0].role = NXKEYS_ROLE_CATALOGUE;
    keys.keys[0].state = NXKEYS_ACTIVE;
    nxcat_t check;
    nxcat_status_t st = nxcat_open(out, size, &keys, head->issued, &check, error);
    if (st == NXCAT_OK) *out_len = size;
    return st;
}
