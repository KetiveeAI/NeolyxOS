/*
 * Host test: .nlc settings files (desktop/lib/nxconfig.c).
 *
 * Covers the parser on hostile input, the serializer round trip, shared
 * handles per path, and load/save through an in-memory platform
 * (nxsec_platform.h) where reads and writes can be made to fail.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "nxconfig.h"
#include "nxsec_platform.h"

static int g_checks, g_failed;

#define CHECK(cond) do {                                                      \
    g_checks++;                                                               \
    if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

/* ---- in-memory files ---- */

#define FILES 4
static struct { char path[64]; char *data; size_t len; int used; } g_fs[FILES];
static int g_read_fail, g_write_fail, g_writes;

static int fs_find(const char *path) {
    for (int i = 0; i < FILES; i++) if (g_fs[i].used && strcmp(g_fs[i].path, path) == 0) return i;
    return -1;
}

static void fs_put(const char *path, const char *data, size_t len) {
    int i = fs_find(path);
    if (i < 0) for (i = 0; i < FILES && g_fs[i].used; i++) {}
    if (i >= FILES) abort();
    free(g_fs[i].data);
    g_fs[i].used = 1;
    snprintf(g_fs[i].path, sizeof(g_fs[i].path), "%s", path);
    g_fs[i].data = malloc(len + 1);
    memcpy(g_fs[i].data, data, len);
    g_fs[i].data[len] = '\0';
    g_fs[i].len = len;
}

int nxsec_file_read(const char *path, void *buf, size_t cap, size_t *len) {
    *len = 0;
    if (g_read_fail) return NXSEC_IO_ERROR;
    int i = fs_find(path);
    if (i < 0) return NXSEC_IO_NOT_FOUND;
    if (g_fs[i].len > cap) return NXSEC_IO_TOO_LARGE;
    memcpy(buf, g_fs[i].data, g_fs[i].len);
    *len = g_fs[i].len;
    return NXSEC_IO_OK;
}

int nxsec_file_write(const char *path, const void *buf, size_t len) {
    g_writes++;
    if (g_write_fail) return NXSEC_IO_ERROR;
    fs_put(path, buf, len);
    return NXSEC_IO_OK;
}

void nxsec_log(const char *line) { (void)line; }
uint64_t nxsec_uptime_ms(void) { return 0; }

/* A scratch config that is not in the shared pool. */
static nxc_config_t g_scratch;
static nxc_config_t *scratch(void) {
    memset(&g_scratch, 0, sizeof(g_scratch));
    return &g_scratch;
}

static void test_parse(void) {
    nxc_config_t *c = scratch();
    const char *text =
        "# comment\n"
        "; another\n"
        "\n"
        "[desktop]\n"
        "theme = light\n"
        "  accent_color=0xFF112233  \r\n"
        "wallpaper = /System/Wallpapers/Night Sky.png\n"
        "[dock]\n"
        "icon_size = 64\n"
        "pinned = Path,Notes,Calculator\n"
        "empty =\n"
        "[users]\n"
        "full_name = Ana\xc3\xafs\n";
    CHECK(nxc_config_parse(c, text, strlen(text)) == 0);
    CHECK(strcmp(nxc_get_string(c, "desktop", "theme", "x"), "light") == 0);
    CHECK(nxc_get_color(c, "desktop", "accent_color", 0) == 0xFF112233u);
    CHECK(strcmp(nxc_get_string(c, "desktop", "wallpaper", ""), "/System/Wallpapers/Night Sky.png") == 0);
    CHECK(nxc_get_int(c, "dock", "icon_size", 0) == 64);
    CHECK(strcmp(nxc_get_string(c, "dock", "empty", "x"), "") == 0);
    CHECK(strcmp(nxc_get_string(c, "users", "full_name", ""), "Ana\xc3\xafs") == 0);
    CHECK(strcmp(nxc_get_string(c, "nope", "theme", "def"), "def") == 0);
    CHECK(nxc_get_bool(c, "dock", "missing", 1) == 1);

    /* malformed lines are skipped and counted; the rest still loads */
    c = scratch();
    const char *bad =
        "orphan = 1\n"                     /* no section yet */
        "[ok]\n"
        "good = yes\n"
        "no equals sign\n"
        "bad key = 1\n"
        "= novalue\n"
        "ctl = a\x01" "b\n"
        "[bad section]\n"
        "under_bad = 1\n"                  /* skipped: its section was rejected */
        "[]\n"
        "[ok2]\n"
        "also_good = 2\n";
    CHECK(nxc_config_parse(c, bad, strlen(bad)) == 8);
    CHECK(nxc_get_bool(c, "ok", "good", 0) == 1);
    CHECK(nxc_get_int(c, "ok2", "also_good", 0) == 2);
    CHECK(strcmp(nxc_get_string(c, "bad section", "under_bad", "none"), "none") == 0);

    /* long line, long key, long value */
    c = scratch();
    static char big[4096];
    int n = snprintf(big, sizeof(big), "[s]\nk = ");
    while (n < NXC_MAX_LINE_LEN + 20) big[n++] = 'v';
    big[n++] = '\n';
    n += snprintf(big + n, sizeof(big) - (size_t)n, "kk = ");
    for (int i = 0; i < NXC_MAX_VALUE_LEN; i++) big[n++] = 'w';
    big[n++] = '\n';
    for (int i = 0; i < NXC_MAX_KEY_LEN; i++) big[n++] = 'k';
    n += snprintf(big + n, sizeof(big) - (size_t)n, " = 1\nfine = 1\n");
    CHECK(nxc_config_parse(c, big, (size_t)n) == 3);
    CHECK(nxc_get_int(c, "s", "fine", 0) == 1);

    /* no trailing newline; NUL inside the text is a bad line */
    c = scratch();
    const char nul[] = "[a]\nx = 1\ny = 2\0zz\nz = 3";
    CHECK(nxc_config_parse(c, nul, sizeof(nul) - 1) == 1);
    CHECK(nxc_get_int(c, "a", "x", 0) == 1 && nxc_get_int(c, "a", "z", 0) == 3);
    CHECK(nxc_config_parse(NULL, "x", 1) == -1);
    CHECK(nxc_config_parse(c, NULL, 3) == -1);
    CHECK(nxc_config_parse(c, NULL, 0) == 0);
}

static void test_setters(void) {
    nxc_config_t *c = scratch();
    CHECK(nxc_set_string(c, "s", "k", "v") == 0);
    CHECK(nxc_set_string(c, "s", "k", "line\nbreak") == -1);
    CHECK(nxc_set_string(c, "s", "k", "tab\there") == -1);
    CHECK(nxc_set_string(c, "s", "bad key", "v") == -1);
    CHECK(nxc_set_string(c, "s]", "k", "v") == -1);
    CHECK(nxc_set_string(c, "", "k", "v") == -1);
    CHECK(nxc_set_string(c, "s", "k=1", "v") == -1);
    CHECK(nxc_set_string(c, NULL, "k", "v") == -1);
    CHECK(nxc_set_string(c, "s", "k", NULL) == -1);
    CHECK(nxc_set_string(NULL, "s", "k", "v") == -1);
    char longv[NXC_MAX_VALUE_LEN + 1];
    memset(longv, 'a', sizeof(longv) - 1);
    longv[sizeof(longv) - 1] = '\0';
    CHECK(nxc_set_string(c, "s", "k", longv) == -1);
    longv[NXC_MAX_VALUE_LEN - 1] = '\0';
    CHECK(nxc_set_string(c, "s", "k", longv) == 0);
    CHECK(strcmp(nxc_get_string(c, "s", "k", ""), "v") != 0);   /* replaced */
    CHECK(nxc_set_int(c, "s", "neg", -1234) == 0 && nxc_get_int(c, "s", "neg", 0) == -1234);
    CHECK(nxc_set_int(c, "s", "zero", 0) == 0 && nxc_get_int(c, "s", "zero", 9) == 0);
    CHECK(nxc_set_color(c, "s", "col", 0xDEADBEEFu) == 0 && nxc_get_color(c, "s", "col", 0) == 0xDEADBEEFu);
    CHECK(nxc_set_bool(c, "s", "b", 1) == 0 && nxc_get_bool(c, "s", "b", 0) == 1);
    /* key table full */
    c = scratch();
    int ok = 0;
    for (int i = 0; i < NXC_MAX_KEYS + 3; i++) {
        char k[16];
        snprintf(k, sizeof(k), "k%d", i);
        if (nxc_set_int(c, "full", k, i) == 0) ok++;
    }
    CHECK(ok == NXC_MAX_KEYS);
}

static void test_roundtrip(void) {
    nxc_config_t *c = scratch();
    CHECK(nxc_set_string(c, "desktop", "wallpaper", "/a b/c.png") == 0);
    CHECK(nxc_set_int(c, "dock", "icon_size", 72) == 0);
    CHECK(nxc_set_string(c, "users", "full_name", "Zo\xc3\xab") == 0);
    CHECK(nxc_set_string(c, "x", "empty", "") == 0);
    static char out[NXC_MAX_FILE_BYTES];
    size_t len = 0;
    CHECK(nxc_config_serialize(c, out, sizeof(out), &len) == 0);
    CHECK(len == strlen(out));
    nxc_config_t copy;
    memset(&copy, 0, sizeof(copy));
    CHECK(nxc_config_parse(&copy, out, len) == 0);
    CHECK(strcmp(nxc_get_string(&copy, "desktop", "wallpaper", ""), "/a b/c.png") == 0);
    CHECK(nxc_get_int(&copy, "dock", "icon_size", 0) == 72);
    CHECK(strcmp(nxc_get_string(&copy, "users", "full_name", ""), "Zo\xc3\xab") == 0);
    CHECK(strcmp(nxc_get_string(&copy, "x", "empty", "def"), "") == 0);
    /* too small a buffer */
    char tiny[32];
    CHECK(nxc_config_serialize(c, tiny, sizeof(tiny), &len) == -1);
    CHECK(nxc_config_serialize(NULL, out, sizeof(out), &len) == -1);
}

/* Values keep no surrounding spaces, so what is set is what loads back. */
static void test_trim_symmetry(void) {
    nxc_config_t *c = scratch();
    CHECK(nxc_set_string(c, "account", "full_name", "  Jane Doe ") == 0);
    CHECK(strcmp(nxc_get_string(c, "account", "full_name", ""), "Jane Doe") == 0);
    CHECK(nxc_set_string(c, "account", "blank", "   ") == 0);
    CHECK(strcmp(nxc_get_string(c, "account", "blank", "x"), "") == 0);
    CHECK(nxc_set_string(c, "account", "tab", "a\tb") == -1);
    static char text[4096];
    size_t len = 0;
    CHECK(nxc_config_serialize(c, text, sizeof(text), &len) == 0);
    nxc_config_t *d = scratch();
    CHECK(nxc_config_parse(d, text, len) == 0);
    CHECK(strcmp(nxc_get_string(d, "account", "full_name", ""), "Jane Doe") == 0);
    CHECK(strcmp(nxc_get_string(d, "account", "blank", "x"), "") == 0);
}

static void test_load_save(void) {
    /* first load: no file, defaults */
    nxc_config_t *a = nxc_config_load("/System/Config/user_defaults.nlc");
    CHECK(a != NULL);
    CHECK(!a->loaded_from_disk);
    CHECK(strcmp(nxc_get_string(a, "desktop", "theme", ""), "dark") == 0);
    /* shared handle for the same path */
    CHECK(nxc_config_load("/System/Config/user_defaults.nlc") == a);
    CHECK(nxc_config_load("/System/Config/user_defaults.nlc") == a);
    /* save writes a file that loads back */
    CHECK(nxc_set_int(a, "dock", "icon_size", 56) == 0);
    CHECK(nxc_config_save(a) == 0);
    CHECK(a->modified == 0 && a->loaded_from_disk == 1);
    int i = fs_find("/System/Config/user_defaults.nlc");
    CHECK(i >= 0 && strstr(g_fs[i].data, "icon_size = 56\n") != NULL);

    /* a second file is a different handle and reads what is on disk */
    fs_put("/System/Config/system.nlc", "[setup]\ncompleted = true\n", 26);
    nxc_config_t *b = nxc_config_load("/System/Config/system.nlc");
    CHECK(b != NULL && b != a && b->loaded_from_disk);
    CHECK(nxc_get_bool(b, "setup", "completed", 0) == 1);
    /* defaults stay underneath values from the file */
    CHECK(strcmp(nxc_get_string(b, "window", "animation_speed", ""), "normal") == 0);

    /* save failure keeps modified set and reports it */
    g_write_fail = 1;
    CHECK(nxc_set_bool(b, "setup", "completed", 0) == 0);
    CHECK(nxc_config_save(b) == -1);
    CHECK(b->modified == 1);
    g_write_fail = 0;

    /* unreadable / oversized files fall back to defaults */
    g_read_fail = 1;
    nxc_config_t *c = nxc_config_load("/x/broken.nlc");
    g_read_fail = 0;
    CHECK(c != NULL && !c->loaded_from_disk && c->save_blocked);
    /* a file that exists but could not be read is never replaced by defaults */
    int writes_before = g_writes;
    CHECK(nxc_set_string(c, "desktop", "theme", "light") == 0);
    CHECK(nxc_config_save(c) == -1);
    CHECK(g_writes == writes_before);
    static char huge[NXC_MAX_FILE_BYTES + 100];
    memset(huge, '#', sizeof(huge));
    fs_put("/x/huge.nlc", huge, sizeof(huge));
    nxc_config_t *d = nxc_config_load("/x/huge.nlc");
    CHECK(d != NULL && !d->loaded_from_disk && d->save_blocked);
    CHECK(nxc_config_save(d) == -1);
    CHECK(fs_find("/x/huge.nlc") >= 0 && g_fs[fs_find("/x/huge.nlc")].len == sizeof(huge));
    /* pool is full now; a fifth file is refused, known ones still resolve */
    CHECK(nxc_config_load("/x/fifth.nlc") == NULL);
    CHECK(nxc_config_load("/System/Config/system.nlc") == b);
    CHECK(nxc_config_load(NULL) == NULL);
    CHECK(nxc_config_load("") == NULL);
    CHECK(nxc_config_save(NULL) == -1);
}

int main(void) {
    printf("[nxconfig_test] .nlc settings files\n");
    test_parse();
    test_setters();
    test_roundtrip();
    test_trim_symmetry();
    test_load_save();
    printf("nxconfig_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
