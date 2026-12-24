/*
 * Host unit test for the window protocol checks
 * (desktop/shell/nxserver/nxw_check.c).
 *
 * Covers every framing violation that must close a connection, the size,
 * buffer and title rules that give a recoverable ERROR, damage clipping, and
 * the protocol 1.1 shell-open path check and per-op minor version, and the
 * protocol 1.2 window list rules (caller, target, title cut), and the
 * protocol 1.3 cursor and clipboard messages.
 *
 * Build and run on the development machine:
 *   gcc -std=c11 -O1 -Wall -Wextra -o /tmp/nxw_check_test nxw_check_test.c
 *   /tmp/nxw_check_test
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>
#include <stdint.h>

#include "../../desktop/shell/nxserver/nxw_check.c"

static int g_fail, g_checks;

static void check(int ok, const char *what) {
    g_checks++;
    if (!ok) {
        printf("FAIL %s\n", what);
        g_fail = 1;
    }
}

static void hdr(void *m, uint16_t op, uint16_t len) {
    nxw_hdr_t *h = (nxw_hdr_t *)m;
    h->op = op;
    h->len = len;
    h->seq = 7;
}

int main(void) {
    uint8_t buf[1024];
    uint16_t op = 0;

    /* ---- Framing ---- */
    memset(buf, 0, sizeof(buf));
    hdr(buf, NXW_OP_HELLO, sizeof(nxw_hello_t));
    check(nxw_check_frame(buf, sizeof(nxw_hello_t), 0, 0, &op) == NXW_FRAME_OK && op == NXW_OP_HELLO,
          "HELLO first is accepted");
    check(nxw_check_frame(buf, 4, 0, 0, &op) == NXW_V_SHORT, "4 bytes: shorter than the header");
    check(nxw_check_frame(NULL, 0, 0, 0, &op) == NXW_V_SHORT, "no data: shorter than the header");
    check(nxw_check_frame(buf, sizeof(nxw_hello_t) + 8, 0, 0, &op) == NXW_V_LEN,
          "header length differs from the bytes received");
    hdr(buf, NXW_OP_HELLO, 1024);
    check(nxw_check_frame(buf, 1024, 0, 0, &op) == NXW_V_SIZE, "HELLO padded to 1024 bytes: larger than its struct");
    hdr(buf, NXW_OP_HELLO, 8);
    check(nxw_check_frame(buf, 8, 0, 0, &op) == NXW_V_SIZE, "HELLO without a body");
    hdr(buf, 0x01FF, 16);
    check(nxw_check_frame(buf, 16, 0, 1, &op) == NXW_V_OP, "unknown op");
    hdr(buf, NXW_OP_WELCOME, sizeof(nxw_welcome_t));
    check(nxw_check_frame(buf, sizeof(nxw_welcome_t), 0, 1, &op) == NXW_V_OP, "event op sent to the server");
    hdr(buf, NXW_OP_WIN_CREATE, sizeof(nxw_win_create_t));
    check(nxw_check_frame(buf, sizeof(nxw_win_create_t), 0, 0, &op) == NXW_V_BEFORE_HELLO,
          "WIN_CREATE before HELLO");
    check(nxw_check_frame(buf, sizeof(nxw_win_create_t), 0, 1, &op) == NXW_FRAME_OK, "WIN_CREATE after HELLO");
    hdr(buf, NXW_OP_HELLO, sizeof(nxw_hello_t));
    check(nxw_check_frame(buf, sizeof(nxw_hello_t), 1, 0, &op) == NXW_V_HANDLES, "HELLO with a handle");
    hdr(buf, NXW_OP_BUF_ATTACH, sizeof(nxw_buf_attach_t));
    check(nxw_check_frame(buf, sizeof(nxw_buf_attach_t), 0, 1, &op) == NXW_V_HANDLES, "BUF_ATTACH without a handle");
    check(nxw_check_frame(buf, sizeof(nxw_buf_attach_t), 2, 1, &op) == NXW_V_HANDLES, "BUF_ATTACH with two handles");
    check(nxw_check_frame(buf, sizeof(nxw_buf_attach_t), 1, 1, &op) == NXW_FRAME_OK, "BUF_ATTACH with one handle");
    hdr(buf, NXW_OP_COMMIT, sizeof(nxw_commit_t));
    check(nxw_check_frame(buf, sizeof(nxw_commit_t), 0, 1, &op) == NXW_FRAME_OK && op == NXW_OP_COMMIT,
          "COMMIT at its full size");
    hdr(buf, NXW_OP_COMMIT, 16);
    check(nxw_check_frame(buf, 16, 0, 1, &op) == NXW_V_SIZE, "COMMIT cut short");
    check(nxw_request_size(NXW_OP_ERROR) == 0 && nxw_request_size(NXW_OP_WIN_DESTROY) == 12,
          "request sizes");
    int all_named = 1;
    for (int v = 0; v < NXW_V_COUNT; v++) if (!nxw_violation_str(v)[0]) all_named = 0;
    check(all_named && strcmp(nxw_violation_str(99), "unknown violation") == 0, "every violation has a reason");

    /* ---- Sizes ---- */
    check(nxw_check_size(1, 1) == 0 && nxw_check_size(4096, 4096) == 0, "sizes 1 and 4096 accepted");
    check(nxw_check_size(0, 10) == -NXW_EINVAL && nxw_check_size(10, 0) == -NXW_EINVAL, "size 0 refused");
    check(nxw_check_size(4097, 10) == -NXW_EINVAL && nxw_check_size(10, 5000) == -NXW_EINVAL,
          "size above 4096 refused");

    /* ---- Buffers ---- */
    uint64_t one_mib = 1u << 20;
    check(nxw_check_buffer(320, 240, 1280, 0, one_mib) == 0, "320x240 buffer in 1 MiB");
    check(nxw_check_buffer(320, 240, 1276, 0, one_mib) == -NXW_EINVAL, "stride below width * 4");
    check(nxw_check_buffer(320, 240, 1282, 0, one_mib) == -NXW_EINVAL, "stride not a multiple of 4");
    check(nxw_check_buffer(4096, 1, 16388, 0, one_mib) == -NXW_EINVAL, "stride above 16384");
    check(nxw_check_buffer(4096, 4096, 16384, 0, 64ull << 20) == 0, "4096x4096 fills a 64 MiB object exactly");
    check(nxw_check_buffer(4096, 4096, 16384, 4, 64ull << 20) == -NXW_EINVAL, "one pixel past the object");
    check(nxw_check_buffer(320, 240, 1280, one_mib, one_mib) == -NXW_EINVAL, "offset at the end of the object");
    check(nxw_check_buffer(320, 240, 1280, UINT64_MAX - 3, one_mib) == -NXW_EINVAL, "offset near 2^64 (no overflow)");
    check(nxw_check_buffer(320, 240, 1280, 2, one_mib) == -NXW_EINVAL, "offset not 4-byte aligned");
    check(nxw_check_buffer(320, 240, 1280, one_mib - 1280u * 240u, one_mib) == 0, "buffer at the end of the object");
    check(nxw_check_buffer(0, 240, 1280, 0, one_mib) == -NXW_EINVAL, "buffer width 0");

    /* ---- Titles ---- */
    char in[NXW_TITLE_MAX], out[NXW_TITLE_MAX];
    memset(in, 0, sizeof(in));
    strcpy(in, "Hello");
    check(nxw_title_sanitize(in, out) == 0 && strcmp(out, "Hello") == 0, "plain title");
    strcpy(in, "Caf\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80");
    check(nxw_title_sanitize(in, out) == 0 && strcmp(out, in) == 0, "valid 2, 3 and 4 byte UTF-8 kept");
    strcpy(in, "a\xFF" "b\xC3" "c\x01" "d\xC0\xAF" "e\xED\xA0\x80");
    check(nxw_title_sanitize(in, out) == 0 && strcmp(out, "a?b?c?d??e???") == 0,
          "invalid bytes, control, overlong and surrogate replaced");
    memset(in, 'A', sizeof(in));
    memset(out, 'x', sizeof(out));
    check(nxw_title_sanitize(in, out) == -NXW_EINVAL && out[0] == 'x', "title without a NUL refused");
    memset(in, 'A', sizeof(in));
    in[NXW_TITLE_MAX - 1] = '\0';
    check(nxw_title_sanitize(in, out) == 0 && strlen(out) == NXW_TITLE_MAX - 1, "63-byte title accepted");
    in[0] = '\xF0'; in[1] = '\x9F'; in[2] = '\0';
    check(nxw_title_sanitize(in, out) == 0 && strcmp(out, "??") == 0, "truncated sequence replaced");

    /* ---- Damage clipping ---- */
    nxw_rect_t r, o;
    r.x = -10; r.y = -10; r.w = 20; r.h = 20;
    check(nxw_clip_rect(&r, 100, 100, &o) == 1 && o.x == 0 && o.y == 0 && o.w == 10 && o.h == 10,
          "rect clipped at the top-left");
    r.x = 90; r.y = 95; r.w = 50; r.h = 50;
    check(nxw_clip_rect(&r, 100, 100, &o) == 1 && o.w == 10 && o.h == 5, "rect clipped at the bottom-right");
    r.x = 100; r.y = 0; r.w = 5; r.h = 5;
    check(nxw_clip_rect(&r, 100, 100, &o) == 0, "rect outside the buffer is empty");
    r.x = INT32_MAX; r.y = INT32_MAX; r.w = UINT32_MAX; r.h = UINT32_MAX;
    check(nxw_clip_rect(&r, 100, 100, &o) == 0, "huge rect does not overflow");
    r.x = INT32_MIN; r.y = INT32_MIN; r.w = UINT32_MAX; r.h = UINT32_MAX;
    check(nxw_clip_rect(&r, 100, 100, &o) == 1 && o.x == 0 && o.w == 100, "rect covering everything");


    /* ---- Protocol 1.1: SHELL_OPEN ---- */
    check(nxw_request_size(NXW_OP_SHELL_OPEN) == sizeof(nxw_shell_open_t) &&
          sizeof(nxw_shell_open_t) == 272, "SHELL_OPEN request size");
    check(nxw_request_minor(NXW_OP_SHELL_OPEN) == 1 && nxw_request_minor(NXW_OP_COMMIT) == 0 &&
          nxw_request_minor(NXW_OP_HELLO) == 0, "per-op minor version");
    hdr(buf, NXW_OP_SHELL_OPEN, sizeof(nxw_shell_open_t));
    check(nxw_check_frame(buf, sizeof(nxw_shell_open_t), 0, 1, &op) == NXW_FRAME_OK &&
          op == NXW_OP_SHELL_OPEN, "SHELL_OPEN frames at its full size");

    /* ---- Protocol 1.1: paths ---- */
    char pin[NXW_PATH_MAX], pout[NXW_PATH_MAX];
#define PATH_OK(s, want, what) do { memset(pin, 0, sizeof(pin)); strcpy(pin, s); \
        memset(pout, 'x', sizeof(pout)); \
        check(nxw_path_check(pin, pout) == 0 && strcmp(pout, want) == 0 && \
              pout[NXW_PATH_MAX - 1] == '\0', what); } while (0)
#define PATH_BAD(s, what) do { memset(pin, 0, sizeof(pin)); strcpy(pin, s); \
        check(nxw_path_check(pin, pout) == -NXW_EINVAL, what); } while (0)
    PATH_OK("/", "/", "root path");
    PATH_OK("/Users/Shared/hello.txt", "/Users/Shared/hello.txt", "plain absolute path");
    PATH_OK("/Users/Shared/", "/Users/Shared/", "trailing slash allowed");
    PATH_OK("/Users/Caf\xC3\xA9/.notes", "/Users/Caf\xC3\xA9/.notes", "UTF-8 and dot-files allowed");
    PATH_BAD("", "empty path");
    PATH_BAD("Users/Shared", "relative path");
    PATH_BAD("/Users/../System", "'..' component");
    PATH_BAD("/Users/./Shared", "'.' component");
    PATH_BAD("/Users/..", "trailing '..'");
    PATH_BAD("/Users//Shared", "empty component");
    PATH_BAD("/Users\\Shared", "backslash");
    PATH_BAD("/Users/a\x01" "b", "control character");
    PATH_BAD("/Users/a\x7F", "DEL");
    PATH_BAD("/Users/a\xFF", "invalid UTF-8");
    PATH_BAD("/Users/a\xC0\xAF", "overlong UTF-8");
    memset(pin, 'a', sizeof(pin));
    pin[0] = '/';
    check(nxw_path_check(pin, pout) == -NXW_EINVAL, "path without a NUL refused");
    pin[NXW_PATH_MAX - 1] = '\0';
    check(nxw_path_check(pin, pout) == 0 && strlen(pout) == NXW_PATH_MAX - 1, "255-byte path accepted");
#undef PATH_OK
#undef PATH_BAD

    /* ---- Protocol 1.2: WINDOW_LIST / WINDOW_CLOSE_OTHER framing ---- */
    check(nxw_request_size(NXW_OP_WINDOW_LIST) == 12 && nxw_request_size(NXW_OP_WINDOW_CLOSE_OTHER) == 20,
          "1.2 request sizes");
    check(nxw_request_minor(NXW_OP_WINDOW_LIST) == 2 && nxw_request_minor(NXW_OP_WINDOW_CLOSE_OTHER) == 2 &&
          nxw_request_minor(NXW_OP_SHELL_OPEN) == 1, "1.2 ops need minor 2, SHELL_OPEN still 1");
    check(nxw_request_size(NXW_OP_WINDOW_LIST_REPLY) == 0, "WINDOW_LIST_REPLY is not a request");
    check(sizeof(nxw_window_list_reply_t) <= 1024, "WINDOW_LIST_REPLY fits one channel message");
    memset(buf, 0, sizeof(buf));
    hdr(buf, NXW_OP_WINDOW_LIST, sizeof(nxw_window_list_t));
    check(nxw_check_frame(buf, sizeof(nxw_window_list_t), 0, 1, &op) == NXW_FRAME_OK && op == NXW_OP_WINDOW_LIST,
          "WINDOW_LIST frames");
    check(nxw_check_frame(buf, sizeof(nxw_window_list_t), 1, 1, &op) == NXW_V_HANDLES,
          "WINDOW_LIST with a handle is a violation");
    check(nxw_check_frame(buf, sizeof(nxw_window_list_t), 0, 0, &op) == NXW_V_BEFORE_HELLO,
          "WINDOW_LIST before HELLO is a violation");
    hdr(buf, NXW_OP_WINDOW_CLOSE_OTHER, 16);
    check(nxw_check_frame(buf, 16, 0, 1, &op) == NXW_V_SIZE, "short WINDOW_CLOSE_OTHER is a violation");
    hdr(buf, NXW_OP_WINDOW_LIST_REPLY, sizeof(nxw_window_list_reply_t));
    check(nxw_check_frame(buf, sizeof(nxw_window_list_reply_t), 0, 1, &op) == NXW_V_OP,
          "a client sending WINDOW_LIST_REPLY is a violation");

    /* ---- Protocol 1.2: caller rule ---- */
    const char *why = NULL;
    check(nxw_wl_caller_check(0, &why) == -NXW_EPERM && why != NULL, "not Task Manager: refused with a reason");
    check(nxw_wl_caller_check(1, &why) == 0, "Task Manager may list");

    /* ---- Protocol 1.2: close rules ---- */
    nxw_window_close_other_t co;
    nxw_wl_target_t t;
#define CO(win, pid_, fl) do { memset(&co, 0, sizeof(co)); co.window = (win); co.pid = (pid_); co.flags = (fl); } while (0)
#define TG(ex, sys, cl, owner) do { memset(&t, 0, sizeof(t)); t.exists = (ex); t.system = (sys); \
        t.closing = (cl); t.owner_pid = (owner); } while (0)
    CO(5, 9, 0); TG(1, 0, 0, 9);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == 0, "polite close of an app window allowed");
    CO(5, 9, NXW_CLOSE_FORCE);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == 0, "force close of an app window allowed");
    check(nxw_close_other_check(0, 4, &co, &t, &why) == -NXW_EPERM, "any other app is refused");
    CO(5, 9, 0x2);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == -NXW_EINVAL, "unknown flags refused");
    CO(0, 9, 0);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == -NXW_EBADF, "window 0 refused");
    CO(5, 9, 0); TG(0, 0, 0, 0);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == -NXW_EBADF, "missing window refused");
    TG(1, 1, 0, 0);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == -NXW_EPERM, "desktop window refused");
    CO(5, 1, NXW_CLOSE_FORCE);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == -NXW_EPERM, "desktop window refused even with its PID and FORCE");
    CO(5, 9, 0); TG(1, 0, 0, 10);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == -NXW_EBADF, "window now owned by another PID refused");
    CO(5, 4, 0); TG(1, 0, 0, 4);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == -NXW_EPERM, "Task Manager's own window refused");
    CO(5, 1, 0); TG(1, 0, 0, 1);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == 0, "an app that happens to be PID 1 is like any other");
    CO(5, 9, 0); TG(1, 0, 1, 9);
    check(nxw_close_other_check(1, 4, &co, &t, &why) == -NXW_EBADF, "window already closing refused");
    TG(1, 0, 0, 9);
    check(nxw_close_other_check(1, 4, NULL, &t, &why) == -NXW_EINVAL &&
          nxw_close_other_check(1, 4, &co, NULL, &why) == -NXW_EINVAL, "NULL arguments refused");
    check(nxw_close_other_check(1, 4, &co, &t, NULL) == 0, "why may be NULL");
#undef CO
#undef TG

    /* ---- Protocol 1.2: list titles ---- */
    char tin[NXW_TITLE_MAX], tout[NXW_WL_TITLE_MAX];
    memset(tin, 0, sizeof(tin)); strcpy(tin, "Notes");
    memset(tout, 'x', sizeof(tout));
    check(nxw_wl_title(tin, tout) == 0 && strcmp(tout, "Notes") == 0 && tout[NXW_WL_TITLE_MAX - 1] == '\0',
          "short title copied, rest zeroed");
    memset(tin, 'a', NXW_TITLE_MAX - 1); tin[NXW_TITLE_MAX - 1] = '\0';
    check(nxw_wl_title(tin, tout) == 0 && strlen(tout) == NXW_WL_TITLE_MAX - 1, "63-byte title cut to 47");
    /* 46 ASCII bytes then a 2-byte character: it does not fit, cut before it */
    memset(tin, 0, sizeof(tin)); memset(tin, 'b', 46); tin[46] = (char)0xC3; tin[47] = (char)0xA9; tin[48] = 'z';
    check(nxw_wl_title(tin, tout) == 0 && strlen(tout) == 46, "title cut at a character boundary");
    memset(tin, 0, sizeof(tin)); memset(tin, 'b', 45); tin[45] = (char)0xC3; tin[46] = (char)0xA9;
    check(nxw_wl_title(tin, tout) == 0 && strlen(tout) == 47 && (uint8_t)tout[46] == 0xA9, "character that fits is kept");
    memset(tin, 0, sizeof(tin)); strcpy(tin, "a\x01" "b\xFF");
    check(nxw_wl_title(tin, tout) == 0 && strcmp(tout, "a?b?") == 0, "control and invalid bytes replaced");
    memset(tin, 'c', sizeof(tin));
    memset(tout, 'x', sizeof(tout));
    check(nxw_wl_title(tin, tout) == -NXW_EINVAL && tout[0] == '\0', "title without a NUL refused, output zeroed");

    /* ---- Protocol 1.3: framing ---- */
    static const struct { uint16_t op, size; uint32_t handles; } v13[] = {
        { NXW_OP_WIN_SET_CURSOR, sizeof(nxw_win_set_cursor_t), 0 },
        { NXW_OP_CLIP_SET, sizeof(nxw_clip_set_t), 1 },
        { NXW_OP_CLIP_GET, sizeof(nxw_clip_get_t), 0 },
    };
    for (unsigned i = 0; i < 3; i++) {
        uint16_t sz = v13[i].size;
        check(nxw_request_minor(v13[i].op) == 3 && nxw_request_size(v13[i].op) == sz, "1.3 op needs minor 3");
        memset(buf, 0, sizeof(buf));
        hdr(buf, v13[i].op, sz);
        check(nxw_check_frame(buf, sz, v13[i].handles, 1, &op) == NXW_FRAME_OK && op == v13[i].op, "1.3 op frames");
        check(nxw_check_frame(buf, sz, v13[i].handles, 0, &op) == NXW_V_BEFORE_HELLO, "1.3 op before HELLO");
        check(nxw_check_frame(buf, sz, 1 - v13[i].handles, 1, &op) == NXW_V_HANDLES, "1.3 op with the wrong handle count");
        check(nxw_check_frame(buf, sz, 2, 1, &op) == NXW_V_HANDLES, "1.3 op with two handles");
        hdr(buf, v13[i].op, (uint16_t)(sz - 4));
        check(nxw_check_frame(buf, sz - 4u, v13[i].handles, 1, &op) == NXW_V_SIZE, "1.3 op cut short");
        hdr(buf, v13[i].op, (uint16_t)(sz + 4));
        check(nxw_check_frame(buf, sz + 4u, v13[i].handles, 1, &op) == NXW_V_SIZE, "1.3 op padded");
    }
    hdr(buf, NXW_OP_CLIP_DATA, sizeof(nxw_clip_data_t));
    check(nxw_check_frame(buf, sizeof(nxw_clip_data_t), 1, 1, &op) == NXW_V_OP, "a client sending CLIP_DATA is a violation");
    hdr(buf, NXW_OP_CLIP_CHANGED, sizeof(nxw_clip_changed_t));
    check(nxw_check_frame(buf, sizeof(nxw_clip_changed_t), 0, 1, &op) == NXW_V_OP, "a client sending CLIP_CHANGED is a violation");
    hdr(buf, 0x0108, 16);
    check(nxw_check_frame(buf, 16, 0, 1, &op) == NXW_V_OP, "reserved op 0x0108 is a violation");
    hdr(buf, 0x0109, 16);
    check(nxw_check_frame(buf, 16, 0, 1, &op) == NXW_V_OP, "reserved op 0x0109 is a violation");

    /* ---- Protocol 1.3: CLIP_SET fields ---- */
    nxw_clip_set_t cs;
    memset(&cs, 0, sizeof(cs));
    cs.bytes = 1;
    check(nxw_clip_set_check(&cs) == 0, "1 byte accepted");
    cs.bytes = NXW_CLIP_MAX;
    check(nxw_clip_set_check(&cs) == 0, "1 MiB accepted");
    cs.bytes = NXW_CLIP_MAX + 1u;
    check(nxw_clip_set_check(&cs) == -NXW_EINVAL, "above 1 MiB refused");
    cs.bytes = 0;
    check(nxw_clip_set_check(&cs) == -NXW_EINVAL, "0 bytes refused");
    for (uint32_t i = sizeof(nxw_hdr_t) + 8; i < sizeof(cs); i++) {     /* every byte after win and bytes */
        memset(&cs, 0, sizeof(cs));
        cs.bytes = 4;
        ((uint8_t *)&cs)[i] = 1;
        check(nxw_clip_set_check(&cs) == -NXW_EINVAL, "flags and reserved must be 0");
    }

    printf("%d checks\n", g_checks);
    printf(g_fail ? "RESULT: FAIL\n" : "RESULT: PASS\n");
    return g_fail;
}
