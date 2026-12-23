/*
 * NXBus test (libnxbus against the desktop's broker)
 *
 * Launch /apps/bustest from the app drawer (scripts/qemu_run.sh --run
 * bustest). The desktop started it, so the broker identifies it as
 * "/apps/bustest". It checks:
 *   - HELLO and the identity the broker reports,
 *   - what the default App Permissions allow an app that is not built in:
 *     no service registration ("Offer a service" is Ask, which refuses),
 *     lookups, subscriptions, INVOKE with no handler,
 *   - that the desktop's "sys.settings" is refused to any other app,
 *   - that a process the desktop did not start (a child of this one) is
 *     not identified and cannot use an "app." name,
 *   - the library's own argument checks, and the link API on a private
 *     channel pair (round trip, malformed message, closed peer).
 * When System Settings allows /apps/bustest to offer a service, it also
 * runs the full path: a child connects to "user.bustest.echo", the broker
 * introduces the two, and a message is echoed over the link.
 *
 * Prints "RESULT: PASS" or "RESULT: FAIL".
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stddef.h>
#include "nxbus.h"
#include "nxsyscall.h"

#define SYS_WAIT_NR        9
#define SYS_CHAN_CREATE_NR 144

/* The compiler may emit these for struct copies. */
void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *a = d; const uint8_t *b = s;
    for (size_t i = 0; i < n; i++) a[i] = b[i];
    return d;
}
void *memset(void *d, int c, size_t n) {
    uint8_t *a = d;
    for (size_t i = 0; i < n; i++) a[i] = (uint8_t)c;
    return d;
}

static int g_fail, g_pass;

static int streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void put_dec(int64_t v) {
    char b[24];
    int n = 0;
    uint64_t u = v < 0 ? (uint64_t)(-v) : (uint64_t)v;
    do { b[n++] = (char)('0' + u % 10); u /= 10; } while (u && n < 20);
    if (v < 0) b[n++] = '-';
    char o[24];
    for (int i = 0; i < n; i++) o[i] = b[n - 1 - i];
    o[n] = '\0';
    nx_debug_print(o);
}

static void check(int ok, const char *what, int64_t got) {
    nx_debug_print(ok ? "[bustest] ok   " : "[bustest] FAIL ");
    nx_debug_print(what);
    if (!ok) { nx_debug_print(" (got "); put_dec(got); nx_debug_print(")"); }
    nx_debug_print("\n");
    if (ok) g_pass++; else g_fail++;
}

static int64_t spawn_child(const char *mode) {
    const char *argv[3] = { "bustest", mode, 0 };
    return syscall3(SYS_SPAWN, (int64_t)"/apps/bustest", (int64_t)argv, SPAWN_WAITABLE);
}

static int wait_child(int64_t pid) {
    int status = -1;
    int64_t r = syscall2(SYS_WAIT_NR, pid, (int64_t)&status);
    return r < 0 ? -1 : status;
}

/* ---- children ---- */

/* Not started by the desktop: the broker must not identify it. */
static void child_anon(void) {
    nxbus_conn_t c;
    int r = nxbus_open(&c);
    check(r == 0, "child: HELLO", r);
    if (r == 0) {
        check(!(c.self.flags & NXB_PEER_IDENTIFIED) && c.self.app_id[0] == '\0',
              "child: a process the desktop did not start is not identified", (int64_t)c.self.flags);
        r = nxbus_register(&c, "app.bustest.x", 0);
        check(r == -NXB_EPERM, "child: \"app.bustest.\" is refused to an unidentified process", r);
        nx_handle_t link = 0;
        r = nxbus_connect(&c, "sys.settings", &link, 0);
        check(r == -NXB_ENOENT && link <= 0, "child: CONNECT to sys.settings is refused", r);
        nxbus_close(&c);
    }
    nx_exit(g_fail ? 1 : 0);
}

/* Connects to the parent's echo service and checks the echo. */
static void child_client(void) {
    nxbus_conn_t c;
    int r = nxbus_open(&c);
    check(r == 0, "client: HELLO", r);
    if (r != 0) nx_exit(1);
    nx_handle_t link = 0;
    nxbus_peer_t owner;
    r = nxbus_connect(&c, "user.bustest.echo", &link, &owner);
    check(r == 0 && link > 0, "client: CONNECT gives a link", r);
    if (r == 0) {
        check((owner.flags & NXB_PEER_IDENTIFIED) && streq(owner.app_id, "/apps/bustest"),
              "client: the owner is identified as /apps/bustest", (int64_t)owner.flags);
        r = nxbus_link_send(link, 0, 7, 42, "ping", 4);
        check(r == 0, "client: send on the link", r);
        static nxbus_msg_t m;
        r = nxbus_link_recv(link, &m, 5000);
        check(r == 1 && (m.flags & NXB_F_REPLY) && m.id == 7 && m.type == 42 && m.len == 4 &&
              m.data[0] == 'p' && m.data[3] == 'g', "client: the echo came back", r);
        (void)nx_handle_close(link);
    }
    nxbus_close(&c);
    nx_exit(g_fail ? 1 : 0);
}

/* ---- link API on a private channel pair ---- */

static void test_links(void) {
    nx_handle_t ends[2] = { 0, 0 };
    int64_t r = syscall2(SYS_CHAN_CREATE_NR, (int64_t)ends, 0);
    check(r == 0 && ends[0] > 0 && ends[1] > 0, "chan.create for the link test", r);
    if (r != 0) return;
    static nxbus_msg_t m;

    r = nxbus_link_send(ends[0], NXB_F_ONEWAY, 1, 5, "abc", 3);
    check(r == 0, "link: send", r);
    r = nxbus_link_recv(ends[1], &m, 1000);
    check(r == 1 && m.id == 1 && m.type == 5 && m.flags == NXB_F_ONEWAY && m.len == 3 && m.data[2] == 'c',
          "link: receive what was sent", r);
    r = nxbus_link_recv(ends[1], &m, 50);
    check(r == 0, "link: nothing more (timeout)", r);

    check(nxbus_link_send(ends[0], 0, 0, 1, 0, 0) == -NXB_EINVAL, "link: id 0 refused", 0);
    check(nxbus_link_send(ends[0], NXB_F_SHM, 1, 1, 0, 0) == -NXB_EINVAL, "link: SHM flag refused (not in this API)", 0);
    check(nxbus_link_send(ends[0], NXB_F_ERROR, 1, 1, 0, 0) == -NXB_EINVAL, "link: ERROR without REPLY refused", 0);
    check(nxbus_link_send(ends[0], 0, 1, 1, "x", NXB_LINK_DATA_MAX + 1) == -NXB_EMSGSIZE, "link: oversize refused", 0);

    /* A malformed message from the other side is reported, not delivered */
    nx_chan_msg_t raw;
    static const char junk[] = "not an nxbus message";
    raw.data = (uint64_t)(uintptr_t)junk;
    raw.handles = 0;
    raw.data_len = sizeof(junk);
    raw.handle_count = 0;
    raw.sender_pid = 0;
    raw.flags = 0;
    r = nx_chan_send(ends[0], &raw);
    check(r == 0, "link: raw junk sent", r);
    r = nxbus_link_recv(ends[1], &m, 1000);
    check(r == -NXB_EPROTO, "link: malformed message gives -EPROTO", r);

    (void)nx_handle_close(ends[0]);
    r = nxbus_link_recv(ends[1], &m, 1000);
    check(r == -NXB_EPIPE, "link: closed peer gives -EPIPE", r);
    (void)nx_handle_close(ends[1]);
}

/* ---- the full path: echo service ---- */

static void run_echo(nxbus_conn_t *c) {
    int64_t pid = spawn_child("client");
    check(pid > 0, "spawn the client child", pid);
    if (pid <= 0) return;
    static nxbus_event_t ev;
    int got = 0;
    for (int i = 0; i < 50 && !got; i++) {
        int r = nxbus_next(c, &ev, 100);
        if (r < 0) { check(0, "next: connection lost", r); break; }
        if (r == 1 && ev.kind == NXBUS_EV_INCOMING) got = 1;
    }
    check(got && ev.link > 0 && streq(ev.name, "user.bustest.echo") && ev.peer.pid == (uint32_t)pid,
          "INCOMING names the service and the client's PID", got);
    if (got) {
        static nxbus_msg_t m;
        int r = nxbus_link_recv(ev.link, &m, 5000);
        check(r == 1 && m.id == 7 && m.type == 42, "the client's message arrived on the link", r);
        if (r == 1) {
            r = nxbus_link_send(ev.link, NXB_F_REPLY, m.id, m.type, m.data, m.len);
            check(r == 0, "echo sent back", r);
        }
    }
    int st = wait_child(pid);
    check(st == 0, "client child passed", st);
    if (got) (void)nx_handle_close(ev.link);
}

void _start(long argc, char **argv) {
    if (argc >= 2 && argv && argv[1]) {
        if (streq(argv[1], "anon")) child_anon();
        if (streq(argv[1], "client")) child_client();
    }
    nx_debug_print("[bustest] NXBus test starting\n");
    static nxbus_conn_t c;
    int r = nxbus_open(&c);
    check(r == 0, "HELLO to the broker", r);
    if (r != 0) {
        nx_debug_print("RESULT: FAIL\n");
        nx_exit(1);
    }
    check((c.self.flags & NXB_PEER_IDENTIFIED) && streq(c.self.app_id, "/apps/bustest"),
          "the broker identifies us as /apps/bustest", (int64_t)c.self.flags);
    check(c.self.pid == (uint32_t)syscall0(SYS_GETPID), "the broker reports our PID", c.self.pid);

    /* library argument checks (nothing is sent) */
    check(nxbus_register(&c, "", 0) == -NXB_EINVAL, "empty name refused", 0);
    check(nxbus_register(&c, "user.x", 0x80) == -NXB_EINVAL, "unknown service flag refused", 0);
    static uint8_t big[NXB_EVENT_DATA_MAX + 1];
    check(nxbus_publish(&c, "user.x.y", big, sizeof(big)) == -NXB_EINVAL, "oversize event refused", 0);
    check(nxbus_invoke(&c, "open", 0, "relative/path") == -NXB_EINVAL, "relative INVOKE path refused", 0);

    /* broker answers */
    r = nxbus_lookup(&c, "user.nobody.here", 0);
    check(r == -NXB_ENOENT, "LOOKUP of an unknown service is -ENOENT", r);
    r = nxbus_register(&c, "Bad.Name", 0);
    check(r == -NXB_EINVAL, "the broker refuses a malformed name", r);
    r = nxbus_register(&c, "sys.bustest", 0);
    check(r == -NXB_EPERM, "\"sys.\" names are for system processes", r);
    /* The desktop's own service for Settings: only Settings may know it */
    r = nxbus_lookup(&c, "sys.settings", 0);
    check(r == -NXB_ENOENT, "LOOKUP of sys.settings is refused to other apps", r);
    nx_handle_t none = 0;
    r = nxbus_connect(&c, "sys.settings", &none, 0);
    check(r == -NXB_ENOENT && none <= 0, "CONNECT to sys.settings is refused to other apps", r);
    r = nxbus_register(&c, "sys.settings", 0);
    check(r < 0, "REGISTER of sys.settings is refused", r);
    r = nxbus_subscribe(&c, "user.bustest.*");
    check(r == 0, "SUBSCRIBE user.bustest.*", r);
    r = nxbus_invoke(&c, "view", 0, "/System");
    check(r == -NXB_ENOEXEC, "INVOKE with no handler (not \"open\") is -ENOEXEC", r);

    /* The store's verbs. A normal image has no store root key; a test image
     * (NEOLYX_TEST_STORE) has one, and then the file is looked for. */
    nx_sleep(NXB_INVOKE_INTERVAL_MS + 100);
    r = nxbus_invoke(&c, NXB_VERB_STORE_KEYS, 0, "/Users/Shared/no-such-file");
    check(r == -NXB_ENOEXEC || r == -NXB_ENOENT, "store-keys: no store on this image, or no such file", r);
    nx_sleep(NXB_INVOKE_INTERVAL_MS + 100);
    r = nxbus_invoke(&c, NXB_VERB_STORE_KEYS, 0, "/Users/Shared/no-such-file");
    check(r == -NXB_EAGAIN, "store-keys: at most once in 10 seconds", r);
    r = nxbus_handle(&c, NXB_VERB_STORE_CATALOGUE, "*");
    check(r == -NXB_EPERM, "no app may HANDLE store-catalogue", r);

    int full = 0;
    r = nxbus_register(&c, "user.bustest.echo", NXB_SVC_PUBLIC);
    if (r == -NXB_EPERM) {
        check(1, "REGISTER refused by App Permissions (\"Offer a service\" is Ask for apps not built in)", r);
        r = nxbus_publish(&c, "user.bustest.ping", "hi", 2);
        check(r < 0, "PUBLISH on a topic we do not own is refused", r);
    } else {
        check(r == 0, "REGISTER user.bustest.echo (allowed in App Permissions)", r);
        full = r == 0;
    }
    if (full) {
        /* Topics live under a service the publisher owns */
        r = nxbus_publish(&c, "user.bustest.echo.ping", "hi", 2);
        check(r >= 1, "PUBLISH reaches our own subscription", r);
        static nxbus_event_t ev;
        int n = nxbus_next(&c, &ev, 2000);
        check(n == 1 && ev.kind == NXBUS_EV_EVENT && streq(ev.name, "user.bustest.echo.ping") &&
              ev.data_len == 2 && ev.data[0] == 'h', "the EVENT arrives with its data", n);
        run_echo(&c);
        r = nxbus_unregister(&c, "user.bustest.echo");
        check(r == 0, "UNREGISTER", r);
    }

    int64_t pid = spawn_child("anon");
    check(pid > 0, "spawn the unidentified child", pid);
    if (pid > 0) check(wait_child(pid) == 0, "unidentified child passed", 0);

    test_links();

    nxbus_close(&c);
    nx_debug_print("[bustest] ");
    put_dec(g_pass);
    nx_debug_print(" passed, ");
    put_dec(g_fail);
    nx_debug_print(full ? " failed (full path)\n" : " failed (default permissions)\n");
    nx_debug_print(g_fail ? "RESULT: FAIL\n" : "RESULT: PASS\n");
    nx_exit(g_fail ? 1 : 0);
}
