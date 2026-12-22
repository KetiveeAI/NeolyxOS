/*
 * NeolyxOS cliptest - cursor shapes and the text clipboard against the
 * desktop's window server (window protocol 1.3)
 *
 * Spec: docs/desktop/proposals/display-security-and-protocol-1.1.md, B1, B2
 *
 * Two processes, each with one window. scripts/regression.sh sends the keys:
 *
 *   parent  its window is refused before it had any input; a 1.3 request on
 *           a 1.2 connection closes that connection
 *   Ctrl+C  the parent copies TEXT_A; broken text and lengths are refused
 *           and the text stays; the clipboard keeps its own copy
 *   child   opens a window in front. The parent, now in the background but
 *           with fresh input, may neither read nor write
 *   Ctrl+V  the child reads TEXT_A byte for byte, sends broken requests,
 *           copies TEXT_B, is refused again 1.2 s after the key, then sends
 *           an object smaller than it says: the server hangs up
 *   Ctrl+V  the parent, active again, reads TEXT_B: the text outlived its app
 *   shapes  every cursor shape in turn over the window (the regression has
 *           the pointer there), each announced in the log, 0.7 s apart
 *
 * Includes the library's source to send broken messages on its connection.
 * Output: "[CLIPTEST] PASS/FAIL ..." lines and one final
 * "[CLIPTEST] RESULT: PASS" or "RESULT: FAIL". Exit code 0 or 1.
 *
 * Copyright (c) 2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../../../sdk/nxwindow/nxwindow.c"

#define SYS_WAIT_NR     9
#define KEY_WAIT_MS     60000       /* the test script presses the key */
#define REPLY_MS        2000
#define SHAPE_MS        700
#define SC_C            0x2E
#define SC_V            0x2F

/* TEXT_A: 5000 bytes, more than one page, with 2 and 4 byte characters. */
#define TEXT_A_BYTES    5000u
static char g_text_a[TEXT_A_BYTES];
static const char TEXT_B[] = "from the child\nsecond line \xE2\x82\xAC";
#define TEXT_B_BYTES    ((uint32_t)sizeof(TEXT_B) - 1u)

static const char *g_who = "parent";
static int g_failed;

/* ============ Output ============ */

static char g_out[192];
static int  g_out_len;

static void put(const char *s) {
    while (*s && g_out_len < (int)sizeof(g_out) - 1) g_out[g_out_len++] = *s++;
}

static void put_dec(int64_t v) {
    char b[24];
    int i = 23;
    uint64_t u = v < 0 ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
    b[i] = '\0';
    do { b[--i] = (char)('0' + u % 10); u /= 10; } while (u && i > 1);
    if (v < 0) b[--i] = '-';
    put(&b[i]);
}

static void put_line(void) {
    put("\n");
    g_out[g_out_len] = '\0';
    nx_debug_print(g_out);
    g_out_len = 0;
}

static void say(const char *s) { put("[CLIPTEST] "); put(s); put_line(); }

static void check(int ok, const char *what, int64_t got) {
    put(ok ? "[CLIPTEST] PASS " : "[CLIPTEST] FAIL ");
    put(g_who); put(": "); put(what); put(" (got "); put_dec(got); put(")");
    put_line();
    if (!ok) g_failed = 1;
}

static void make_text_a(void) {
    static const char part[] = "NeolyxOS caf\xC3\xA9 \xF0\x9F\x98\x80 line\n";
    uint32_t n = 0, len = (uint32_t)sizeof(part) - 1u;
    while (n + len <= TEXT_A_BYTES) { c_mem(g_text_a + n, part, len); n += len; }
    while (n < TEXT_A_BYTES) g_text_a[n++] = '.';
}

static int same(const char *a, const char *b, uint32_t n) {
    if (!a || !b) return 0;
    for (uint32_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

/* ============ Window ============ */

static uint32_t g_state;            /* last CONFIGURE state */
static uint32_t g_changed;          /* bytes of the last CLIP_CHANGED */
static int      g_n_changed;

static void draw(nxw_window_t *w, uint32_t color) {
    nxw_frame_t f;
    int r = nxw_frame_begin(w, &f);
    if (r != 0) return;             /* -EBUSY: the frame before is not shown yet */
    for (uint32_t y = 0; y < f.height; y++)
        for (uint32_t x = 0; x < f.width; x++) f.pixels[(uint64_t)y * (f.stride / 4) + x] = color;
    r = nxw_frame_commit(w, 0, 0);
    if (r != 0) check(0, "frame commit", r);
}

/* Next event within ms, keeping note of the state. 1, or 0 at the end. */
static int event(nxw_event_t *e, uint64_t ms) {
    int r = nxw_wait_event(e, ms);
    if (r <= 0) return 0;
    if (e->type == NXW_EV_CONFIGURE) g_state = e->configure.state;
    if (e->type == NXW_EV_CLIP_CHANGED) { g_changed = e->clip_changed.bytes; g_n_changed++; }
    return 1;
}

/* Wait for an event of a type. 1, or 0 not within ms. */
static int wait_type(nxw_event_t *e, uint32_t type, uint64_t ms) {
    uint64_t end = nx_gettime() + ms;
    for (uint64_t now = nx_gettime(); now < end; now = nx_gettime()) {
        if (!event(e, end - now)) return 0;
        if (e->type == type) return 1;
        if (e->type == NXW_EV_DISCONNECTED) return 0;
    }
    return 0;
}

static int wait_ctrl_key(uint8_t scancode) {
    nxw_event_t e;
    uint64_t end = nx_gettime() + KEY_WAIT_MS;
    while (nx_gettime() < end) {
        if (!wait_type(&e, NXW_EV_KEY, end - nx_gettime())) return 0;
        if (e.key.pressed && e.key.scancode == scancode && (e.key.modifiers & NXW_MOD_CTRL)) return 1;
    }
    return 0;
}

static int wait_active(int active, uint64_t ms) {
    nxw_event_t e;
    uint64_t end = nx_gettime() + ms;
    while (((g_state & NXW_STATE_ACTIVE) != 0) != active && nx_gettime() < end) event(&e, 50);
    return ((g_state & NXW_STATE_ACTIVE) != 0) == active;
}

/* The server's error for op, or 0 when none came within ms. */
static int32_t error_for(uint16_t op, uint64_t ms) {
    nxw_event_t e;
    uint64_t end = nx_gettime() + ms;
    while (nx_gettime() < end) {
        if (!wait_type(&e, NXW_EV_ERROR, end - nx_gettime())) return 0;
        if (e.error.op == op) return e.error.code;
    }
    return 0;
}

/* Ask for the text and compare it. 0, or a negative errno; 1: wrong text. */
static int read_and_compare(nxw_window_t *w, const char *want, uint32_t bytes) {
    int r = nxw_clipboard_get_text(w);
    if (r != 0) return r;
    nxw_event_t e;
    uint64_t end = nx_gettime() + REPLY_MS;
    while (nx_gettime() < end) {
        if (!event(&e, 100)) continue;
        if (e.type == NXW_EV_ERROR && e.error.op == NXW_OP_CLIP_GET) return e.error.code;
        if (e.type == NXW_EV_CLIPBOARD) return e.clipboard.bytes == bytes && same(e.clipboard.text, want, bytes) ? 0 : 1;
    }
    return -NXW_ETIMEDOUT;
}

static int32_t g_x = NXW_POS_AUTO, g_y = NXW_POS_AUTO;     /* centred: the pointer starts there */

static nxw_window_t *open_window(const char *title, uint32_t color) {
    nxw_window_desc_t d = { title, 360, 240, g_x, g_y, 0 };
    nxw_window_t *w = 0;
    int r = nxw_window_create(&d, &w);
    check(r == 0 && w, "window created", r);
    if (r != 0) return 0;
    draw(w, color);
    nxw_event_t e;
    check(wait_type(&e, NXW_EV_FRAME, REPLY_MS), "window shown", 0);
    return w;
}

/* ============ Broken requests ============ */

static int raw_clip_set(nxw_window_t *w, uint32_t bytes, uint32_t flags, uint64_t object) {
    nx_handle_t h = nx_shm_create(object, 0);
    if (h <= 0) return h;
    nxw_clip_set_t m;
    z_mem(&m, sizeof(m));
    hdr(&m.hdr, NXW_OP_CLIP_SET, (uint16_t)sizeof(m), next_seq());
    m.win = resolve(w)->id;
    m.bytes = bytes;
    m.flags = flags;
    int r = send_msg(&m, (uint16_t)sizeof(m), h);
    if (r != 0) nx_handle_close(h);
    return r;
}

static void refused(int sent, uint16_t op, int32_t want, const char *what) {
    int32_t code = sent == 0 ? error_for(op, REPLY_MS) : sent;
    check(code == want, what, code);
}

/* The window must be active and have fresh input: else all is -EPERM. */
static void broken_requests(nxw_window_t *w) {
    refused(nxw_clipboard_set_text(w, "a\0b", 3), NXW_OP_CLIP_SET, -NXW_EINVAL, "text with a NUL is refused");
    refused(nxw_clipboard_set_text(w, "a\xFF", 2), NXW_OP_CLIP_SET, -NXW_EINVAL, "invalid UTF-8 is refused");
    refused(raw_clip_set(w, 0, 0, 4096), NXW_OP_CLIP_SET, -NXW_EINVAL, "0 bytes is refused");
    refused(raw_clip_set(w, NXW_CLIP_MAX + 1u, 0, 4096), NXW_OP_CLIP_SET, -NXW_EINVAL, "more than 1 MiB is refused");
    refused(raw_clip_set(w, 4, 1, 4096), NXW_OP_CLIP_SET, -NXW_EINVAL, "unknown flags are refused");
}

static void unknown_shape(nxw_window_t *w) {
    nxw_win_set_cursor_t m;
    z_mem(&m, sizeof(m));
    hdr(&m.hdr, NXW_OP_WIN_SET_CURSOR, (uint16_t)sizeof(m), next_seq());
    m.win = resolve(w)->id;
    m.shape = NXW_CURSOR_COUNT;
    refused(send_msg(&m, (uint16_t)sizeof(m), 0), NXW_OP_WIN_SET_CURSOR, -NXW_EINVAL, "unknown cursor shape is refused");
}

/* A client that said 1.2 must not send 1.3 requests: the server hangs up. */
static void old_client(void) {
    nx_handle_t c = nx_port_connect(NXW_PORT_NAME);
    if (c <= 0) { check(0, "second connection", c); return; }
    nxw_hello_t h;
    z_mem(&h, sizeof(h));
    hdr(&h.hdr, NXW_OP_HELLO, (uint16_t)sizeof(h), 1);
    h.major = NXW_PROTO_MAJOR;
    h.minor = 2;
    nxw_win_set_cursor_t cur;
    z_mem(&cur, sizeof(cur));
    hdr(&cur.hdr, NXW_OP_WIN_SET_CURSOR, (uint16_t)sizeof(cur), 2);
    nx_chan_msg_t m;
    z_mem(&m, sizeof(m));
    m.data = (uint64_t)(uintptr_t)&h;
    m.data_len = sizeof(h);
    int r = nx_chan_send(c, &m);
    m.data = (uint64_t)(uintptr_t)&cur;
    m.data_len = sizeof(cur);
    if (r == 0) r = nx_chan_send(c, &m);
    int closed = 0, minor = -1;
    uint64_t end = nx_gettime() + REPLY_MS;
    while (r == 0 && !closed && nx_gettime() < end) {
        uint8_t buf[64];
        nx_chan_msg_t in;
        z_mem(&in, sizeof(in));
        in.data = (uint64_t)(uintptr_t)buf;
        in.data_len = sizeof(buf);
        int rr = nx_chan_recv(c, &in);
        if (rr == 0 && in.data_len == sizeof(nxw_welcome_t)) minor = ((nxw_welcome_t *)buf)->minor;
        else if (rr == -NXW_EPIPE) closed = 1;
        else if (rr == -NXW_EAGAIN) nx_sleep(10);
    }
    check(minor == 2, "a 1.2 client gets 1.2", minor);
    check(closed, "a 1.3 request from it closes its connection", r);
    nx_handle_close(c);
}

/* ============ The two processes ============ */

static void child(void) {
    g_who = "child";
    nxw_window_t *w = open_window("cliptest child", 0xFF2E7D5B);
    if (!w) return;
    int r = nxw_window_set_cursor(w, NXW_CURSOR_POINTER);
    check(r == 0, "sets a cursor shape", r);
    check(wait_active(1, REPLY_MS), "is the active window", 0);
    nxw_event_t e;
    if (g_n_changed == 0) wait_type(&e, NXW_EV_CLIP_CHANGED, REPLY_MS);
    check(g_changed == TEXT_A_BYTES, "learns the length when it becomes active", g_changed);
    r = read_and_compare(w, g_text_a, TEXT_A_BYTES);
    check(r == -NXW_EPERM, "may not read before any key", r);
    say("ready for the first paste");
    if (!wait_ctrl_key(SC_V)) { check(0, "no Ctrl+V came", 0); return; }
    r = read_and_compare(w, g_text_a, TEXT_A_BYTES);
    check(r == 0, "pastes the parent's text, all bytes equal", r);
    broken_requests(w);
    unknown_shape(w);
    r = read_and_compare(w, g_text_a, TEXT_A_BYTES);
    check(r == 0, "the text survives the refused requests", r);
    g_n_changed = 0;
    r = nxw_clipboard_set_text(w, TEXT_B, TEXT_B_BYTES);
    int got = r == 0 && wait_type(&e, NXW_EV_CLIP_CHANGED, REPLY_MS);
    check(got && g_changed == TEXT_B_BYTES, "copies its own text", r);
    r = raw_clip_set(w, 8192, 0, 4096);
    check(r == 0 && wait_type(&e, NXW_EV_DISCONNECTED, REPLY_MS), "an object smaller than its text closes the connection", r);
}

static void parent(void) {
    old_client();
    nxw_window_t *w = open_window("cliptest", 0xFF33507A);
    if (!w) return;
    int r = nxw_window_set_cursor(w, NXW_CURSOR_TEXT);
    check(r == 0, "sets a cursor shape", r);
    check(wait_active(1, REPLY_MS), "is the active window", 0);
    refused(nxw_clipboard_set_text(w, "no", 2), NXW_OP_CLIP_SET, -NXW_EPERM, "may not copy before any key");

    say("ready for copy");
    if (!wait_ctrl_key(SC_C)) { check(0, "no Ctrl+C came", 0); return; }
    nxw_event_t e;
    g_n_changed = 0;
    r = nxw_clipboard_set_text(w, g_text_a, TEXT_A_BYTES);
    int got = r == 0 && wait_type(&e, NXW_EV_CLIP_CHANGED, REPLY_MS);
    check(got && g_changed == TEXT_A_BYTES, "copies text", r);

    const char *argv[3] = { "cliptest", "child", 0 };
    int pid = nx_spawn("/apps/cliptest", (char *const *)argv, SPAWN_WAITABLE);
    check(pid > 0, "child started", pid);
    if (pid <= 0) return;
    check(wait_active(0, 10000), "goes to the background", 0);
    r = read_and_compare(w, g_text_a, TEXT_A_BYTES);
    check(r == -NXW_EPERM, "may not read in the background", r);
    refused(nxw_clipboard_set_text(w, "evil", 4), NXW_OP_CLIP_SET, -NXW_EPERM, "may not write in the background");

    int status = -1;
    syscall2(SYS_WAIT_NR, pid, (int64_t)(uintptr_t)&status);
    check(status == 0, "child passed", status);
    check(wait_active(1, REPLY_MS), "is active again", 0);
    say("ready for the second paste");
    if (!wait_ctrl_key(SC_V)) { check(0, "no second Ctrl+V came", 0); return; }
    r = read_and_compare(w, TEXT_B, TEXT_B_BYTES);
    check(r == 0, "pastes the text of the child that is gone", r);
    nx_sleep(1200);                 /* longer than NXW_CLIP_INPUT_MS after key up too */
    while (event(&e, 1)) { }
    r = read_and_compare(w, TEXT_B, TEXT_B_BYTES);
    check(r == -NXW_EPERM, "may not read 1.2 s after the key", r);

    static const char *const name[NXW_CURSOR_COUNT] = {
        "default", "text", "pointer", "crosshair", "move", "wait", "resize-ew", "resize-ns",
        "resize-nwse", "resize-nesw", "not-allowed", "hidden" };
    int bad = 0;
    for (uint32_t s = 0; s < NXW_CURSOR_COUNT; s++) {
        r = nxw_window_set_cursor(w, s);
        put("[CLIPTEST] shape "); put(name[s]); put_line();
        if (r != 0 || error_for(NXW_OP_WIN_SET_CURSOR, SHAPE_MS) != 0) bad++;
    }
    check(bad == 0, "every cursor shape is accepted", bad);
}

__attribute__((force_align_arg_pointer))
void _start(long argc, char **argv) {
    int is_child = argc > 1 && argv && argv[1] && argv[1][0] == 'c';
    make_text_a();
    nxw_display_info_t info;
    int r = nxw_connect(&info);
    check(r == 0 && info.proto_minor >= 3, "the window server speaks 1.3", r == 0 ? info.proto_minor : r);
    if (r == 0) {
        g_x = ((int32_t)info.screen_w - 360) / 2;
        g_y = ((int32_t)info.screen_h - 240) / 2;
        if (is_child) child();
        else parent();
        nxw_disconnect();
    }
    if (!is_child) say(g_failed ? "RESULT: FAIL" : "RESULT: PASS");
    nx_exit(g_failed);
    for (;;) __asm__ volatile("pause");
}
