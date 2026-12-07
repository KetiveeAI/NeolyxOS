/*
 * libnxbus - app to app messaging for NeolyxOS apps (client side)
 *
 * See nxbus.h for the API and nxbus_proto.h for the wire format.
 *
 * Everything that arrives is checked before it is used: magic, length
 * against the bytes received, op, flags, handle count and the NUL inside
 * every text field. A malformed broker message is dropped (its handles are
 * closed) and logged; it never reaches the app. Freestanding: no libc, no
 * allocation, no global state.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxbus.h"
#include "nxsyscall.h"

#define NXBUS_SEND_MS      1000u    /* longest wait for room in a full channel */
#define NXBUS_ERRNO_MAX    4095

/* ============ Small helpers (no libc) ============ */

static void bz(void *p, uint32_t n) {
    volatile uint8_t *d = (volatile uint8_t *)p;
    for (uint32_t i = 0; i < n; i++) d[i] = 0;
}

static void bcopy_(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

/* Length of s if it fits a field of cap bytes (NUL included), else -1. */
static int text_len(const char *s, uint32_t cap) {
    if (!s) return -1;
    for (uint32_t i = 0; i < cap; i++) if (s[i] == '\0') return (int)i;
    return -1;
}

/* Copy s into a fixed field (rest zeroed). 0, or -NXB_EINVAL. */
static int put_text(char *field, uint32_t cap, const char *s, int allow_empty) {
    int n = text_len(s, cap);
    if (n < 0 || (n == 0 && !allow_empty)) return -NXB_EINVAL;
    bz(field, cap);
    bcopy_(field, s, (uint32_t)n);
    return 0;
}

/* 1 when a received fixed field holds its NUL. */
static int field_ok(const char *field, uint32_t cap) {
    for (uint32_t i = 0; i < cap; i++) if (field[i] == '\0') return 1;
    return 0;
}

static int peer_ok(const nxbus_peer_t *p) {
    return (p->flags & ~NXB_PEER_FLAGS_ALL) == 0 && field_ok(p->app_id, NXB_APPID_MAX);
}

static void lg(const char *a, const char *b) {
    nx_debug_print("[NXBUS] ");
    nx_debug_print(a);
    if (b) nx_debug_print(b);
    nx_debug_print("\n");
}

static void close_handles(const nx_handle_t *hs, uint32_t n) {
    for (uint32_t i = 0; i < n && i < NX_CHAN_HANDLES_MAX; i++) (void)nx_handle_close(hs[i]);
}

/* A kernel or broker error code, as a negative value in errno range. */
static int norm_err(int r) {
    if (r < 0 && r >= -NXBUS_ERRNO_MAX) return r;
    return -NXB_EPROTO;
}

/* ============ Channel I/O ============ */

/* Wait for any of signals on h, up to ms. 1 ready, 0 timeout, < 0 error. */
static int wait_on(nx_handle_t h, uint32_t signals, uint64_t ms, uint32_t *observed) {
    nx_wait_item_t it;
    it.handle = h;
    it.signals = signals;
    it.observed = 0;
    it.reserved = 0;
    int r = nx_obj_wait(&it, 1, ms);
    if (observed) *observed = it.observed;
    if (r > 0) return 1;
    if (r == -NXB_ETIMEDOUT) return 0;
    return norm_err(r);
}

/* Send one message, waiting up to NXBUS_SEND_MS for room. The handle (if
 * any) moves on success. 0, -NXB_EPIPE, -NXB_ETIMEDOUT, or an errno. */
static int send_raw(nx_handle_t chan, const void *data, uint32_t len, nx_handle_t handle) {
    nx_handle_t hs[1] = { handle };
    nx_chan_msg_t m;
    m.data = (uint64_t)(uintptr_t)data;
    m.handles = (uint64_t)(uintptr_t)hs;
    m.data_len = len;
    m.handle_count = handle ? 1u : 0u;
    m.sender_pid = 0;
    m.flags = 0;
    uint64_t start = nx_gettime();
    for (;;) {
        int r = nx_chan_send(chan, &m);
        if (r == 0) return 0;
        if (r == -NXB_EPIPE) return -NXB_EPIPE;
        if (r != -NXB_EAGAIN) return norm_err(r);
        uint64_t spent = nx_gettime() - start;
        if (spent >= NXBUS_SEND_MS) return -NXB_ETIMEDOUT;
        uint32_t seen = 0;
        int w = wait_on(chan, NX_SIGNAL_WRITABLE | NX_SIGNAL_PEER_CLOSED, NXBUS_SEND_MS - spent, &seen);
        if (w < 0) return w;
        if (w > 0 && (seen & NX_SIGNAL_PEER_CLOSED) && !(seen & NX_SIGNAL_WRITABLE)) return -NXB_EPIPE;
    }
}

/* Receive one message without waiting. 1 got one, 0 none, < 0 error
 * (-NXB_EPIPE when the other side is gone). */
static int recv_raw(nx_handle_t chan, uint8_t *buf, uint32_t cap, nx_handle_t *hs,
                    uint32_t *hcount, uint32_t *len) {
    nx_chan_msg_t m;
    m.data = (uint64_t)(uintptr_t)buf;
    m.handles = (uint64_t)(uintptr_t)hs;
    m.data_len = cap;
    m.handle_count = NX_CHAN_HANDLES_MAX;
    m.sender_pid = 0;
    m.flags = 0;
    int r = nx_chan_recv(chan, &m);
    if (r == -NXB_EAGAIN) return 0;
    if (r == -NXB_EPIPE) return -NXB_EPIPE;
    if (r != 0) return norm_err(r);
    if (m.data_len > cap || m.handle_count > NX_CHAN_HANDLES_MAX) {
        /* The kernel never does this; refuse to trust it if it did. */
        return -NXB_EPROTO;
    }
    *len = m.data_len;
    *hcount = m.handle_count;
    return 1;
}

/* Header check shared by both channel kinds. 0, or -NXB_EPROTO. */
static int frame_ok(const uint8_t *buf, uint32_t len, nxb_hdr_t *h) {
    if (len < sizeof(nxb_hdr_t)) return -NXB_EPROTO;
    bcopy_(h, buf, sizeof(*h));
    if (h->magic != NXB_MAGIC) return -NXB_EPROTO;
    if (h->len != len - (uint32_t)sizeof(nxb_hdr_t)) return -NXB_EPROTO;
    return 0;
}

/* ============ Broker connection ============ */

static uint32_t next_id(nxbus_conn_t *c) {
    c->next_id++;
    if (c->next_id == 0) c->next_id = 1;
    return c->next_id;
}

/* Decode an event message into ev. 0, or -NXB_EPROTO. On success a link
 * handle (INCOMING) belongs to ev. */
static int decode_event(const nxb_hdr_t *h, const uint8_t *p, const nx_handle_t *hs,
                        uint32_t hcount, nxbus_event_t *ev) {
    if (h->id != 0 || h->flags != 0) return -NXB_EPROTO;
    bz(ev, sizeof(*ev));
    switch (h->op) {
    case NXB_OP_INCOMING: {
        nxb_incoming_t in;
        if (h->len != sizeof(in) || hcount != 1) return -NXB_EPROTO;
        bcopy_(&in, p, sizeof(in));
        if (!peer_ok(&in.caller) || !field_ok(in.service, NXB_NAME_MAX)) return -NXB_EPROTO;
        ev->kind = NXBUS_EV_INCOMING;
        ev->peer = in.caller;
        ev->link = hs[0];
        bcopy_(ev->name, in.service, NXB_NAME_MAX);
        return 0;
    }
    case NXB_OP_EVENT: {
        nxb_event_t e;
        if (h->len < sizeof(e) || hcount != 0) return -NXB_EPROTO;
        bcopy_(&e, p, sizeof(e));
        if (e.data_len > NXB_EVENT_DATA_MAX || h->len != sizeof(e) + e.data_len) return -NXB_EPROTO;
        if (!field_ok(e.topic, NXB_NAME_MAX) || (e.publisher_flags & ~NXB_PEER_FLAGS_ALL)) return -NXB_EPROTO;
        ev->kind = NXBUS_EV_EVENT;
        ev->peer.pid = e.publisher_pid;
        ev->peer.flags = e.publisher_flags;
        bcopy_(ev->name, e.topic, NXB_NAME_MAX);
        ev->missed = e.missed;
        ev->data_len = e.data_len;
        bcopy_(ev->data, p + sizeof(e), e.data_len);
        return 0;
    }
    case NXB_OP_INTENT: {
        nxb_intent_t it;
        if (h->len != sizeof(it) || hcount != 0) return -NXB_EPROTO;
        bcopy_(&it, p, sizeof(it));
        if (!peer_ok(&it.caller) || !field_ok(it.verb, NXB_VERB_MAX) ||
            !field_ok(it.mime, NXB_PATTERN_MAX) || !field_ok(it.path, NXB_PATH_MAX) || it.path[0] != '/')
            return -NXB_EPROTO;
        ev->kind = NXBUS_EV_INTENT;
        ev->peer = it.caller;
        bcopy_(ev->verb, it.verb, NXB_VERB_MAX);
        bcopy_(ev->mime, it.mime, NXB_PATTERN_MAX);
        bcopy_(ev->path, it.path, NXB_PATH_MAX);
        return 0;
    }
    default:
        return -NXB_EPROTO;
    }
}

/* Keep an event for nxbus_next(). A full queue drops it (closing its link). */
static void park(nxbus_conn_t *c, const nxbus_event_t *ev) {
    if (c->pending_count >= NXBUS_PENDING_MAX) {
        if (ev->kind == NXBUS_EV_INCOMING && ev->link > 0) (void)nx_handle_close(ev->link);
        c->pending_dropped++;
        lg("event queue full; dropped one", 0);
        return;
    }
    int slot = (c->pending_head + c->pending_count) % NXBUS_PENDING_MAX;
    c->pending[slot] = *ev;
    c->pending_count++;
}

/* The broker is gone: close our end so every later call fails fast. */
static void go_closed(nxbus_conn_t *c, const char *why) {
    if (c->chan > 0) {
        lg("connection closed: ", why);
        (void)nx_handle_close(c->chan);
    }
    c->chan = 0;
    while (c->pending_count > 0) {
        nxbus_event_t *e = &c->pending[c->pending_head];
        if (e->kind == NXBUS_EV_INCOMING && e->link > 0) (void)nx_handle_close(e->link);
        c->pending_head = (c->pending_head + 1) % NXBUS_PENDING_MAX;
        c->pending_count--;
    }
}

/*
 * Read one message from the broker within ms and deal with it: events are
 * decoded into *ev_out when given (1) or parked; a reply is returned to the
 * caller through want_id (2). 0 when nothing came in time.
 * For a reply: *rh the header, payload in c->buf + 16, *rhandle the handle
 * it carried (0 if none).
 */
static int pump_one(nxbus_conn_t *c, uint64_t ms, nxbus_event_t *ev_out, uint32_t want_id,
                    nxb_hdr_t *rh, nx_handle_t *rhandle) {
    for (;;) {
        nx_handle_t hs[NX_CHAN_HANDLES_MAX];
        uint32_t hcount = 0, len = 0;
        int r = recv_raw(c->chan, c->buf, sizeof(c->buf), hs, &hcount, &len);
        if (r < 0) {
            go_closed(c, r == -NXB_EPIPE ? "the broker closed it" : "receive failed");
            return -NXB_EPIPE;
        }
        if (r == 0) {
            if (ms == 0) return 0;
            uint64_t t0 = nx_gettime();
            int w = wait_on(c->chan, NX_SIGNAL_READABLE | NX_SIGNAL_PEER_CLOSED, ms, 0);
            if (w < 0) { go_closed(c, "wait failed"); return -NXB_EPIPE; }
            if (w == 0) return 0;
            uint64_t spent = nx_gettime() - t0;
            ms = spent >= ms ? 0 : ms - spent;
            continue;
        }
        nxb_hdr_t h;
        if (frame_ok(c->buf, len, &h) != 0) {
            close_handles(hs, hcount);
            lg("dropped a malformed broker message", 0);
            continue;
        }
        if (h.id != 0) {
            if (want_id != 0 && h.id == want_id && h.flags == 0) {
                if (hcount > 1) {
                    close_handles(hs, hcount);
                    lg("dropped a reply carrying more than one handle", 0);
                    continue;
                }
                *rh = h;
                *rhandle = hcount ? hs[0] : 0;
                return 2;
            }
            /* A reply nobody waits for (its request timed out). */
            close_handles(hs, hcount);
            continue;
        }
        nxbus_event_t ev;
        if (decode_event(&h, c->buf + sizeof(nxb_hdr_t), hs, hcount, &ev) != 0) {
            close_handles(hs, hcount);
            lg("dropped a malformed broker event", 0);
            continue;
        }
        if (ev_out) { *ev_out = ev; return 1; }
        park(c, &ev);
    }
}

/*
 * Send a request and wait for its reply.
 * @reply_op, @reply_len: the success reply expected (exact payload size)
 * @out: receives the reply payload (reply_len bytes), may be NULL
 * @handle_out: CONNECTED's link; must be given exactly when one is expected
 * @return 0, or a negative code (the broker's ERROR code, -NXB_ETIMEDOUT,
 *         -NXB_EPIPE, -NXB_EPROTO)
 */
static int request(nxbus_conn_t *c, uint16_t op, const void *payload, uint32_t plen,
                   uint16_t reply_op, uint32_t reply_len, void *out, nx_handle_t *handle_out) {
    if (!c) return -NXB_EINVAL;
    if (c->chan <= 0) return -NXB_EPIPE;
    if (plen > NXB_PAYLOAD_MAX) return -NXB_EMSGSIZE;
    uint8_t msg[NXB_MSG_MAX];
    nxb_hdr_t h;
    h.magic = NXB_MAGIC;
    h.op = op;
    h.flags = 0;
    h.id = next_id(c);
    h.len = plen;
    bcopy_(msg, &h, sizeof(h));
    if (plen) bcopy_(msg + sizeof(h), payload, plen);
    int r = send_raw(c->chan, msg, (uint32_t)sizeof(h) + plen, 0);
    if (r == -NXB_EPIPE) { go_closed(c, "the broker closed it"); return r; }
    if (r != 0) return r;

    uint64_t start = nx_gettime();
    for (;;) {
        uint64_t spent = nx_gettime() - start;
        if (spent >= NXBUS_REPLY_TIMEOUT_MS) {
            lg("no reply in time", 0);
            return -NXB_ETIMEDOUT;
        }
        nxb_hdr_t rh;
        nx_handle_t rhandle = 0;
        int p = pump_one(c, NXBUS_REPLY_TIMEOUT_MS - spent, 0, h.id, &rh, &rhandle);
        if (p < 0) return p;
        if (p != 2) continue;
        const uint8_t *body = c->buf + sizeof(nxb_hdr_t);
        if (rh.op == NXB_OP_ERROR) {
            nxb_error_t e;
            if (rhandle) (void)nx_handle_close(rhandle);
            if (rh.len != sizeof(e)) return -NXB_EPROTO;
            bcopy_(&e, body, sizeof(e));
            if (e.op != op) return -NXB_EPROTO;
            return norm_err(e.code);
        }
        int want_handle = handle_out != 0;
        if (rh.op != reply_op || rh.len != reply_len || (rhandle != 0) != want_handle) {
            if (rhandle) (void)nx_handle_close(rhandle);
            lg("unexpected reply", 0);
            return -NXB_EPROTO;
        }
        if (out && reply_len) bcopy_(out, body, reply_len);
        if (handle_out) *handle_out = rhandle;
        return 0;
    }
}

int nxbus_open(nxbus_conn_t *c) {
    if (!c) return -NXB_EINVAL;
    bz(c, sizeof(*c));
    nx_handle_t ch = nx_port_connect(NXB_PORT_NAME);
    if (ch <= 0) return ch < 0 ? norm_err(ch) : -NXB_EPROTO;
    c->chan = ch;
    nxb_hello_t hello;
    hello.major = NXB_PROTO_MAJOR;
    hello.minor = NXB_PROTO_MINOR;
    hello.reserved = 0;
    nxb_welcome_t w;
    int r = request(c, NXB_OP_HELLO, &hello, sizeof(hello), NXB_OP_WELCOME, sizeof(w), &w, 0);
    if (r == 0 && (w.major != NXB_PROTO_MAJOR || !peer_ok(&w.self))) r = -NXB_EPROTO;
    if (r != 0) {
        lg("HELLO failed", 0);
        if (c->chan > 0) (void)nx_handle_close(c->chan);
        c->chan = 0;
        return r;
    }
    c->self = w.self;
    return 0;
}

void nxbus_close(nxbus_conn_t *c) {
    if (!c) return;
    if (c->chan > 0) {
        (void)nx_handle_close(c->chan);
        c->chan = 0;
    }
    go_closed(c, "closed by the app");
}

static int name_req(nxbus_conn_t *c, uint16_t op, const char *name, uint32_t flags,
                    uint16_t reply_op, uint32_t reply_len, void *out, nx_handle_t *handle_out) {
    nxb_name_req_t q;
    bz(&q, sizeof(q));
    q.flags = flags;
    if (put_text(q.name, NXB_NAME_MAX, name, 0) != 0) return -NXB_EINVAL;
    return request(c, op, &q, sizeof(q), reply_op, reply_len, out, handle_out);
}

int nxbus_register(nxbus_conn_t *c, const char *name, uint32_t svc_flags) {
    if (svc_flags & ~NXB_SVC_FLAGS_ALL) return -NXB_EINVAL;
    nxb_ok_t ok;
    return name_req(c, NXB_OP_REGISTER, name, svc_flags, NXB_OP_OK, sizeof(ok), &ok, 0);
}

int nxbus_unregister(nxbus_conn_t *c, const char *name) {
    nxb_ok_t ok;
    return name_req(c, NXB_OP_UNREGISTER, name, 0, NXB_OP_OK, sizeof(ok), &ok, 0);
}

int nxbus_lookup(nxbus_conn_t *c, const char *name, nxbus_peer_t *owner) {
    nxb_found_t f;
    int r = name_req(c, NXB_OP_LOOKUP, name, 0, NXB_OP_FOUND, sizeof(f), &f, 0);
    if (r != 0) return r;
    if (!peer_ok(&f.owner)) return -NXB_EPROTO;
    if (owner) *owner = f.owner;
    return 0;
}

int nxbus_connect(nxbus_conn_t *c, const char *name, nx_handle_t *link, nxbus_peer_t *owner) {
    if (!link) return -NXB_EINVAL;
    *link = 0;
    nxb_found_t f;
    nx_handle_t h = 0;
    int r = name_req(c, NXB_OP_CONNECT, name, 0, NXB_OP_CONNECTED, sizeof(f), &f, &h);
    if (r != 0) return r;
    if (!peer_ok(&f.owner)) {
        (void)nx_handle_close(h);
        return -NXB_EPROTO;
    }
    *link = h;
    if (owner) *owner = f.owner;
    return 0;
}

int nxbus_subscribe(nxbus_conn_t *c, const char *pattern) {
    nxb_ok_t ok;
    return name_req(c, NXB_OP_SUBSCRIBE, pattern, 0, NXB_OP_OK, sizeof(ok), &ok, 0);
}

int nxbus_unsubscribe(nxbus_conn_t *c, const char *pattern) {
    nxb_ok_t ok;
    return name_req(c, NXB_OP_UNSUBSCRIBE, pattern, 0, NXB_OP_OK, sizeof(ok), &ok, 0);
}

int nxbus_publish(nxbus_conn_t *c, const char *topic, const void *data, uint32_t len) {
    if (len > NXB_EVENT_DATA_MAX || (!data && len)) return -NXB_EINVAL;
    uint8_t p[sizeof(nxb_publish_t) + NXB_EVENT_DATA_MAX];
    nxb_publish_t pub;
    bz(&pub, sizeof(pub));
    if (put_text(pub.topic, NXB_NAME_MAX, topic, 0) != 0) return -NXB_EINVAL;
    pub.data_len = len;
    bcopy_(p, &pub, sizeof(pub));
    if (len) bcopy_(p + sizeof(pub), data, len);
    nxb_ok_t ok;
    int r = request(c, NXB_OP_PUBLISH, p, (uint32_t)sizeof(pub) + len, NXB_OP_OK, sizeof(ok), &ok, 0);
    if (r != 0) return r;
    return ok.value > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)ok.value;
}

static int handle_req(nxbus_conn_t *c, uint16_t op, const char *verb, const char *pattern) {
    nxb_handle_t q;
    bz(&q, sizeof(q));
    if (put_text(q.verb, NXB_VERB_MAX, verb, 0) != 0 ||
        put_text(q.pattern, NXB_PATTERN_MAX, pattern, 0) != 0) return -NXB_EINVAL;
    nxb_ok_t ok;
    return request(c, op, &q, sizeof(q), NXB_OP_OK, sizeof(ok), &ok, 0);
}

int nxbus_handle(nxbus_conn_t *c, const char *verb, const char *pattern) {
    return handle_req(c, NXB_OP_HANDLE, verb, pattern);
}

int nxbus_unhandle(nxbus_conn_t *c, const char *verb, const char *pattern) {
    return handle_req(c, NXB_OP_UNHANDLE, verb, pattern);
}

static int streq_install(const char *verb) {
    const char *w = NXB_VERB_INSTALL;
    while (*verb && *verb == *w) { verb++; w++; }
    return *verb == *w;
}

int nxbus_invoke(nxbus_conn_t *c, const char *verb, const char *mime, const char *path) {
    nxb_invoke_t q;
    bz(&q, sizeof(q));
    if (put_text(q.verb, NXB_VERB_MAX, verb, 0) != 0 ||
        put_text(q.mime, NXB_PATTERN_MAX, mime ? mime : "", 1) != 0 ||
        put_text(q.path, NXB_PATH_MAX, path, 0) != 0 || q.path[0] != '/') return -NXB_EINVAL;
    nxb_ok_t ok;
    int r = request(c, NXB_OP_INVOKE, &q, sizeof(q), NXB_OP_OK, sizeof(ok), &ok, 0);
    if (r != 0) return r;
    if (ok.value != NXB_INVOKED_APP && ok.value != NXB_INVOKED_SHELL && ok.value != NXB_INVOKED_SYSTEM)
        return -NXB_EPROTO;
    /* Only the system installer answers "install", and only it says SYSTEM */
    if ((ok.value == NXB_INVOKED_SYSTEM) != streq_install(verb)) return -NXB_EPROTO;
    return (int)ok.value;
}

int nxbus_next(nxbus_conn_t *c, nxbus_event_t *ev, uint32_t timeout_ms) {
    if (!c || !ev) return -NXB_EINVAL;
    if (c->pending_count > 0) {
        *ev = c->pending[c->pending_head];
        c->pending_head = (c->pending_head + 1) % NXBUS_PENDING_MAX;
        c->pending_count--;
        return 1;
    }
    if (c->chan <= 0) return -NXB_EPIPE;
    uint64_t start = nx_gettime();
    for (;;) {
        uint64_t spent = nx_gettime() - start;
        uint64_t left = spent >= timeout_ms ? 0 : timeout_ms - spent;
        nxb_hdr_t rh;
        nx_handle_t rhandle = 0;
        int p = pump_one(c, left, ev, 0, &rh, &rhandle);
        if (p < 0) return p;
        if (p == 1) return 1;
        if (p == 0) return 0;
    }
}

/* ============ Links ============ */

int nxbus_link_send(nx_handle_t link, uint16_t flags, uint32_t id, uint32_t type,
                    const void *data, uint32_t len) {
    if (link <= 0 || id == 0) return -NXB_EINVAL;
    if ((flags & ~NXB_F_ALL) || (flags & NXB_F_SHM)) return -NXB_EINVAL;   /* shm: not in this API yet */
    if ((flags & NXB_F_ERROR) && !(flags & NXB_F_REPLY)) return -NXB_EINVAL;
    if (len > NXB_LINK_DATA_MAX) return -NXB_EMSGSIZE;
    if (!data && len) return -NXB_EINVAL;
    uint8_t msg[NXB_MSG_MAX];
    nxb_hdr_t h;
    h.magic = NXB_MAGIC;
    h.op = NXB_OP_MSG;
    h.flags = flags;
    h.id = id;
    h.len = (uint32_t)sizeof(nxb_msg_t) + len;
    nxb_msg_t m;
    m.type = type;
    m.reserved = 0;
    bcopy_(msg, &h, sizeof(h));
    bcopy_(msg + sizeof(h), &m, sizeof(m));
    if (len) bcopy_(msg + sizeof(h) + sizeof(m), data, len);
    return send_raw(link, msg, (uint32_t)(sizeof(h) + sizeof(m)) + len, 0);
}

int nxbus_link_recv(nx_handle_t link, nxbus_msg_t *out, uint32_t timeout_ms) {
    if (link <= 0 || !out) return -NXB_EINVAL;
    uint8_t buf[NXB_MSG_MAX];
    uint64_t start = nx_gettime();
    for (;;) {
        nx_handle_t hs[NX_CHAN_HANDLES_MAX];
        uint32_t hcount = 0, len = 0;
        int r = recv_raw(link, buf, sizeof(buf), hs, &hcount, &len);
        if (r < 0) return r;
        if (r == 0) {
            uint64_t spent = nx_gettime() - start;
            if (spent >= timeout_ms) return 0;
            int w = wait_on(link, NX_SIGNAL_READABLE | NX_SIGNAL_PEER_CLOSED, timeout_ms - spent, 0);
            if (w < 0) return w;
            if (w == 0) return 0;
            continue;
        }
        nxb_hdr_t h;
        nxb_msg_t m;
        if (hcount != 0 || frame_ok(buf, len, &h) != 0 || h.op != NXB_OP_MSG || h.id == 0 ||
            (h.flags & ~NXB_F_ALL) || (h.flags & NXB_F_SHM) ||
            ((h.flags & NXB_F_ERROR) && !(h.flags & NXB_F_REPLY)) ||
            h.len < sizeof(m) || h.len - sizeof(m) > NXB_LINK_DATA_MAX) {
            close_handles(hs, hcount);
            lg("dropped a malformed link message", 0);
            return -NXB_EPROTO;
        }
        bcopy_(&m, buf + sizeof(h), sizeof(m));
        if (m.reserved != 0) {
            lg("dropped a malformed link message", 0);
            return -NXB_EPROTO;
        }
        bz(out, sizeof(*out));
        out->flags = h.flags;
        out->id = h.id;
        out->type = m.type;
        out->len = h.len - (uint32_t)sizeof(m);
        bcopy_(out->data, buf + sizeof(h) + sizeof(m), out->len);
        return 1;
    }
}
