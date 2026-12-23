/*
 * Host test for the NXBus broker's pure checks (desktop/shell/nxbus/nxbus_check.c):
 * framing, text fields, namespaces, the rate limit, routing tables and the
 * default policy. Run by scripts/run_host_tests.sh (also under ASan/UBSan).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../../desktop/shell/nxbus/nxbus_check.h"

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

/* ---- framing ---- */

static uint32_t mk(uint8_t *buf, uint16_t op, uint16_t flags, uint32_t id, uint32_t len) {
    nxb_hdr_t h = { NXB_MAGIC, op, flags, id, len };
    memcpy(buf, &h, sizeof(h));
    memset(buf + sizeof(h), 0, len);
    return (uint32_t)sizeof(h) + len;
}

static void test_frame(void) {
    uint8_t b[NXB_MSG_MAX];
    nxb_hdr_t out;
    uint32_t n = mk(b, NXB_OP_HELLO, 0, 1, sizeof(nxb_hello_t));
    CHECK(nxb_check_frame(b, n, 0, 0, &out) == NXB_FRAME_OK);
    CHECK(out.op == NXB_OP_HELLO && out.id == 1);
    CHECK(nxb_check_frame(b, n, 0, 1, NULL) == NXB_V_HELLO_TWICE);
    CHECK(nxb_check_frame(b, 10, 0, 0, NULL) == NXB_V_SHORT);
    CHECK(nxb_check_frame(NULL, 0, 0, 0, NULL) == NXB_V_SHORT);
    CHECK(nxb_check_frame(b, n - 1, 0, 0, NULL) == NXB_V_LEN);
    CHECK(nxb_check_frame(b, n, 1, 0, NULL) == NXB_V_HANDLES);

    n = mk(b, NXB_OP_REGISTER, 0, 2, sizeof(nxb_name_req_t));
    CHECK(nxb_check_frame(b, n, 0, 0, NULL) == NXB_V_BEFORE_HELLO);
    CHECK(nxb_check_frame(b, n, 0, 1, NULL) == NXB_FRAME_OK);
    n = mk(b, NXB_OP_REGISTER, 0, 2, sizeof(nxb_name_req_t) - 1);
    CHECK(nxb_check_frame(b, n, 0, 1, NULL) == NXB_V_SIZE);
    n = mk(b, NXB_OP_REGISTER, 1, 2, sizeof(nxb_name_req_t));
    CHECK(nxb_check_frame(b, n, 0, 1, NULL) == NXB_V_FLAGS);
    n = mk(b, NXB_OP_REGISTER, 0, 0, sizeof(nxb_name_req_t));
    CHECK(nxb_check_frame(b, n, 0, 1, NULL) == NXB_V_ID);

    /* replies, events and link messages are not requests */
    static const uint16_t not_req[] = { NXB_OP_WELCOME, NXB_OP_OK, NXB_OP_ERROR, NXB_OP_FOUND,
                                        NXB_OP_CONNECTED, NXB_OP_INCOMING, NXB_OP_EVENT,
                                        NXB_OP_INTENT, NXB_OP_MSG, 0, 0x7FFF };
    for (unsigned i = 0; i < sizeof(not_req) / sizeof(not_req[0]); i++) {
        n = mk(b, not_req[i], 0, 3, 8);
        CHECK(nxb_check_frame(b, n, 0, 1, NULL) == NXB_V_OP);
    }

    /* PUBLISH carries data after its struct, up to NXB_EVENT_DATA_MAX */
    n = mk(b, NXB_OP_PUBLISH, 0, 4, sizeof(nxb_publish_t) + 10);
    nxb_publish_t pub;
    memset(&pub, 0, sizeof(pub));
    pub.data_len = 10;
    memcpy(b + sizeof(nxb_hdr_t), &pub, sizeof(pub));
    CHECK(nxb_check_frame(b, n, 0, 1, NULL) == NXB_FRAME_OK);
    pub.data_len = 11;
    memcpy(b + sizeof(nxb_hdr_t), &pub, sizeof(pub));
    CHECK(nxb_check_frame(b, n, 0, 1, NULL) == NXB_V_SIZE);

    uint32_t bad = NXB_MAGIC ^ 1;
    n = mk(b, NXB_OP_HELLO, 0, 1, sizeof(nxb_hello_t));
    memcpy(b, &bad, 4);
    CHECK(nxb_check_frame(b, n, 0, 0, NULL) == NXB_V_MAGIC);

    for (int v = 0; v <= NXB_V_COUNT + 3; v++) CHECK(nxb_violation_str(v) != NULL);
    CHECK(nxb_violation_str(-1) != NULL);
}

/* ---- text fields ---- */

static int name_ok(const char *s, int wild) {
    char in[NXB_NAME_MAX], out[NXB_NAME_MAX];
    memset(in, 0, sizeof(in));
    strncpy(in, s, sizeof(in) - 1);
    return nxb_name_check(in, out, wild) == 0;
}

static void test_names(void) {
    CHECK(name_ok("user.notes", 0));
    CHECK(name_ok("app.calculator.result", 0));
    CHECK(name_ok("sys.media.now-playing", 0));
    CHECK(name_ok("a.b.c.d.e.f.g.h", 0));
    CHECK(!name_ok("a.b.c.d.e.f.g.h.i", 0));      /* 9 segments */
    CHECK(!name_ok("notes", 0));                  /* one segment */
    CHECK(!name_ok("", 0));
    CHECK(!name_ok("User.notes", 0));             /* upper case */
    CHECK(!name_ok("user..notes", 0));
    CHECK(!name_ok(".user.notes", 0));
    CHECK(!name_ok("user.notes.", 0));
    CHECK(!name_ok("user.no tes", 0));
    CHECK(!name_ok("user.notes.*", 0));
    CHECK(name_ok("user.notes.*", 1));
    CHECK(!name_ok("user.*.x", 1));
    CHECK(!name_ok("*", 1));

    /* no NUL inside the field: refused */
    char full[NXB_NAME_MAX], out[NXB_NAME_MAX];
    memset(full, 'a', sizeof(full));
    full[1] = '.';
    CHECK(nxb_name_check(full, out, 0) == -NXB_EINVAL);
    /* out is zero-filled after the name */
    char in[NXB_NAME_MAX];
    memset(in, 0, sizeof(in));
    strcpy(in, "user.x");
    memset(out, 0x55, sizeof(out));
    CHECK(nxb_name_check(in, out, 0) == 0);
    int zero = 1;
    for (size_t i = 6; i < sizeof(out); i++) if (out[i] != 0) zero = 0;
    CHECK(zero);
    CHECK(nxb_name_check(NULL, out, 0) == -NXB_EINVAL);
    CHECK(nxb_name_check(in, NULL, 0) == -NXB_EINVAL);

    char v[NXB_VERB_MAX], vo[NXB_VERB_MAX];
    memset(v, 0, sizeof(v)); strcpy(v, "open");
    CHECK(nxb_verb_check(v, vo) == 0);
    memset(v, 0, sizeof(v)); strcpy(v, "Open");
    CHECK(nxb_verb_check(v, vo) == -NXB_EINVAL);
    memset(v, 0, sizeof(v));
    CHECK(nxb_verb_check(v, vo) == -NXB_EINVAL);

    char p[NXB_PATTERN_MAX], po[NXB_PATTERN_MAX];
    const char *good_p[] = { "*", ".txt", ".tar-gz", "text/plain", "image/svg+xml" };
    const char *bad_p[]  = { "", ".", "txt", ".TXT", "text/", "/plain", "a/b/c", "**" };
    for (unsigned i = 0; i < 5; i++) { memset(p, 0, sizeof(p)); strcpy(p, good_p[i]); CHECK(nxb_pattern_check(p, po) == 0); }
    for (unsigned i = 0; i < 8; i++) {
        memset(p, 0, sizeof(p)); strcpy(p, bad_p[i]);
        int r = nxb_pattern_check(p, po);
        CHECK(r == -NXB_EINVAL);
        if (r != -NXB_EINVAL) printf("    pattern accepted: \"%s\"\n", bad_p[i]);
    }
    memset(p, 0, sizeof(p));
    CHECK(nxb_mime_check(p, po) == 0);            /* empty hint is allowed */
    strcpy(p, "text/plain");
    CHECK(nxb_mime_check(p, po) == 0);
    memset(p, 0, sizeof(p)); strcpy(p, ".txt");
    CHECK(nxb_mime_check(p, po) == -NXB_EINVAL);

    char path[NXB_PATH_MAX], pout[NXB_PATH_MAX];
    const char *good_path[] = { "/", "/Users/me/a.txt", "/Users/me/", "/a/b c/\xc3\xa9t\xc3\xa9.md" };
    const char *bad_path[]  = { "", "a.txt", "/a/../b", "/a/./b", "//a", "/a\\b", "/a\x01", "/\xff" };
    for (unsigned i = 0; i < 4; i++) { memset(path, 0, sizeof(path)); strcpy(path, good_path[i]); CHECK(nxb_path_check(path, pout) == 0); }
    for (unsigned i = 0; i < 8; i++) {
        memset(path, 0, sizeof(path)); strcpy(path, bad_path[i]);
        int r = nxb_path_check(path, pout);
        CHECK(r == -NXB_EINVAL);
        if (r != -NXB_EINVAL) printf("    path accepted: \"%s\"\n", bad_path[i]);
    }

    char ext[NXB_PATTERN_MAX];
    nxb_path_ext("/a/b/Report.TXT", ext);   CHECK(strcmp(ext, ".txt") == 0);
    nxb_path_ext("/a/b.dir/file", ext);     CHECK(strcmp(ext, "") == 0);
    nxb_path_ext("/a/archive.tar.gz", ext); CHECK(strcmp(ext, ".gz") == 0);
    nxb_path_ext("/a/x.abcdefghijklmnopq", ext); CHECK(strcmp(ext, "") == 0);
    nxb_path_ext(NULL, ext);                CHECK(ext[0] == '\0');
}

static void test_namespaces(void) {
    CHECK(nxb_name_space("sys.media") == NXB_NS_SYS);
    CHECK(nxb_name_space("app.calc.x") == NXB_NS_APP);
    CHECK(nxb_name_space("user.notes") == NXB_NS_USER);
    CHECK(nxb_name_space("other.x") == NXB_NS_OTHER);
    CHECK(nxb_name_space("system.x") == NXB_NS_OTHER);
    CHECK(nxb_name_under("a.b", "a.b"));
    CHECK(nxb_name_under("a.b.c", "a.b"));
    CHECK(!nxb_name_under("a.bc", "a.b"));
    CHECK(!nxb_name_under("a", "a.b"));
    CHECK(!nxb_name_under(NULL, "a"));

    char an[NXB_APPID_MAX];
    CHECK(nxb_app_name("/apps/Calculator", an) == 0 && strcmp(an, "calculator") == 0);
    CHECK(nxb_app_name("/apps/My App", an) == -NXB_EINVAL);
    CHECK(nxb_app_name("", an) == -NXB_EINVAL);
    CHECK(nxb_app_name(NULL, an) == -NXB_EINVAL);
}

/* ---- rate limit ---- */

static void test_rate(void) {
    nxb_rate_t r;
    memset(&r, 0, sizeof(r));
    uint64_t t = 5000;
    for (int i = 0; i < NXB_RATE_BURST; i++) CHECK(nxb_rate_take(&r, t) == 1);
    CHECK(nxb_rate_take(&r, t) == 0);
    /* refilled at NXB_RATE_PER_SEC */
    t += 1000;
    int got = 0;
    while (nxb_rate_take(&r, t) == 1) got++;
    CHECK(got == NXB_RATE_PER_SEC);
    /* ignoring refusals closes the connection */
    int closed = 0;
    for (int i = 0; i < NXB_RATE_STRIKES + 2 && !closed; i++) if (nxb_rate_take(&r, t) == -1) closed = 1;
    CHECK(closed);
    /* a clock that goes back does not hand out tokens */
    memset(&r, 0, sizeof(r));
    for (int i = 0; i < NXB_RATE_BURST; i++) (void)nxb_rate_take(&r, 10000);
    CHECK(nxb_rate_take(&r, 1) == 0);
    CHECK(nxb_rate_take(NULL, 1) == 0);
}

/* ---- tables ---- */

static nxbus_peer_t peer(uint32_t pid, uint32_t flags, const char *id) {
    nxbus_peer_t p;
    memset(&p, 0, sizeof(p));
    p.pid = pid;
    p.flags = flags;
    if (id) strncpy(p.app_id, id, sizeof(p.app_id) - 1);
    return p;
}

static void test_tables(void) {
    static nxb_tables_t t;
    nxb_tables_init(&t);
    nxbus_peer_t a = peer(10, NXB_PEER_IDENTIFIED, "/apps/Calculator");
    CHECK(nxb_service_add(&t, 0, &a, "user.notes", NXB_SVC_PUBLIC) == 0);
    CHECK(nxb_service_add(&t, 1, &a, "user.notes", 0) == -NXB_EEXIST);
    CHECK(nxb_service_add(&t, NXB_CLIENTS_MAX, &a, "user.x", 0) == -NXB_EINVAL);
    CHECK(nxb_service_add(&t, -1, &a, "user.x", 0) == -NXB_EINVAL);
    CHECK(nxb_service_find(&t, "user.notes") != NULL);
    CHECK(nxb_service_find(&t, "user.none") == NULL);
    CHECK(nxb_service_add(&t, 0, &a, "user.notes.sync", 0) == 0);
    const nxb_service_t *o = nxb_topic_owner(&t, "user.notes.sync.done");
    CHECK(o && strcmp(o->name, "user.notes.sync") == 0);
    o = nxb_topic_owner(&t, "user.notes.changed");
    CHECK(o && strcmp(o->name, "user.notes") == 0);
    CHECK(nxb_topic_owner(&t, "user.other") == NULL);
    CHECK(nxb_service_remove(&t, 1, "user.notes") == -NXB_ENOENT);  /* not its owner */

    for (int i = 2; i < NXB_SERVICES_PER_CLIENT; i++) {
        char n[32];
        snprintf(n, sizeof(n), "user.s%d", i);
        CHECK(nxb_service_add(&t, 0, &a, n, 0) == 0);
    }
    CHECK(nxb_service_add(&t, 0, &a, "user.one-more", 0) == -NXB_EMFILE);

    CHECK(nxb_sub_match("user.notes", "user.notes"));
    CHECK(nxb_sub_match("user.notes.*", "user.notes"));
    CHECK(nxb_sub_match("user.notes.*", "user.notes.changed"));
    CHECK(!nxb_sub_match("user.notes.*", "user.notesx"));
    CHECK(!nxb_sub_match("user.notes", "user.notes.changed"));
    CHECK(nxb_sub_add(&t, 1, "user.notes.*") == 0);
    CHECK(nxb_sub_add(&t, 1, "user.notes.*") == -NXB_EEXIST);
    CHECK(nxb_sub_wants(&t, 1, "user.notes.changed"));
    CHECK(!nxb_sub_wants(&t, 2, "user.notes.changed"));

    int replaced = -1;
    CHECK(nxb_handler_add(&t, 3, 0, "open", ".txt", &replaced) == 0);
    CHECK(nxb_handler_add(&t, 4, 0, "open", ".txt", &replaced) == -NXB_EEXIST);
    CHECK(nxb_handler_add(&t, 4, 1, "open", ".txt", &replaced) == 1 && replaced == 3);
    CHECK(nxb_handler_add(&t, 5, 1, "open", "*", NULL) == 0);
    CHECK(nxb_handler_add(&t, 6, 1, "open", "text/markdown", NULL) == 0);
    const nxb_handler_t *h = nxb_handler_find(&t, "open", "/a/b.txt", "text/markdown");
    CHECK(h && h->client == 4);                    /* extension first */
    h = nxb_handler_find(&t, "open", "/a/b.md", "text/markdown");
    CHECK(h && h->client == 6);                    /* then the MIME hint */
    h = nxb_handler_find(&t, "open", "/a/b.md", NULL);
    CHECK(h && h->client == 5);                    /* then "*" */
    CHECK(nxb_handler_find(&t, "edit", "/a/b.txt", NULL) == NULL);

    int s = 0, u = 0, hd = 0;
    CHECK(nxb_tables_drop_client(&t, 0, &s, &u, &hd) == NXB_SERVICES_PER_CLIENT && s == NXB_SERVICES_PER_CLIENT);
    CHECK(nxb_service_find(&t, "user.notes") == NULL);
    CHECK(nxb_tables_drop_client(&t, 1, &s, &u, &hd) == 1 && u == 1);
    CHECK(nxb_tables_drop_client(&t, 99, NULL, NULL, NULL) <= 0);
}

/* ---- default policy ---- */

static void test_policy(void) {
    static nxb_tables_t t;
    nxb_tables_init(&t);
    nxbus_peer_t sys = peer(2, NXB_PEER_SYSTEM, "");
    nxbus_peer_t calc = peer(10, NXB_PEER_IDENTIFIED, "/apps/Calculator");
    nxbus_peer_t calc2 = peer(11, NXB_PEER_IDENTIFIED, "/apps/Calculator");
    nxbus_peer_t anon = peer(12, 0, "");

    CHECK(nxb_default_allow(&sys, NXB_OP_REGISTER, "sys.media", &t));
    CHECK(!nxb_default_allow(&calc, NXB_OP_REGISTER, "sys.media", &t));
    CHECK(nxb_default_allow(&calc, NXB_OP_REGISTER, "app.calculator.result", &t));
    CHECK(!nxb_default_allow(&calc, NXB_OP_REGISTER, "app.notes.x", &t));
    CHECK(!nxb_default_allow(&anon, NXB_OP_REGISTER, "app.calculator.x", &t));
    CHECK(nxb_default_allow(&anon, NXB_OP_REGISTER, "user.anything", &t));
    CHECK(!nxb_default_allow(&anon, NXB_OP_REGISTER, "other.thing", &t));

    CHECK(nxb_service_add(&t, 0, &calc, "app.calculator.private", 0) == 0);
    CHECK(nxb_service_add(&t, 1, &calc, "app.calculator.public", NXB_SVC_PUBLIC) == 0);
    CHECK(nxb_default_allow(&anon, NXB_OP_CONNECT, "app.calculator.public", &t));
    CHECK(!nxb_default_allow(&anon, NXB_OP_CONNECT, "app.calculator.private", &t));
    CHECK(nxb_default_allow(&calc2, NXB_OP_CONNECT, "app.calculator.private", &t));
    CHECK(!nxb_default_allow(&anon, NXB_OP_LOOKUP, "app.calculator.private", &t));

    CHECK(nxb_sys_app_ops("sys.media.player") & NXB_SYS_CONNECT);
    CHECK(!(nxb_sys_app_ops("sys.power") & NXB_SYS_CONNECT));
    CHECK(nxb_sys_app_ops("sys.secret") == 0);
    CHECK(nxb_default_allow(&anon, NXB_OP_SUBSCRIBE, "sys.power.*", &t));
    CHECK(!nxb_default_allow(&anon, NXB_OP_SUBSCRIBE, "sys.secret.*", &t));
    CHECK(!nxb_default_allow(&anon, NXB_OP_PUBLISH, "sys.power.low", &t));
    CHECK(nxb_default_allow(&anon, NXB_OP_HANDLE, "open", &t));
    static const char *const system_verbs[3] = { "install", "store-keys", "store-catalogue" };
    for (int i = 0; i < 3; i++) {
        nxbus_peer_t desk = { 0 };
        desk.flags = NXB_PEER_SYSTEM;
        CHECK(nxb_verb_is_system(system_verbs[i]) && nxb_verb_check(system_verbs[i], (char[NXB_VERB_MAX]){ 0 }) == 0);
        CHECK(!nxb_default_allow(&anon, NXB_OP_HANDLE, system_verbs[i], &t) && nxb_default_allow(&desk, NXB_OP_HANDLE, system_verbs[i], &t));
        CHECK(nxb_default_allow(&anon, NXB_OP_INVOKE, system_verbs[i], &t));
    }
    CHECK(!nxb_verb_is_system("store") && !nxb_verb_is_system("store-keysx") && !nxb_verb_is_system("") && !nxb_verb_is_system(NULL));
    CHECK(!nxb_default_allow(&anon, 0x7777, "x", &t));
    CHECK(!nxb_default_allow(NULL, NXB_OP_HANDLE, "open", &t));
    CHECK(!nxb_default_allow(&anon, NXB_OP_HANDLE, NULL, &t));

    const nxb_service_t *priv = nxb_service_find(&t, "app.calculator.private");
    const nxb_service_t *pub = nxb_service_find(&t, "app.calculator.public");
    CHECK(nxb_event_visible(NULL, &anon));
    CHECK(nxb_event_visible(pub, &anon));
    CHECK(!nxb_event_visible(priv, &anon));
    CHECK(nxb_event_visible(priv, &calc2));
    CHECK(nxb_event_visible(priv, &sys));
}

int main(void) {
    printf("[nxbus_check_test] NXBus broker checks\n");
    test_frame();
    test_names();
    test_namespaces();
    test_rate();
    test_tables();
    test_policy();
    printf("nxbus_check_test: %d checks, %d failed -> %s\n", g_checks, g_failed, g_failed ? "FAIL" : "PASS");
    printf("RESULT: %s\n", g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
