/*
 * Host test for the System Settings service's checks
 * (desktop/shell/settings_check.c): who may read and change settings,
 * malformed messages, value ranges and which settings are protected.
 * Run by scripts/run_host_tests.sh (also under ASan/UBSan).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "../../desktop/shell/settings_check.h"

static int g_checks, g_failed;
#define CHECK(cond) do {                                                      \
        g_checks++;                                                           \
        if (!(cond)) { g_failed++; printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
    } while (0)

/* ---- who ---- */

static settings_who_t user(void) {
    settings_who_t w = { 1, 40, 40, 0, 1, 0, 10000, 9500 };
    return w;
}

static void test_who(void) {
    const char *why;
    settings_who_t w = user();
    CHECK(settings_check_sender(&w, &why) == 0 && why == NULL);
    CHECK(settings_check_change(&w, &why) == 0 && why == NULL);
    CHECK(settings_check_sender(NULL, &why) == -NXB_EPERM && why != NULL);
    CHECK(settings_check_change(NULL, NULL) == -NXB_EPERM);

    /* another program that got hold of the link */
    w = user(); w.sender_pid = 41;
    CHECK(settings_check_sender(&w, &why) == -NXB_EPERM && why != NULL);
    CHECK(settings_check_change(&w, NULL) == -NXB_EPERM);
    /* a process that is not the Settings the desktop started */
    w = user(); w.is_settings = 0;
    CHECK(settings_check_sender(&w, NULL) == -NXB_EPERM);
    CHECK(settings_check_change(&w, NULL) == -NXB_EPERM);
    /* PID 0 is never a sender */
    w = user(); w.link_pid = 0; w.sender_pid = 0;
    CHECK(settings_check_sender(&w, NULL) == -NXB_EPERM);

    /* reading stays allowed in all of these, changing does not */
    w = user(); w.locked = 1;
    CHECK(settings_check_sender(&w, NULL) == 0 && settings_check_change(&w, &why) == -NXB_EPERM && why);
    w = user(); w.focused = 0;
    CHECK(settings_check_sender(&w, NULL) == 0 && settings_check_change(&w, NULL) == -NXB_EPERM);
    w = user(); w.last_input_ms = 0;
    CHECK(settings_check_change(&w, NULL) == -NXB_EPERM);
    w.button_held = 1;                      /* held, but never sent to this window */
    CHECK(settings_check_change(&w, NULL) == -NXB_EPERM);
    w = user(); w.last_input_ms = w.now_ms - SETTINGS_INPUT_MS;
    CHECK(settings_check_change(&w, NULL) == 0);
    w.last_input_ms--;
    CHECK(settings_check_change(&w, NULL) == -NXB_EPERM);
    w.button_held = 1;                      /* a slider held for longer */
    CHECK(settings_check_change(&w, NULL) == 0);
    w = user(); w.last_input_ms = w.now_ms + 1;     /* the clock never runs back */
    CHECK(settings_check_change(&w, NULL) == -NXB_EPERM);
}

/* ---- messages ---- */

static uint8_t g_buf[NXB_MSG_MAX + 16];

static uint32_t mk(uint32_t type, const void *body, uint32_t n) {
    nxb_hdr_t h = { NXB_MAGIC, NXB_OP_MSG, 0, 7, (uint32_t)sizeof(nxb_msg_t) + n };
    nxb_msg_t m;
    memset(&m, 0, sizeof(m));
    m.type = type;
    memcpy(g_buf, &h, sizeof(h));
    memcpy(g_buf + sizeof(h), &m, sizeof(m));
    if (n) memcpy(g_buf + sizeof(h) + sizeof(m), body, n);
    return (uint32_t)(sizeof(h) + sizeof(m)) + n;
}

static nxb_hdr_t g_h;
static uint32_t g_type;
static const void *g_body;
static int g_changes;
static int check(uint32_t len) { return settings_check_message(g_buf, len, 0, &g_h, &g_type, &g_body, &g_changes); }
static int check_body(uint32_t type, const void *body, uint32_t n) { return check(mk(type, body, n)); }

static void test_framing(void) {
    settings_set_t s = { SET_SOUND_VOLUME, 40, 0, 0 };
    uint32_t n = mk(SETTINGS_REQ_SET, &s, sizeof(s));
    CHECK(check(n) == 0 && g_h.id == 7 && g_type == SETTINGS_REQ_SET && g_changes == 1 && g_body != NULL);
    CHECK(memcmp(g_body, &s, sizeof(s)) == 0);

    CHECK(settings_check_message(NULL, n, 0, &g_h, &g_type, &g_body, &g_changes) == -NXB_EPROTO);
    CHECK(settings_check_message(g_buf, n, 0, NULL, &g_type, &g_body, &g_changes) == -NXB_EPROTO);
    CHECK(settings_check_message(g_buf, n, 0, &g_h, NULL, &g_body, &g_changes) == -NXB_EPROTO);
    CHECK(settings_check_message(g_buf, n, 0, &g_h, &g_type, NULL, &g_changes) == -NXB_EPROTO);
    CHECK(settings_check_message(g_buf, n, 0, &g_h, &g_type, &g_body, NULL) == -NXB_EPROTO);
    CHECK(settings_check_message(g_buf, n, 1, &g_h, &g_type, &g_body, &g_changes) == -NXB_EPROTO);
    for (uint32_t i = 0; i < n; i++) CHECK(check(i) == -NXB_EPROTO);    /* every truncation */
    CHECK(check(n + 1) == -NXB_EPROTO);
    CHECK(check(NXB_MSG_MAX + 1) == -NXB_EPROTO);

    nxb_hdr_t good, h;
    memcpy(&good, g_buf, sizeof(good));
#define BAD(field, value) do { h = good; h.field = (value); memcpy(g_buf, &h, sizeof(h)); \
        CHECK(check(n) == -NXB_EPROTO); memcpy(g_buf, &good, sizeof(good)); } while (0)
    BAD(magic, 0);
    BAD(op, NXB_OP_MSG + 1);
    BAD(flags, NXB_F_REPLY);
    BAD(flags, NXB_F_ONEWAY);
    BAD(id, 0);
    BAD(len, good.len - 1);
    BAD(len, 0xFFFFFFFFu);
#undef BAD
    CHECK(check(n) == 0);
    nxb_msg_t m;
    memcpy(&m, g_buf + sizeof(h), sizeof(m));
    m.reserved = 1;
    memcpy(g_buf + sizeof(h), &m, sizeof(m));
    CHECK(check(n) == -NXB_EPROTO);

    /* a sound message with an unknown type or a wrong size is answered */
    uint8_t big[512] = { 0 };
    CHECK(check_body(0, big, 8) == -NXB_EINVAL && g_h.id == 7);
    CHECK(check_body(8, big, 8) == -NXB_EINVAL);
    CHECK(check_body(SETTINGS_MSG_SHOW, big, sizeof(settings_show_t)) == -NXB_EINVAL);
    static const uint32_t size[] = { 0, sizeof(settings_state_req_t), sizeof(settings_set_t), sizeof(settings_action_t),
                                     sizeof(settings_page_t), sizeof(settings_page_t), sizeof(settings_perm_t),
                                     sizeof(settings_perm_t) };
    for (uint32_t t = 1; t <= 7; t++) {
        CHECK(check_body(t, big, size[t] - 1) == -NXB_EINVAL && g_body == NULL && !g_changes);
        CHECK(check_body(t, big, size[t] + 1) == -NXB_EINVAL);
        CHECK(check_body(t, big, 0) == -NXB_EINVAL);
    }
}

static void test_bodies(void) {
    settings_state_req_t st = { SETTINGS_PROTO_VERSION, 0 };
    CHECK(check_body(SETTINGS_REQ_STATE, &st, sizeof(st)) == 0 && !g_changes);
    st.version++;
    CHECK(check_body(SETTINGS_REQ_STATE, &st, sizeof(st)) == -NXB_EINVAL);
    st.version--; st.reserved = 1;
    CHECK(check_body(SETTINGS_REQ_STATE, &st, sizeof(st)) == -NXB_EINVAL);

    settings_page_t pg = { 0, 0 };
    CHECK(check_body(SETTINGS_REQ_APPS, &pg, sizeof(pg)) == 0 && !g_changes);
    CHECK(check_body(SETTINGS_REQ_REFUSALS, &pg, sizeof(pg)) == 0 && !g_changes);
    pg.first = 0xFFFFFFFFu;                 /* must not become a negative index */
    CHECK(check_body(SETTINGS_REQ_APPS, &pg, sizeof(pg)) == -NXB_EINVAL);

    for (uint32_t a = 0; a <= SETTINGS_ACT_END; a++) {
        settings_action_t act = { a, 0 };
        int ok = a >= 1 && a < SETTINGS_ACT_END;
        CHECK((check_body(SETTINGS_REQ_ACTION, &act, sizeof(act)) == 0) == ok && g_changes);
        act.reserved = 1;
        CHECK(check_body(SETTINGS_REQ_ACTION, &act, sizeof(act)) == -NXB_EINVAL);
    }

    settings_perm_t p;
    memset(&p, 0, sizeof(p));
    CHECK(check_body(SETTINGS_REQ_PERM_SET, &p, sizeof(p)) == -NXB_EINVAL);     /* no app */
    strcpy(p.app_id, "com.example.app");
    p.perm = SETTINGS_PERMS - 1; p.state = 2;
    CHECK(check_body(SETTINGS_REQ_PERM_SET, &p, sizeof(p)) == 0 && g_changes);
    CHECK(check_body(SETTINGS_REQ_PERM_RESET, &p, sizeof(p)) == -NXB_EINVAL);
    p.perm = SETTINGS_PERMS;
    CHECK(check_body(SETTINGS_REQ_PERM_SET, &p, sizeof(p)) == -NXB_EINVAL);
    p.perm = 0; p.state = 3;
    CHECK(check_body(SETTINGS_REQ_PERM_SET, &p, sizeof(p)) == -NXB_EINVAL);
    p.state = 0;
    CHECK(check_body(SETTINGS_REQ_PERM_RESET, &p, sizeof(p)) == 0 && g_changes);
    p.app_id[60] = 'x';                     /* bytes after the NUL */
    CHECK(check_body(SETTINGS_REQ_PERM_SET, &p, sizeof(p)) == -NXB_EINVAL);
    memset(p.app_id, 'a', sizeof(p.app_id));    /* no NUL */
    CHECK(check_body(SETTINGS_REQ_PERM_SET, &p, sizeof(p)) == -NXB_EINVAL);
    memset(p.app_id, 0, sizeof(p.app_id));
    strcpy(p.app_id, "a\nb");
    CHECK(check_body(SETTINGS_REQ_PERM_SET, &p, sizeof(p)) == -NXB_EINVAL);
}

/* ---- the settings ---- */

static void test_table(void) {
    CHECK(settings_def(SET_COUNT) == NULL && settings_def(0xFFFFFFFFu) == NULL);
    CHECK(settings_find(NULL, "x") == -1 && settings_find("x", NULL) == -1);
    CHECK(settings_find("sound", "volum") == -1 && settings_find("sound", "volumes") == -1);
    for (uint32_t i = 0; i < SET_COUNT; i++) {
        const settings_def_t *d = settings_def(i);
        CHECK(d && d->section && d->key && d->min < d->max && d->def >= d->min && d->def <= d->max);
        CHECK(settings_find(d->section, d->key) == (int)i);     /* no duplicates */
        CHECK((d->kind == SETTINGS_CHOICE) == (d->choices != NULL));
        for (int32_t c = 0; d->choices && c <= d->max; c++) CHECK(d->choices[c] && d->choices[c][0]);

        settings_set_t s = { i, d->min, 0, 0 };
        CHECK(settings_check_set(&s) == 0);
        s.value = d->max;
        CHECK(settings_check_set(&s) == 0);
        s.value = d->max + 1;
        CHECK(settings_check_set(&s) == -NXB_EINVAL);
        s.value = d->min - 1;
        CHECK(settings_check_set(&s) == -NXB_EINVAL);
        s.value = INT32_MIN;
        CHECK(settings_check_set(&s) == -NXB_EINVAL);
        s.value = d->def; s.flags = SETTINGS_SET_PREVIEW;
        CHECK((settings_check_set(&s) == 0) == ((d->flags & SETTINGS_F_PREVIEW) != 0));
        s.flags = 2;
        CHECK(settings_check_set(&s) == -NXB_EINVAL);
        s.flags = 0; s.reserved = 1;
        CHECK(settings_check_set(&s) == -NXB_EINVAL);

        /* everything that guards the computer is marked */
        int guards = !strcmp(d->section, "security") || !strcmp(d->section, "passwords") ||
                     !strcmp(d->key, "auto_login") || !strcmp(d->key, "password_hints");
        s.reserved = 0;
        CHECK(settings_is_protected(SETTINGS_REQ_SET, &s) == guards);
    }
    settings_set_t s = { SET_COUNT, 0, 0, 0 };
    CHECK(settings_check_set(&s) == -NXB_EINVAL && settings_check_set(NULL) == -NXB_EINVAL);
    CHECK(settings_is_protected(SETTINGS_REQ_SET, &s) == 1);
    CHECK(settings_is_protected(SETTINGS_REQ_SET, NULL) == 1);
    CHECK(settings_is_protected(SETTINGS_REQ_PERM_SET, &s) == 1);
    CHECK(settings_is_protected(SETTINGS_REQ_PERM_RESET, &s) == 1);
    settings_action_t a = { SETTINGS_ACT_NOTIFY_TEST, 0 };
    CHECK(settings_is_protected(SETTINGS_REQ_ACTION, &a) == 0);
    a.action = SETTINGS_ACT_CLEAR_REFUSALS;
    CHECK(settings_is_protected(SETTINGS_REQ_ACTION, &a) == 1);
}

static void test_pane(void) {
    CHECK(settings_pane_valid("network") && settings_pane_valid("a-1"));
    CHECK(!settings_pane_valid(NULL) && !settings_pane_valid("") && !settings_pane_valid("Network"));
    CHECK(!settings_pane_valid("a b") && !settings_pane_valid("../x") && !settings_pane_valid("a\n"));
    char s[40];
    memset(s, 'a', sizeof(s));
    s[31] = '\0';
    CHECK(settings_pane_valid(s));
    s[31] = 'a'; s[32] = '\0';
    CHECK(!settings_pane_valid(s));
}

/* Random bytes and damaged messages: no crash, no out-of-bounds read, and
 * whatever is accepted satisfies the range rules. */
static void test_fuzz(void) {
    srand(1);
    for (int i = 0; i < 200000; i++) {
        settings_set_t s = { (uint32_t)rand() % (SET_COUNT + 2), rand() % 260 - 30, (uint32_t)rand() % 3, 0 };
        uint32_t n = mk((uint32_t)rand() % 9, &s, sizeof(s));
        for (int k = rand() % 3; k > 0; k--) g_buf[(uint32_t)rand() % n] = (uint8_t)rand();
        uint8_t *exact = malloc(n);         /* ASan sees reads past the end */
        if (!exact) { CHECK(!"malloc"); return; }
        memcpy(exact, g_buf, n);
        int r = settings_check_message(exact, n, 0, &g_h, &g_type, &g_body, &g_changes);
        if (r == 0 && g_type == SETTINGS_REQ_SET) {
            memcpy(&s, g_body, sizeof(s));
            const settings_def_t *d = settings_def(s.id);
            if (!d || s.value < d->min || s.value > d->max) CHECK(!"accepted a bad value");
        }
        free(exact);
    }
    g_checks++;
}

int main(void) {
    test_who();
    test_framing();
    test_bodies();
    test_table();
    test_pane();
    test_fuzz();
    printf("settings_check_test: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
