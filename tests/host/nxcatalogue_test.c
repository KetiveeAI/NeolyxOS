/*
 * Host unit test for the store's key list and catalogue
 * (sdk/nxpkg/nxcatalogue.c):
 *   - what is written is read back, field by field;
 *   - every changed byte, every cut length and added bytes are refused;
 *   - a file that is signed correctly but breaks a rule is refused: every
 *     field is set to bad values and the file is signed again;
 *   - only the right key may sign: roots the key list, active catalogue
 *     keys the catalogue; a signature of one kind of file is no signature
 *     for another;
 *   - random damage under a valid signature never reads outside the file
 *     (run with ASan and UBSan).
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nxcatalogue.h"
#include <nxcrypto/curve25519.h>

static int checks = 0, failures = 0;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { failures++; printf("[NXCAT] FAIL (line %d) ", __LINE__); printf(__VA_ARGS__); printf("\n"); } \
} while (0)

/* Test keys: fixed seeds that no image trusts */
static const uint8_t ROOT[32] = { 1, 1 }, ROOT2[32] = { 1, 2 }, CAT[32] = { 2, 1 }, CAT2[32] = { 2, 2 },
                     PKG[32] = { 3, 1 }, OTHER[32] = { 9, 9 };
#define T0 1800000000ull
#define DAY 86400ull

static nxsign_key_t roots[2];
static char err[NXCAT_ERROR_MAX];

static nxsign_key_t key_of(const uint8_t *seed, const char *name) {
    uint8_t pub[32];
    nxsign_key_t k;
    nxc_ed25519_public(pub, seed);
    nxsign_key_init(&k, pub, name);
    return k;
}

static void wr32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void wr64(uint8_t *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }

/* ============ Key list ============ */

static nxkeys_t good_list(void) {
    nxkeys_t l;
    memset(&l, 0, sizeof(l));
    l.serial = 7;
    l.issued = T0;
    l.expires = T0 + 90 * DAY;
    l.count = 3;
    l.keys[0] = (nxkeys_entry_t){ key_of(CAT, "store-cat"), NXKEYS_ROLE_CATALOGUE, NXKEYS_ACTIVE, 0 };
    l.keys[1] = (nxkeys_entry_t){ key_of(PKG, "release"), NXKEYS_ROLE_PACKAGE, NXKEYS_ACTIVE, T0 + 5 };
    l.keys[2] = (nxkeys_entry_t){ key_of(CAT2, "old cat"), NXKEYS_ROLE_CATALOGUE, NXKEYS_REVOKED, 0 };
    return l;
}

#define KEYS_CAP (NXKEYS_HEADER_SIZE + NXKEYS_MAX * NXKEYS_RECORD_SIZE + NXSIGN_BLOCK_SIZE + 8)
static uint8_t kfile[KEYS_CAP];
static size_t klen;

/* Sign kfile again after a change to its content */
static void resign_keys(void) {
    size_t total = klen - NXSIGN_BLOCK_SIZE;
    nxsign_block_make(NXSIGN_MAGIC_KEYS, kfile, total, ROOT, kfile + total);
}

static nxcat_status_t open_keys(nxkeys_t *l) { return nxkeys_open(kfile, klen, roots, 2, l, err); }

static void write_list(void) {
    nxkeys_t l = good_list();
    CHECK(nxkeys_write(&l, ROOT, kfile, sizeof(kfile), &klen, err) == NXCAT_OK, "key list written: %s", err);
}

/* Change @n bytes at @off to @v, sign, and expect a refusal */
static void bad_key_bytes(const char *what, size_t off, const void *v, size_t n) {
    nxkeys_t l;
    write_list();
    memcpy(kfile + off, v, n);
    resign_keys();
    CHECK(open_keys(&l) == NXCAT_ERR_FORMAT && err[0], "key list with %s refused", what);
    CHECK(l.count == 0 && l.serial == 0, "nothing is handed out for %s", what);
}
static void bad_key_byte(const char *what, size_t off, uint8_t v) { bad_key_bytes(what, off, &v, 1); }
static void bad_key_u64(const char *what, size_t off, uint64_t v) {
    uint8_t b[8];
    wr64(b, v);
    bad_key_bytes(what, off, b, 8);
}

static void test_keys(void) {
    nxkeys_t l, want = good_list();
    write_list();
    CHECK(klen == 40 + 3 * 80 + 128, "size as specified");
    CHECK(open_keys(&l) == NXCAT_OK, "good list opens: %s", err);
    CHECK(l.serial == 7 && l.issued == T0 && l.expires == T0 + 90 * DAY && l.count == 3, "header read");
    for (int i = 0; i < 3; i++) {
        CHECK(!memcmp(&l.keys[i].key, &want.keys[i].key, sizeof(nxsign_key_t)) && l.keys[i].role == want.keys[i].role &&
              l.keys[i].state == want.keys[i].state && l.keys[i].not_after == want.keys[i].not_after, "key %d read", i);
        CHECK(nxkeys_find(&l, want.keys[i].key.id) == &l.keys[i], "key %d found by id", i);
    }
    CHECK(nxkeys_find(&l, roots[0].id) == NULL && nxkeys_find(NULL, roots[0].id) == NULL, "unknown id not found");

    int refused = 1;
    for (size_t i = 0; i < klen; i++) {
        for (int bit = 0; bit < 8; bit++) {
            kfile[i] ^= (uint8_t)(1 << bit);
            if (open_keys(&l) == NXCAT_OK) refused = 0;
            kfile[i] ^= (uint8_t)(1 << bit);
        }
    }
    CHECK(refused, "every changed bit is refused");
    refused = 1;
    size_t whole = klen;
    for (klen = 0; klen < whole; klen++) refused &= open_keys(&l) != NXCAT_OK;
    klen = whole + 1;
    refused &= open_keys(&l) != NXCAT_OK;
    klen = whole;
    CHECK(refused, "every other length is refused");

    /* Who signed */
    nxkeys_t w = good_list();
    CHECK(nxkeys_write(&w, ROOT2, kfile, sizeof(kfile), &klen, err) == NXCAT_OK && open_keys(&l) == NXCAT_OK, "the spare root key may sign");
    CHECK(nxkeys_write(&w, OTHER, kfile, sizeof(kfile), &klen, err) == NXCAT_OK && open_keys(&l) == NXCAT_ERR_SIGNATURE, "another key may not");
    write_list();
    CHECK(nxkeys_open(kfile, klen, roots, 0, &l, err) == NXCAT_ERR_SIGNATURE, "no root keys: refused");
    /* The right key, but the signature of another kind of file */
    size_t total = klen - NXSIGN_BLOCK_SIZE;
    static const char *const others[] = { NXSIGN_MAGIC, NXSIGN_MAGIC_CATALOGUE };
    for (int i = 0; i < 2; i++) {
        nxsign_block_make(others[i], kfile, total, ROOT, kfile + total);
        CHECK(open_keys(&l) == NXCAT_ERR_SIGNATURE, "a %s signature is no key list signature", others[i]);
        memcpy(kfile + total, NXSIGN_MAGIC_KEYS, 4);
        CHECK(open_keys(&l) == NXCAT_ERR_SIGNATURE, "nor with its magic changed");
    }

    bad_key_byte("another magic", 0, 'X');
    bad_key_byte("version 2", 4, 2);
    bad_key_byte("a flag", 6, 1);
    bad_key_byte("a wrong total size", 8, 0);
    bad_key_byte("no keys", 12, 0);
    bad_key_byte("too few keys", 12, 2);
    bad_key_byte("17 keys", 12, 17);
    bad_key_byte("four billion keys", 15, 0xFF);
    bad_key_u64("serial 0", 16, 0);
    bad_key_u64("no issue time", 24, 0);
    bad_key_u64("expiry before issue", 32, T0 - 1);
    bad_key_u64("expiry at issue", 32, T0);
    bad_key_u64("91 days", 32, T0 + 90 * DAY + 1);
    bad_key_u64("an endless expiry", 32, UINT64_MAX);
    size_t r = NXKEYS_HEADER_SIZE + NXKEYS_RECORD_SIZE;      /* the second key */
    bad_key_bytes("the first key again", r, want.keys[0].key.pub, 32);
    bad_key_bytes("a root key", r, roots[1].pub, 32);
    bad_key_byte("an empty name", r + 32, 0);
    bad_key_byte("a control character in a name", r + 33, 7);
    bad_key_byte("bytes after the end of a name", r + 32 + 20, 'x');
    bad_key_bytes("an unended name", r + 32, "abcdefghijklmnopqrstuvwxyzabcdef", 32);
    bad_key_byte("role 0", r + 64, 0);
    bad_key_byte("role 3", r + 64, 3);
    bad_key_byte("state 0", r + 65, 0);
    bad_key_byte("state 4", r + 65, 4);
    for (size_t i = 66; i < 72; i++) bad_key_byte("a reserved byte", r + i, 1);

    /* The writer refuses what the reader would */
    nxkeys_t b = good_list();
    b.expires += 1;
    CHECK(nxkeys_write(&b, ROOT, kfile, sizeof(kfile), &klen, err) == NXCAT_ERR_FORMAT, "writer: too long valid");
    b = good_list();
    b.count = 17;
    CHECK(nxkeys_write(&b, ROOT, kfile, sizeof(kfile), &klen, err) == NXCAT_ERR_ARG, "writer: too many keys");
    b = good_list();
    CHECK(nxkeys_write(&b, ROOT, kfile, 40, &klen, err) == NXCAT_ERR_ARG, "writer: small buffer");
    memset(b.keys[0].key.name, 'n', 40);
    b.keys[0].key.name[40] = 0;
    CHECK(nxkeys_write(&b, ROOT, kfile, sizeof(kfile), &klen, err) == NXCAT_ERR_FORMAT, "writer: long name");
    CHECK(nxkeys_open(NULL, 5, roots, 2, &l, err) == NXCAT_ERR_ARG && nxkeys_open(kfile, 5, roots, 2, NULL, err) == NXCAT_ERR_ARG,
          "NULL refused");
}

/* ============ Catalogue ============ */

static nxkeys_t trust;
static uint8_t cfile[16384];
static size_t clen;
static const char DESC0[] = "Draws pictures. Größe und Farbe: 絵 🎨";
static const char DESC2[] = "Third";

static void good_cat(nxcat_t *h, nxcat_app_t a[3]) {
    memset(h, 0, sizeof(*h));
    memset(a, 0, 3 * sizeof(*a));
    h->serial = 100;
    h->issued = T0;
    h->expires = T0 + 14 * DAY;
    h->keys_serial = 7;
    h->icons_size = 30;
    memset(h->icons_sha256, 0xAB, 32);
    static const char *const ids[3] = { "org.neolyx.a", "org.neolyx.b", "org.neolyx.b-c" };
    for (int i = 0; i < 3; i++) {
        a[i].bundle_id = ids[i];
        a[i].name = i ? "Other App" : "Paint";
        a[i].version = "1.10.0";
        a[i].category = "Utilities";
        a[i].min_version = i ? "0.0.0" : "1.9.0";
        a[i].developer = "NeolyxOS";
        a[i].summary = i == 1 ? "" : "Draw and colour";
        memset(a[i].package_sha256, 0x10 + i, 32);
        memcpy(a[i].signer, trust.keys[1].key.id, 32);
        a[i].package_size = 5000;
        a[i].min_abi = 1u << 16 | 4;
        a[i].icon_off = i ? 20 : 0;
        a[i].icon_size = i == 0 ? 20 : i == 1 ? 0 : 10;
    }
    a[0].description = DESC0;
    a[0].description_len = sizeof(DESC0) - 1;
    a[2].description = DESC2;
    a[2].description_len = sizeof(DESC2) - 1;
    a[2].flags = NXCAT_FLAG_WITHDRAWN;
}

static void write_cat(void) {
    nxcat_t h;
    nxcat_app_t a[3];
    good_cat(&h, a);
    CHECK(nxcat_write(&h, a, 3, CAT, cfile, sizeof(cfile), &clen, err) == NXCAT_OK, "catalogue written: %s", err);
}

static void resign_cat(void) {
    size_t total = clen - NXSIGN_BLOCK_SIZE;
    nxsign_block_make(NXSIGN_MAGIC_CATALOGUE, cfile, total, CAT, cfile + total);
}

static nxcat_status_t open_cat(nxcat_t *c) { return nxcat_open(cfile, clen, &trust, T0 + DAY, c, err); }

static void bad_cat_bytes(const char *what, size_t off, const void *v, size_t n) {
    nxcat_t c;
    write_cat();
    memcpy(cfile + off, v, n);
    resign_cat();
    CHECK(open_cat(&c) == NXCAT_ERR_FORMAT && err[0], "catalogue with %s refused", what);
    CHECK(c.base == NULL && c.count == 0, "nothing is handed out for %s", what);
}
static void bad_cat_byte(const char *what, size_t off, uint8_t v) { bad_cat_bytes(what, off, &v, 1); }
static void bad_cat_u32(const char *what, size_t off, uint32_t v) {
    uint8_t b[4];
    wr32(b, v);
    bad_cat_bytes(what, off, b, 4);
}
static void bad_cat_u64(const char *what, size_t off, uint64_t v) {
    uint8_t b[8];
    wr64(b, v);
    bad_cat_bytes(what, off, b, 8);
}

static void test_catalogue(void) {
    nxcat_t c, h;
    nxcat_app_t a[3], g;
    good_cat(&h, a);
    write_cat();
    CHECK(clen == 96 + 3 * 640 + a[0].description_len + a[2].description_len + 128, "size as specified");
    CHECK(open_cat(&c) == NXCAT_OK, "good catalogue opens: %s", err);
    CHECK(c.serial == 100 && c.issued == T0 && c.expires == T0 + 14 * DAY && c.keys_serial == 7 && c.count == 3 &&
          c.icons_size == 30 && !memcmp(c.icons_sha256, h.icons_sha256, 32), "header read");
    CHECK(!memcmp(c.signer, trust.keys[0].key.id, 32), "signer reported");
    for (uint32_t i = 0; i < 3; i++) {
        CHECK(nxcat_app(&c, i, &g) == 0, "app %u read", i);
        CHECK(!strcmp(g.bundle_id, a[i].bundle_id) && !strcmp(g.name, a[i].name) && !strcmp(g.version, a[i].version) &&
              !strcmp(g.category, a[i].category) && !strcmp(g.min_version, a[i].min_version) &&
              !strcmp(g.developer, a[i].developer) && !strcmp(g.summary, a[i].summary), "app %u texts", i);
        CHECK(!memcmp(g.package_sha256, a[i].package_sha256, 32) && !memcmp(g.signer, a[i].signer, 32) &&
              g.package_size == a[i].package_size && g.flags == a[i].flags && g.min_abi == a[i].min_abi &&
              g.icon_off == a[i].icon_off && g.icon_size == a[i].icon_size, "app %u numbers", i);
        CHECK(g.description_len == a[i].description_len &&
              (g.description_len == 0 || !memcmp(g.description, a[i].description, g.description_len)), "app %u description", i);
        CHECK(nxcat_find(&c, a[i].bundle_id, &g) == 0 && !strcmp(g.bundle_id, a[i].bundle_id), "app %u found", i);
    }
    CHECK(nxcat_app(&c, 3, &g) == -1 && nxcat_app(&c, UINT32_MAX, &g) == -1 && nxcat_app(NULL, 0, &g) == -1, "no app past the end");
    static const char *const none[] = { "", "org.neolyx", "org.neolyx.aa", "org.neolyx.b-", "zzz", "a" };
    for (int i = 0; i < 6; i++) CHECK(nxcat_find(&c, none[i], &g) == -1, "'%s' is not found", none[i]);

    int refused = 1;
    for (size_t i = 0; i < clen; i++) {
        cfile[i] ^= (uint8_t)(1 << (i % 8));
        if (open_cat(&c) == NXCAT_OK) refused = 0;
        cfile[i] ^= (uint8_t)(1 << (i % 8));
    }
    CHECK(refused, "every changed byte is refused");
    refused = 1;
    size_t whole = clen;
    for (clen = 0; clen < whole; clen++) refused &= open_cat(&c) != NXCAT_OK;
    clen = whole + 1;
    refused &= open_cat(&c) != NXCAT_OK;
    clen = whole;
    CHECK(refused, "every other length is refused");

    /* An empty catalogue is valid */
    memset(&h, 0, sizeof(h));
    h.serial = 1; h.issued = T0; h.expires = T0 + DAY; h.keys_serial = 1;
    CHECK(nxcat_write(&h, NULL, 0, CAT, cfile, sizeof(cfile), &clen, err) == NXCAT_OK && open_cat(&c) == NXCAT_OK && c.count == 0 &&
          nxcat_find(&c, "org.neolyx.a", &g) == -1, "an empty catalogue: %s", err);
}

static void test_catalogue_signer(void) {
    nxcat_t c, h;
    nxcat_app_t a[3];
    static const struct { const uint8_t *seed; const char *who; } bad[] = {
        { PKG, "a package key" }, { CAT2, "a revoked catalogue key" }, { ROOT, "a root key" }, { OTHER, "an unknown key" }
    };
    good_cat(&h, a);
    for (int i = 0; i < 4; i++) {
        CHECK(nxcat_write(&h, a, 3, bad[i].seed, cfile, sizeof(cfile), &clen, err) == NXCAT_OK &&
              open_cat(&c) == NXCAT_ERR_SIGNATURE, "%s cannot sign a catalogue", bad[i].who);
    }
    write_cat();
    nxkeys_t saved = trust;
    trust.keys[0].state = NXKEYS_RETIRED;
    CHECK(open_cat(&c) == NXCAT_ERR_SIGNATURE, "nor a retired key");
    trust = saved;
    trust.keys[0].not_after = T0 + DAY - 1;
    CHECK(open_cat(&c) == NXCAT_ERR_SIGNATURE, "nor a key past its last day");
    trust.keys[0].not_after = T0 + DAY;
    CHECK(open_cat(&c) == NXCAT_OK, "on its last second it may");
    trust = saved;
    trust.serial = 6;
    CHECK(open_cat(&c) == NXCAT_ERR_NEEDS_KEYS && c.base == NULL, "a newer key list is asked for");
    trust.keys[0].key = key_of(OTHER, "x");
    CHECK(open_cat(&c) == NXCAT_ERR_NEEDS_KEYS, "also when the signer is not known yet");
    trust = saved;
    size_t total = clen - NXSIGN_BLOCK_SIZE;
    nxsign_block_make(NXSIGN_MAGIC, cfile, total, CAT, cfile + total);
    CHECK(open_cat(&c) == NXCAT_ERR_SIGNATURE, "a package signature is no catalogue signature");
    memcpy(cfile + total, NXSIGN_MAGIC_CATALOGUE, 4);
    CHECK(open_cat(&c) == NXCAT_ERR_SIGNATURE, "nor with its magic changed");
}

static void test_catalogue_rules(void) {
    bad_cat_byte("another magic", 0, 'X');
    bad_cat_byte("version 2", 4, 2);
    bad_cat_byte("a flag", 7, 1);
    bad_cat_u32("another header size", 8, 100);
    bad_cat_u32("a wrong total size", 12, 96);
    bad_cat_u64("serial 0", 16, 0);
    bad_cat_u64("no issue time", 24, 0);
    bad_cat_u64("expiry before issue", 32, T0 - 1);
    bad_cat_u64("15 days", 32, T0 + 14 * DAY + 1);
    bad_cat_u64("an endless expiry", 32, UINT64_MAX);
    bad_cat_u32("one record less", 44, 2);
    bad_cat_u32("2049 records", 44, 2049);
    bad_cat_u32("a record count that overflows", 44, 0x06666667);
    bad_cat_u32("records elsewhere", 48, 97);
    bad_cat_u32("text elsewhere", 52, 96);
    bad_cat_u32("a shorter text", 56, 1);
    bad_cat_u32("a larger icon file", 60, 31);
    bad_cat_u32("a huge icon file", 60, UINT32_MAX);

    size_t r = 96 + 640;                       /* the second app */
    bad_cat_byte("a bundle_id with a capital", r + 0, 'O');
    bad_cat_byte("bytes after the bundle_id", r + 100, 'x');
    bad_cat_bytes("a duplicate", r, "org.neolyx.a", 13);
    bad_cat_bytes("apps out of order", r, "org.neolyx.0", 13);
    bad_cat_byte("a slash in the name", r + 129, '/');
    bad_cat_byte("no name", r + 128, 0);
    bad_cat_byte("a version of words", r + 192, 'v');
    bad_cat_byte("an unknown category", r + 224, 'X');
    bad_cat_byte("no min_version", r + 256, 0);
    bad_cat_bytes("a version below its own min_version", r + 256, "1.10.1", 7);
    bad_cat_byte("no developer", r + 288, 0);
    bad_cat_byte("a control character", r + 289, '\n');
    char full[160];
    memset(full, 'a', sizeof(full));
    bad_cat_bytes("an unended summary", r + 352, full, 160);
    bad_cat_bytes("broken UTF-8", r + 352, "\xC3(", 2);
    bad_cat_bytes("reversed text", r + 352, "\xE2\x80\xAE" "abc", 6);
    uint8_t zero[32] = { 0 };
    bad_cat_bytes("no package hash", r + 512, zero, 32);
    bad_cat_bytes("no signer", r + 544, zero, 32);
    bad_cat_u32("an empty package", r + 576, 0);
    bad_cat_u32("a package over 32 MB", r + 576, 32u * 1024 * 1024 + 1);
    bad_cat_u32("an unknown flag", r + 580, 2);
    bad_cat_u32("a description with a gap", r + 588, 999);
    bad_cat_u32("an overlapping description", r + 588, 0);
    bad_cat_u32("a description past the end", r + 592, UINT32_MAX);
    bad_cat_u32("an overlapping icon", r + 596, 19);
    bad_cat_u32("an icon past the end", r + 600, UINT32_MAX);
    for (size_t i = 604; i < 640; i++) bad_cat_byte("a reserved byte", r + i, 1);
    bad_cat_byte("a tab in a description", 96 + 3 * 640 + 2, '\t');
    bad_cat_byte("a zero byte in a description", 96 + 3 * 640 + 2, 0);

    nxcat_t h;
    nxcat_app_t a[3];
    good_cat(&h, a);
    a[0].min_version = "2.0.0";
    a[0].flags = NXCAT_FLAG_WITHDRAWN;
    CHECK(nxcat_write(&h, a, 3, CAT, cfile, sizeof(cfile), &clen, err) == NXCAT_OK, "a withdrawn app may withdraw every version: %s", err);
    CHECK(nxcat_write(&h, a, 3, CAT, cfile, clen - 1, &clen, err) == NXCAT_ERR_ARG, "writer: small buffer");
    a[1].summary = NULL;
    CHECK(nxcat_write(&h, a, 3, CAT, cfile, sizeof(cfile), &clen, err) == NXCAT_ERR_FORMAT, "writer: missing text");
    CHECK(nxcat_size(a, NXCAT_MAX_APPS + 1) == 0, "writer: too many apps");
    a[0].description_len = NXCAT_FILE_MAX;
    CHECK(nxcat_size(a, 3) == 0, "writer: too large");
}

static void test_text(void) {
    static const struct { const char *s; int ok; } t[] = {
        { "", 1 }, { "plain", 1 }, { "\xC3\xA9", 1 }, { "\xE2\x82\xAC", 1 }, { "\xF0\x9F\x8E\xA8", 1 }, { "\xF4\x8F\xBF\xBF", 1 },
        { "\x80", 0 }, { "\xC3", 0 }, { "\xE2\x82", 0 }, { "\xF0\x9F\x8E", 0 }, { "\xC0\xAF", 0 }, { "\xC1\xBF", 0 },
        { "\xE0\x80\xAF", 0 }, { "\xF0\x80\x80\xAF", 0 }, { "\xED\xA0\x80", 0 }, { "\xF4\x90\x80\x80", 0 }, { "\xFF", 0 },
        { "\x7F", 0 }, { "\xC2\x85", 0 }, { "a\nb", 0 }, { "\xE2\x80\xA8", 0 }, { "\xE2\x80\x8F", 0 }, { "\xE2\x81\xA6", 0 },
        { "\xD8\x9C", 0 },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++)
        CHECK(nxcat_text_ok((const uint8_t *)t[i].s, strlen(t[i].s)) == t[i].ok, "text %zu", i);
    CHECK(!nxcat_text_ok((const uint8_t *)"a\0b", 3), "zero byte");
}

/* Damage under a valid signature: refused or read, never outside the file.
 * The file is a heap block of its exact size, so ASan sees every overrun. */
static void test_random(void) {
    srand(1);
    int opened = 0, refused = 0;
    static uint8_t good[sizeof(cfile)];
    write_cat();
    memcpy(good, cfile, clen);
    for (int round = 0; round < 2500; round++) {
        nxcat_t c;
        nxcat_app_t g;
        memcpy(cfile, good, clen);
        int n = 1 + rand() % 3;
        for (int i = 0; i < n; i++) {
            size_t at = (size_t)rand() % (clen - NXSIGN_BLOCK_SIZE);
            if (rand() % 2) wr32(cfile + (at & ~3u) % (clen - NXSIGN_BLOCK_SIZE - 4), (uint32_t)rand() * (uint32_t)(rand() % 3));
            else cfile[at] = (uint8_t)rand();
        }
        resign_cat();
        uint8_t *exact = malloc(clen);
        if (!exact) { CHECK(0, "out of memory"); return; }
        memcpy(exact, cfile, clen);
        if (nxcat_open(exact, clen, &trust, T0, &c, err) == NXCAT_OK) {
            opened++;
            volatile uint32_t sum = 0;
            for (uint32_t i = 0; i < c.count; i++) {
                nxcat_app(&c, i, &g);
                for (uint32_t k = 0; k < g.description_len; k++) sum += (uint8_t)g.description[k];
                sum += (uint32_t)(strlen(g.name) + strlen(g.bundle_id) + strlen(g.summary));
                if (g.icon_size > c.icons_size || g.icon_off > c.icons_size - g.icon_size) CHECK(0, "an icon outside its file");
            }
        } else refused++;
        free(exact);
    }
    CHECK(refused > 1000 && opened > 100, "random damage was tried both ways (%d refused, %d harmless)", refused, opened);
}

int main(void) {
    roots[0] = key_of(ROOT, "root-1");
    roots[1] = key_of(ROOT2, "root-2");
    test_keys();
    write_list();
    CHECK(open_keys(&trust) == NXCAT_OK, "key list for the catalogue");
    test_catalogue();
    test_catalogue_signer();
    test_catalogue_rules();
    test_text();
    test_random();
    CHECK(!strcmp(nxcat_strerror((nxcat_status_t)99), "unknown error"), "unknown status");
    printf("[NXCAT] %d checks, %d failures\nRESULT: %s\n", checks, failures, failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
