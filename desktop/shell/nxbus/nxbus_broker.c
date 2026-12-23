/*
 * NXBus broker - inside the desktop process (see nxbus_broker.h)
 *
 * Life of a connection:
 *   accept      the kernel gives the peer PID; the desktop's resolve hook
 *               gives the app id. Both are fixed for the connection's life.
 *   HELLO       version check, WELCOME tells the client who it is
 *   requests    each one is framed (nxb_check_frame), rate limited
 *               (nxb_rate_take), validated, passed through the policy hook
 *               and answered with exactly one reply
 *   close       (exit, crash, violation) the client's services,
 *               subscriptions and handlers go away in the same poll and
 *               every handle the broker held for it is closed
 *
 * The broker never blocks on a client. Replies and events go out with
 * chan.send; when the client's kernel queue is full they wait in a queue of
 * NXB_QUEUE messages per client. Events are dropped oldest first when that
 * queue is full and the next event the client gets carries the number it
 * missed. Replies are never dropped: a client whose queue is full of
 * replies is not reading and is closed.
 *
 * Handles: the only handles the broker ever owns are its port, one channel
 * per connection and, for the length of one CONNECT, the two ends of a new
 * link. Every path below either moves a handle to a client or closes it.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stddef.h>
#include "nxsyscall.h"
#include "nxbus_broker.h"

/* ============ Limits ============ */

#define BB_MSGS_PER_POLL   16           /* requests handled per client per frame */
#define BB_QMSG_MAX        (sizeof(nxb_hdr_t) + sizeof(nxb_intent_t))   /* largest queued message */
#define BB_DROP_LOG_MS     1000u

_Static_assert(sizeof(nxb_hdr_t) + sizeof(nxb_event_t) + NXB_EVENT_DATA_MAX <= BB_QMSG_MAX,
               "queue slot too small for EVENT");
_Static_assert(sizeof(nxb_hdr_t) + sizeof(nxb_welcome_t) <= BB_QMSG_MAX, "queue slot too small for WELCOME");
_Static_assert(1 + NXB_CLIENTS_MAX <= NX_WAIT_ITEMS_MAX, "port and clients fit in one obj.wait");

/* ============ State ============ */

typedef struct {
    uint32_t    len;
    nx_handle_t handle;                 /* moved with the message; 0 = none */
    uint8_t     data[BB_QMSG_MAX];
} bb_qmsg_t;

typedef struct {
    int          used;
    nx_handle_t  chan;
    nxbus_peer_t peer;                  /* verified identity, fixed at accept */
    int          hello;
    int          dead;                  /* chan.send saw the peer gone */
    uint64_t     accepted_ms;
    nxb_rate_t   rate;
    uint64_t     last_invoke_ms;        /* last accepted INVOKE, 0 = none */
    bb_qmsg_t    q[NXB_QUEUE];
    int          qhead, qcount;
    uint32_t     missed;                /* events dropped, not yet reported to the client */
    uint32_t     drop_logged;           /* drops since the last log line */
    uint64_t     drop_log_ms;
} bb_client_t;

typedef struct {
    int                  ready;
    nx_handle_t          port;
    nxbus_broker_hooks_t hooks;
    bb_client_t          clients[NXB_CLIENTS_MAX];
    nxb_tables_t         tables;
    nxbus_hosted_t       hosted[NXB_HOSTED_MAX];    /* services of the desktop itself */
    int                  hosted_count;
    nxbus_broker_stats_t stats;
    uint8_t              rx[NX_CHAN_DATA_MAX];
    nx_handle_t          rx_handles[NX_CHAN_HANDLES_MAX];
    uint8_t              tx[NXB_MSG_MAX];
} bb_state_t;

_Static_assert(sizeof(bb_state_t) <= NXB_BROKER_MEM_MAX, "broker state exceeds its memory limit");

static bb_state_t g_bb;

/* ============ Small helpers ============ */

static void bb_copy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
}

static void bb_zero(void *dst, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++) d[i] = 0;
}

static int bb_streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* ---- Log lines: "[NXBUS] ..." built piece by piece ---- */

static char g_bb_log[256];
static int  g_bb_loglen;

static void bb_lg_str(const char *s) {
    while (s && *s && g_bb_loglen < (int)sizeof(g_bb_log) - 2) g_bb_log[g_bb_loglen++] = *s++;
}

static void bb_lg_dec(int64_t v) {
    char b[24];
    int i = 23;
    int neg = v < 0;
    uint64_t u = neg ? (uint64_t)(-(v + 1)) + 1u : (uint64_t)v;
    b[i] = '\0';
    if (u == 0) b[--i] = '0';
    while (u > 0 && i > 1) { b[--i] = (char)('0' + (int)(u % 10u)); u /= 10u; }
    if (neg) b[--i] = '-';
    bb_lg_str(&b[i]);
}

static void bb_lg_begin(void) { g_bb_loglen = 0; bb_lg_str("[NXBUS] "); }

static void bb_lg_end(void) {
    g_bb_log[g_bb_loglen++] = '\n';
    g_bb_log[g_bb_loglen] = '\0';
    nx_debug_print(g_bb_log);
    g_bb_loglen = 0;
}

/* "PID 12 (/apps/Calculator)", "PID 12 (not identified)" */
static void bb_lg_peer(const nxbus_peer_t *p) {
    bb_lg_str("PID ");
    bb_lg_dec(p ? (int64_t)p->pid : 0);
    if (!p) return;
    if (p->flags & NXB_PEER_IDENTIFIED) { bb_lg_str(" ("); bb_lg_str(p->app_id); bb_lg_str(")"); }
    else bb_lg_str(" (not identified)");
    if (p->flags & NXB_PEER_SYSTEM) bb_lg_str(" [system]");
}

static const char *bb_op_name(int op) {
    switch (op) {
        case NXB_OP_HELLO:       return "HELLO";
        case NXB_OP_REGISTER:    return "REGISTER";
        case NXB_OP_UNREGISTER:  return "UNREGISTER";
        case NXB_OP_LOOKUP:      return "LOOKUP";
        case NXB_OP_CONNECT:     return "CONNECT";
        case NXB_OP_SUBSCRIBE:   return "SUBSCRIBE";
        case NXB_OP_UNSUBSCRIBE: return "UNSUBSCRIBE";
        case NXB_OP_PUBLISH:     return "PUBLISH";
        case NXB_OP_HANDLE:      return "HANDLE";
        case NXB_OP_UNHANDLE:    return "UNHANDLE";
        case NXB_OP_INVOKE:      return "INVOKE";
        default:                 return "op?";
    }
}

static void bb_close(nx_handle_t h) {
    if (h <= 0) return;
    int r = nx_handle_close(h);
    if (r != 0) { bb_lg_begin(); bb_lg_str("handle.close failed: "); bb_lg_dec(r); bb_lg_end(); }
}

static int bb_index(const bb_client_t *c) { return (int)(c - g_bb.clients); }

/* ============ Outbound messages ============ */

static bb_qmsg_t *bb_q_at(bb_client_t *c, int k) { return &c->q[(c->qhead + k) % NXB_QUEUE]; }

static uint16_t bb_q_op(const bb_qmsg_t *q) {
    nxb_hdr_t h;
    bb_copy(&h, q->data, (uint32_t)sizeof(h));
    return h.op;
}

static void bb_q_remove(bb_client_t *c, int k) {
    bb_close(bb_q_at(c, k)->handle);
    for (int i = k; i < c->qcount - 1; i++) *bb_q_at(c, i) = *bb_q_at(c, i + 1);
    c->qcount--;
}

static void bb_note_drop(bb_client_t *c) {
    if (c->missed < 0xFFFFFFFFu) c->missed++;
    c->drop_logged++;
    g_bb.stats.events_dropped++;
    uint64_t now = nx_gettime();
    if (now - c->drop_log_ms >= BB_DROP_LOG_MS) {
        bb_lg_begin(); bb_lg_peer(&c->peer);
        bb_lg_str(" is not reading its events: dropped "); bb_lg_dec(c->drop_logged);
        bb_lg_end();
        c->drop_logged = 0;
        c->drop_log_ms = now;
    }
}

/* chan.send of one message with at most one handle. 0, or a negative errno;
 * the handle has moved only when the result is 0. */
static int bb_raw_send(bb_client_t *c, const void *msg, uint32_t len, nx_handle_t handle) {
    nx_handle_t hs[1];
    nx_chan_msg_t m;
    hs[0] = handle;
    m.data = (uint64_t)(uintptr_t)msg;
    m.handles = handle > 0 ? (uint64_t)(uintptr_t)hs : 0;
    m.data_len = len;
    m.handle_count = handle > 0 ? 1u : 0u;
    m.sender_pid = 0;
    m.flags = 0;
    int r = nx_chan_send(c->chan, &m);
    if (r == -NXB_EPIPE) c->dead = 1;       /* dropped at the end of the poll */
    return r;
}

/* An EVENT is stamped with the client's missed count when it really goes out. */
static void bb_stamp_missed(bb_client_t *c, uint8_t *msg, uint32_t len) {
    if (len < sizeof(nxb_hdr_t) + sizeof(nxb_event_t)) return;
    nxb_event_t ev;
    bb_copy(&ev, msg + sizeof(nxb_hdr_t), (uint32_t)sizeof(ev));
    ev.missed = c->missed;
    bb_copy(msg + sizeof(nxb_hdr_t), &ev, (uint32_t)sizeof(ev));
}

/*
 * Send now, or queue behind what is already waiting.
 * @handle: moved to the client with the message, or closed here on every
 *          path that does not deliver or queue it (0 = none)
 * @return 0 sent or queued, -NXB_EAGAIN the queue is full (not queued),
 *         -NXB_EPIPE the client is gone, another negative errno from chan.send
 */
static int bb_send(bb_client_t *c, void *msg, uint32_t len, nx_handle_t handle) {
    if (!c || !c->used || c->dead || len < sizeof(nxb_hdr_t) || len > BB_QMSG_MAX) {
        bb_close(handle);
        return -NXB_EPIPE;
    }
    nxb_hdr_t h;
    bb_copy(&h, msg, (uint32_t)sizeof(h));
    int is_event = (h.op == NXB_OP_EVENT);
    if (c->qcount == 0) {
        if (is_event) bb_stamp_missed(c, (uint8_t *)msg, len);
        int r = bb_raw_send(c, msg, len, handle);
        if (r == 0) {
            if (is_event) c->missed = 0;
            return 0;
        }
        if (r != -NXB_EAGAIN) {
            if (r != -NXB_EPIPE) {
                bb_lg_begin(); bb_lg_str("chan.send to "); bb_lg_peer(&c->peer);
                bb_lg_str(" failed: "); bb_lg_dec(r); bb_lg_end();
            }
            bb_close(handle);
            return r;
        }
    }
    if (c->qcount >= NXB_QUEUE) {
        /* Make room by dropping the oldest queued EVENT, if there is one */
        int victim = -1;
        for (int k = 0; k < c->qcount && victim < 0; k++) {
            if (bb_q_op(bb_q_at(c, k)) == NXB_OP_EVENT) victim = k;
        }
        if (victim < 0) {
            if (is_event) bb_note_drop(c);          /* only replies queued: drop the new event */
            bb_close(handle);
            return -NXB_EAGAIN;
        }
        bb_q_remove(c, victim);
        bb_note_drop(c);
    }
    bb_qmsg_t *q = bb_q_at(c, c->qcount);
    q->len = len;
    q->handle = handle;
    bb_copy(q->data, msg, len);
    c->qcount++;
    return 0;
}

static void bb_flush(bb_client_t *c) {
    while (c->used && !c->dead && c->qcount > 0) {
        bb_qmsg_t *q = bb_q_at(c, 0);
        int is_event = (bb_q_op(q) == NXB_OP_EVENT);
        if (is_event) bb_stamp_missed(c, q->data, q->len);
        int r = bb_raw_send(c, q->data, q->len, q->handle);
        if (r == -NXB_EAGAIN) return;
        if (r == 0) {
            if (is_event) c->missed = 0;
        } else {
            bb_close(q->handle);                    /* undeliverable: it did not move */
        }
        q->handle = 0;
        c->qhead = (c->qhead + 1) % NXB_QUEUE;
        c->qcount--;
    }
}

/* Start a message in g_bb.tx: header, then `payload` zeroed bytes. Returns
 * the payload pointer. payload <= NXB_PAYLOAD_MAX by construction. */
static void *bb_tx_begin(uint16_t op, uint32_t id, uint32_t payload) {
    nxb_hdr_t h;
    h.magic = NXB_MAGIC;
    h.op = op;
    h.flags = 0;
    h.id = id;
    h.len = payload;
    bb_zero(g_bb.tx, (uint32_t)sizeof(g_bb.tx));
    bb_copy(g_bb.tx, &h, (uint32_t)sizeof(h));
    return g_bb.tx + sizeof(h);
}

/* ============ Connections ============ */

static uint16_t bb_min16(uint16_t a, uint16_t b) { return a < b ? a : b; }

static void bb_disconnect(bb_client_t *c, const char *why) {
    if (!c || !c->used) return;
    int ns = 0, nu = 0, nh = 0;
    (void)nxb_tables_drop_client(&g_bb.tables, bb_index(c), &ns, &nu, &nh);
    for (int k = 0; k < c->qcount; k++) bb_close(bb_q_at(c, k)->handle);
    bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" disconnected ("); bb_lg_str(why);
    bb_lg_str("): removed "); bb_lg_dec(ns); bb_lg_str(" service(s), ");
    bb_lg_dec(nu); bb_lg_str(" subscription(s), "); bb_lg_dec(nh); bb_lg_str(" handler(s)");
    bb_lg_end();
    bb_close(c->chan);
    if (g_bb.hooks.closed) g_bb.hooks.closed(&c->peer, g_bb.hooks.ctx);
    bb_zero(c, (uint32_t)sizeof(*c));
}

static void bb_violation(bb_client_t *c, int v) {
    g_bb.stats.violations++;
    bb_lg_begin(); bb_lg_str("protocol violation by "); bb_lg_peer(&c->peer);
    bb_lg_str(": "); bb_lg_str(nxb_violation_str(v));
    bb_lg_end();
    bb_disconnect(c, "protocol violation");
}

/* A reply. A client whose queue has no room for it is not reading: closed.
 * Returns 0 when the client is still connected. */
static int bb_reply(bb_client_t *c, uint32_t len, nx_handle_t handle) {
    int r = bb_send(c, g_bb.tx, len, handle);
    if (r == -NXB_EAGAIN) {
        bb_violation(c, NXB_V_STUCK);
        return -1;
    }
    return 0;
}

static int bb_reply_ok(bb_client_t *c, uint32_t id, uint32_t value) {
    nxb_ok_t *ok = (nxb_ok_t *)bb_tx_begin(NXB_OP_OK, id, (uint32_t)sizeof(nxb_ok_t));
    ok->value = value;
    return bb_reply(c, (uint32_t)(sizeof(nxb_hdr_t) + sizeof(nxb_ok_t)), 0);
}

static int bb_reply_error(bb_client_t *c, uint32_t id, uint16_t op, int32_t code) {
    nxb_error_t *e = (nxb_error_t *)bb_tx_begin(NXB_OP_ERROR, id, (uint32_t)sizeof(nxb_error_t));
    e->code = code;
    e->op = op;
    return bb_reply(c, (uint32_t)(sizeof(nxb_hdr_t) + sizeof(nxb_error_t)), 0);
}

static void bb_accept(void) {
    for (int guard = 0; guard < NX_PORT_BACKLOG; guard++) {
        uint32_t pid = 0;
        nx_handle_t h = nx_port_accept(g_bb.port, &pid);
        if (h == -NXB_EAGAIN) return;
        if (h <= 0) {
            bb_lg_begin(); bb_lg_str("port.accept failed: "); bb_lg_dec(h); bb_lg_end();
            return;
        }
        bb_client_t *c = NULL;
        int same_pid = 0;
        for (int i = 0; i < NXB_CLIENTS_MAX; i++) {
            if (!g_bb.clients[i].used) { if (!c) c = &g_bb.clients[i]; continue; }
            if (g_bb.clients[i].peer.pid == pid) same_pid++;
        }
        if (!c || same_pid >= NXB_CONNS_PER_PID) {
            bb_lg_begin(); bb_lg_str("refused PID "); bb_lg_dec(pid);
            bb_lg_str(c ? ": too many connections from this process" : ": too many connections");
            bb_lg_end();
            bb_close(h);
            continue;
        }
        bb_zero(c, (uint32_t)sizeof(*c));
        c->used = 1;
        c->chan = h;
        c->accepted_ms = nx_gettime();
        c->peer.pid = pid;
        if (g_bb.hooks.resolve) {
            g_bb.hooks.resolve(&c->peer, g_bb.hooks.ctx);
            /* The hook is the desktop's own code; its answer is still cleaned */
            c->peer.pid = pid;
            c->peer.flags &= NXB_PEER_FLAGS_ALL;
            c->peer.app_id[NXB_APPID_MAX - 1] = '\0';
            if (c->peer.app_id[0] == '\0') c->peer.flags &= ~NXB_PEER_IDENTIFIED;
            if (!(c->peer.flags & NXB_PEER_IDENTIFIED)) bb_zero(c->peer.app_id, NXB_APPID_MAX);
        }
        bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" connected"); bb_lg_end();
    }
}

/* ============ Policy ============ */

/* Ask the policy; a denial is counted and audit-logged. 1 = allowed. */
static int bb_allowed(bb_client_t *c, int op, const char *target) {
    int ok;
    if (g_bb.hooks.allow) ok = g_bb.hooks.allow(&c->peer, op, target, g_bb.hooks.ctx);
    else ok = nxb_default_allow(&c->peer, op, target, &g_bb.tables);
    if (ok) return 1;
    g_bb.stats.denied++;
    bb_lg_begin(); bb_lg_str("denied: "); bb_lg_peer(&c->peer); bb_lg_str(" ");
    bb_lg_str(bb_op_name(op)); bb_lg_str(" "); bb_lg_str(target);
    bb_lg_end();
    return 0;
}

int nxbus_broker_default_allow(const nxbus_peer_t *caller, int op, const char *target) {
    return nxb_default_allow(caller, op, target, &g_bb.tables);
}

/* The desktop's own service of this name, or NULL. */
static const nxbus_hosted_t *bb_hosted(const char *name) {
    for (int i = 0; i < g_bb.hosted_count; i++)
        if (bb_streq(g_bb.hosted[i].name, name)) return &g_bb.hosted[i];
    return NULL;
}

/* ============ Requests ============ */

static void bb_req_hello(bb_client_t *c, const nxb_hdr_t *h, const nxb_hello_t *m) {
    if (m->major != NXB_PROTO_MAJOR || m->reserved != 0) {
        bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" HELLO refused: protocol ");
        bb_lg_dec(m->major); bb_lg_str(", reserved field "); bb_lg_dec(m->reserved); bb_lg_end();
        nxb_error_t *e = (nxb_error_t *)bb_tx_begin(NXB_OP_ERROR, h->id, (uint32_t)sizeof(nxb_error_t));
        e->code = -NXB_EINVAL;
        e->op = NXB_OP_HELLO;
        /* stays readable after the close */
        (void)bb_raw_send(c, g_bb.tx, (uint32_t)(sizeof(nxb_hdr_t) + sizeof(nxb_error_t)), 0);
        bb_disconnect(c, "HELLO refused");
        return;
    }
    c->hello = 1;
    nxb_welcome_t *w = (nxb_welcome_t *)bb_tx_begin(NXB_OP_WELCOME, h->id, (uint32_t)sizeof(nxb_welcome_t));
    w->major = NXB_PROTO_MAJOR;
    w->minor = bb_min16(m->minor, (uint16_t)NXB_PROTO_MINOR);
    w->event_data_max = NXB_EVENT_DATA_MAX;
    w->self = c->peer;
    w->services_max = NXB_SERVICES_PER_CLIENT;
    w->subs_max = NXB_SUBS_PER_CLIENT;
    w->handlers_max = NXB_HANDLERS_PER_CLIENT;
    (void)bb_reply(c, (uint32_t)(sizeof(nxb_hdr_t) + sizeof(nxb_welcome_t)), 0);
}

static void bb_req_register(bb_client_t *c, const nxb_hdr_t *h, const nxb_name_req_t *m) {
    char name[NXB_NAME_MAX];
    if (m->reserved != 0 || (m->flags & ~NXB_SVC_FLAGS_ALL) || nxb_name_check(m->name, name, 0) != 0) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EINVAL);
        return;
    }
    if (!bb_allowed(c, NXB_OP_REGISTER, name)) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EPERM);
        return;
    }
    int r = bb_hosted(name) ? -NXB_EEXIST
                            : nxb_service_add(&g_bb.tables, bb_index(c), &c->peer, name, m->flags);
    bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" REGISTER "); bb_lg_str(name);
    bb_lg_str((m->flags & NXB_SVC_PUBLIC) ? " public" : " private");
    if (r != 0) { bb_lg_str(" refused: "); bb_lg_dec(r); }
    bb_lg_end();
    if (r != 0) (void)bb_reply_error(c, h->id, h->op, r);
    else (void)bb_reply_ok(c, h->id, 0);
}

static void bb_req_unregister(bb_client_t *c, const nxb_hdr_t *h, const nxb_name_req_t *m) {
    char name[NXB_NAME_MAX];
    if (m->reserved != 0 || m->flags != 0 || nxb_name_check(m->name, name, 0) != 0) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EINVAL);
        return;
    }
    int r = nxb_service_remove(&g_bb.tables, bb_index(c), name);
    if (r != 0) { (void)bb_reply_error(c, h->id, h->op, r); return; }
    bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" UNREGISTER "); bb_lg_str(name); bb_lg_end();
    (void)bb_reply_ok(c, h->id, 0);
}

/*
 * LOOKUP and CONNECT of a service the desktop hosts.
 * @return 1 when the request named one (it has been answered), 0 otherwise
 */
static int bb_try_hosted(bb_client_t *c, const nxb_hdr_t *h, const nxb_name_req_t *m) {
    char name[NXB_NAME_MAX];
    if (m->reserved != 0 || m->flags != 0 || nxb_name_check(m->name, name, 0) != 0) return 0;
    const nxbus_hosted_t *s = bb_hosted(name);
    if (!s) return 0;
    if (!s->allow(&c->peer, s->ctx)) {
        g_bb.stats.denied++;
        bb_lg_begin(); bb_lg_str("denied: "); bb_lg_peer(&c->peer); bb_lg_str(" ");
        bb_lg_str(bb_op_name(h->op)); bb_lg_str(" "); bb_lg_str(name); bb_lg_end();
        (void)bb_reply_error(c, h->id, h->op, -NXB_ENOENT);
        return 1;
    }
    nx_handle_t ends[2] = { 0, 0 };
    if (h->op == NXB_OP_CONNECT) {
        int r = (int)syscall2(SYS_CHAN_CREATE, (int64_t)(uintptr_t)ends, 0);
        if (r != 0 || ends[0] <= 0 || ends[1] <= 0) {
            bb_lg_begin(); bb_lg_str("chan.create for CONNECT failed: "); bb_lg_dec(r); bb_lg_end();
            if (r == 0) { bb_close(ends[0]); bb_close(ends[1]); }
            (void)bb_reply_error(c, h->id, h->op, -NXB_ENOMEM);
            return 1;
        }
        r = s->accept(&c->peer, ends[1], s->ctx);
        if (r != 0) {
            bb_close(ends[0]);
            bb_close(ends[1]);
            (void)bb_reply_error(c, h->id, h->op, -NXB_EAGAIN);
            return 1;
        }
        bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" CONNECT "); bb_lg_str(name);
        bb_lg_str(" -> desktop"); bb_lg_end();
    }
    uint16_t op = h->op == NXB_OP_CONNECT ? NXB_OP_CONNECTED : NXB_OP_FOUND;
    nxb_found_t *f = (nxb_found_t *)bb_tx_begin(op, h->id, (uint32_t)sizeof(nxb_found_t));
    f->owner.flags = NXB_PEER_SYSTEM;       /* PID 0, as for events the desktop publishes */
    (void)bb_reply(c, (uint32_t)(sizeof(nxb_hdr_t) + sizeof(nxb_found_t)), ends[0]);
    return 1;
}

/* LOOKUP and CONNECT share the checks. A service the caller may not see
 * is answered like one that does not exist. NULL after the ERROR. */
static const nxb_service_t *bb_visible_service(bb_client_t *c, const nxb_hdr_t *h,
                                               const nxb_name_req_t *m, char name[NXB_NAME_MAX]) {
    if (m->reserved != 0 || m->flags != 0 || nxb_name_check(m->name, name, 0) != 0) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EINVAL);
        return NULL;
    }
    if (!bb_allowed(c, h->op, name)) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_ENOENT);
        return NULL;
    }
    const nxb_service_t *s = nxb_service_find(&g_bb.tables, name);
    if (!s) (void)bb_reply_error(c, h->id, h->op, -NXB_ENOENT);
    return s;
}

static void bb_req_lookup(bb_client_t *c, const nxb_hdr_t *h, const nxb_name_req_t *m) {
    if (bb_try_hosted(c, h, m)) return;
    char name[NXB_NAME_MAX];
    const nxb_service_t *s = bb_visible_service(c, h, m, name);
    if (!s) return;
    nxb_found_t *f = (nxb_found_t *)bb_tx_begin(NXB_OP_FOUND, h->id, (uint32_t)sizeof(nxb_found_t));
    f->owner = s->owner;
    f->svc_flags = s->flags;
    (void)bb_reply(c, (uint32_t)(sizeof(nxb_hdr_t) + sizeof(nxb_found_t)), 0);
}

/*
 * CONNECT: make a channel, give one end to the service's owner with the
 * caller's verified identity (INCOMING), the other to the caller
 * (CONNECTED). After that the two talk without the broker.
 */
static void bb_req_connect(bb_client_t *c, const nxb_hdr_t *h, const nxb_name_req_t *m) {
    if (bb_try_hosted(c, h, m)) return;
    char name[NXB_NAME_MAX];
    const nxb_service_t *s = bb_visible_service(c, h, m, name);
    if (!s) return;
    if (s->client < 0 || s->client >= NXB_CLIENTS_MAX) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_ENOENT);
        return;
    }
    bb_client_t *o = &g_bb.clients[s->client];
    if (!o->used || o->dead) { (void)bb_reply_error(c, h->id, h->op, -NXB_ENOENT); return; }
    /* The owner must take the link now: an introduction is never queued,
     * so a service that is not reading cannot pile up channels here. */
    if (o->qcount != 0) { (void)bb_reply_error(c, h->id, h->op, -NXB_EAGAIN); return; }

    nx_handle_t ends[2] = { 0, 0 };
    int r = (int)syscall2(SYS_CHAN_CREATE, (int64_t)(uintptr_t)ends, 0);
    if (r != 0 || ends[0] <= 0 || ends[1] <= 0) {
        bb_lg_begin(); bb_lg_str("chan.create for CONNECT failed: "); bb_lg_dec(r); bb_lg_end();
        if (r == 0) { bb_close(ends[0]); bb_close(ends[1]); }
        (void)bb_reply_error(c, h->id, h->op, -NXB_ENOMEM);
        return;
    }

    nxbus_peer_t owner = s->owner;
    uint32_t svc_flags = s->flags;

    nxb_incoming_t *in = (nxb_incoming_t *)bb_tx_begin(NXB_OP_INCOMING, 0, (uint32_t)sizeof(nxb_incoming_t));
    in->caller = c->peer;
    bb_copy(in->service, name, NXB_NAME_MAX);
    r = bb_raw_send(o, g_bb.tx, (uint32_t)(sizeof(nxb_hdr_t) + sizeof(nxb_incoming_t)), ends[1]);
    if (r != 0) {
        bb_close(ends[0]);
        bb_close(ends[1]);
        (void)bb_reply_error(c, h->id, h->op, r == -NXB_EAGAIN ? -NXB_EAGAIN : -NXB_ENOENT);
        return;
    }

    bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" CONNECT "); bb_lg_str(name);
    bb_lg_str(" -> "); bb_lg_peer(&owner); bb_lg_end();

    nxb_found_t *f = (nxb_found_t *)bb_tx_begin(NXB_OP_CONNECTED, h->id, (uint32_t)sizeof(nxb_found_t));
    f->owner = owner;
    f->svc_flags = svc_flags;
    /* ends[0] moves to the caller or is closed by bb_send; the owner then
     * sees the link's peer closed, which is the right outcome. */
    (void)bb_reply(c, (uint32_t)(sizeof(nxb_hdr_t) + sizeof(nxb_found_t)), ends[0]);
}

static void bb_req_subscribe(bb_client_t *c, const nxb_hdr_t *h, const nxb_name_req_t *m) {
    char pat[NXB_NAME_MAX];
    if (m->reserved != 0 || m->flags != 0 || nxb_name_check(m->name, pat, 1) != 0) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EINVAL);
        return;
    }
    if (h->op == NXB_OP_UNSUBSCRIBE) {
        int r = nxb_sub_remove(&g_bb.tables, bb_index(c), pat);
        if (r != 0) (void)bb_reply_error(c, h->id, h->op, r);
        else (void)bb_reply_ok(c, h->id, 0);
        return;
    }
    if (!bb_allowed(c, NXB_OP_SUBSCRIBE, pat)) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EPERM);
        return;
    }
    int r = nxb_sub_add(&g_bb.tables, bb_index(c), pat);
    if (r != 0) (void)bb_reply_error(c, h->id, h->op, r);
    else (void)bb_reply_ok(c, h->id, 0);
}

/* Deliver one event to every subscriber that may see it. The EVENT is
 * built in a local buffer because bb_send stamps it per client. Returns
 * the number of clients it was sent or queued to. */
static uint32_t bb_fan_out(const char *topic, const nxb_service_t *owner, const nxbus_peer_t *publisher,
                           const uint8_t *data, uint32_t len) {
    uint8_t msg[sizeof(nxb_hdr_t) + sizeof(nxb_event_t) + NXB_EVENT_DATA_MAX];
    nxb_hdr_t h;
    nxb_event_t ev;
    uint32_t total = (uint32_t)(sizeof(h) + sizeof(ev)) + len;
    if (len > NXB_EVENT_DATA_MAX) return 0;
    bb_zero(&ev, (uint32_t)sizeof(ev));
    h.magic = NXB_MAGIC;
    h.op = NXB_OP_EVENT;
    h.flags = 0;
    h.id = 0;
    h.len = (uint32_t)sizeof(ev) + len;
    for (uint32_t i = 0; i < NXB_NAME_MAX - 1 && topic[i]; i++) ev.topic[i] = topic[i];
    ev.data_len = len;
    ev.publisher_pid = publisher ? publisher->pid : 0;
    ev.publisher_flags = publisher ? publisher->flags : NXB_PEER_SYSTEM;
    bb_copy(msg, &h, (uint32_t)sizeof(h));
    if (len > 0 && data) bb_copy(msg + sizeof(h) + sizeof(ev), data, len);

    uint32_t reached = 0;
    for (int i = 0; i < NXB_CLIENTS_MAX; i++) {
        bb_client_t *s = &g_bb.clients[i];
        if (!s->used || s->dead || !s->hello) continue;
        if (!nxb_sub_wants(&g_bb.tables, i, topic)) continue;
        if (!nxb_event_visible(owner, &s->peer)) continue;
        bb_copy(msg + sizeof(h), &ev, (uint32_t)sizeof(ev));    /* missed = 0 again */
        if (bb_send(s, msg, total, 0) == 0) reached++;
    }
    return reached;
}

static void bb_req_publish(bb_client_t *c, const nxb_hdr_t *h, const uint8_t *payload) {
    nxb_publish_t p;
    char topic[NXB_NAME_MAX];
    bb_copy(&p, payload, (uint32_t)sizeof(p));
    /* nxb_check_frame has checked data_len against hdr.len and the limit */
    if (p.reserved != 0 || p.data_len > NXB_EVENT_DATA_MAX || nxb_name_check(p.topic, topic, 0) != 0) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EINVAL);
        return;
    }
    /* Only the owner of the topic's prefix publishes it: the caller must
     * have registered the service the topic lies under. */
    const nxb_service_t *owner = nxb_topic_owner(&g_bb.tables, topic);
    if (!owner || owner->client != bb_index(c)) {
        g_bb.stats.denied++;
        bb_lg_begin(); bb_lg_str("denied: "); bb_lg_peer(&c->peer); bb_lg_str(" PUBLISH ");
        bb_lg_str(topic); bb_lg_str(" (not the owner of the topic)"); bb_lg_end();
        (void)bb_reply_error(c, h->id, h->op, -NXB_EPERM);
        return;
    }
    if (!bb_allowed(c, NXB_OP_PUBLISH, topic)) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EPERM);
        return;
    }
    nxbus_peer_t pub = c->peer;
    uint32_t id = h->id;
    uint32_t reached = bb_fan_out(topic, owner, &pub, payload + sizeof(p), p.data_len);
    if (c->used) (void)bb_reply_ok(c, id, reached);
}

static void bb_req_handle(bb_client_t *c, const nxb_hdr_t *h, const nxb_handle_t *m) {
    char verb[NXB_VERB_MAX], pat[NXB_PATTERN_MAX];
    if (m->reserved != 0 || m->flags != 0 || nxb_verb_check(m->verb, verb) != 0 ||
        nxb_pattern_check(m->pattern, pat) != 0) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EINVAL);
        return;
    }
    if (h->op == NXB_OP_UNHANDLE) {
        int r = nxb_handler_remove(&g_bb.tables, bb_index(c), verb, pat);
        if (r != 0) (void)bb_reply_error(c, h->id, h->op, r);
        else (void)bb_reply_ok(c, h->id, 0);
        return;
    }
    if (!bb_allowed(c, NXB_OP_HANDLE, verb)) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EPERM);
        return;
    }
    int replaced = -1;
    int r = nxb_handler_add(&g_bb.tables, bb_index(c), (c->peer.flags & NXB_PEER_IDENTIFIED) != 0,
                            verb, pat, &replaced);
    bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" HANDLE "); bb_lg_str(verb); bb_lg_str(" ");
    bb_lg_str(pat);
    if (r < 0) { bb_lg_str(" refused: "); bb_lg_dec(r); }
    if (r == 1 && replaced >= 0 && replaced < NXB_CLIENTS_MAX) {
        bb_lg_str(" (replaces the handler of "); bb_lg_peer(&g_bb.clients[replaced].peer); bb_lg_str(")");
    }
    bb_lg_end();
    if (r < 0) (void)bb_reply_error(c, h->id, h->op, r);
    else (void)bb_reply_ok(c, h->id, 0);
}

static void bb_req_invoke(bb_client_t *c, const nxb_hdr_t *h, const nxb_invoke_t *m) {
    char verb[NXB_VERB_MAX], mime[NXB_PATTERN_MAX], path[NXB_PATH_MAX];
    if (m->reserved != 0 || m->flags != 0 || nxb_verb_check(m->verb, verb) != 0 ||
        nxb_mime_check(m->mime, mime) != 0 || nxb_path_check(m->path, path) != 0) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EINVAL);
        return;
    }
    uint64_t now = nx_gettime();
    if (c->last_invoke_ms && now - c->last_invoke_ms < NXB_INVOKE_INTERVAL_MS) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EAGAIN);
        return;
    }
    if (!bb_allowed(c, NXB_OP_INVOKE, verb)) {
        (void)bb_reply_error(c, h->id, h->op, -NXB_EPERM);
        return;
    }
    c->last_invoke_ms = now ? now : 1;

    /* The system's own verbs: no app handler is ever asked */
    if (nxb_verb_is_system(verb)) {
        bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" INVOKE "); bb_lg_str(verb);
        if (bb_streq(verb, NXB_VERB_INSTALL)) { bb_lg_str(" "); bb_lg_str(path); }
        bb_lg_str(" -> desktop"); bb_lg_end();
        int r = g_bb.hooks.system_verb ? g_bb.hooks.system_verb(&c->peer, verb, path, g_bb.hooks.ctx)
                                       : -NXB_ENOEXEC;
        if (r != 0) {
            bb_lg_begin(); bb_lg_str("  refused: "); bb_lg_dec(r); bb_lg_end();
            (void)bb_reply_error(c, h->id, h->op, r < 0 ? r : -NXB_EINVAL);
        } else {
            (void)bb_reply_ok(c, h->id, NXB_INVOKED_SYSTEM);
        }
        return;
    }

    const nxb_handler_t *hd = nxb_handler_find(&g_bb.tables, verb, path, mime);
    if (hd && hd->client >= 0 && hd->client < NXB_CLIENTS_MAX && g_bb.clients[hd->client].used &&
        !g_bb.clients[hd->client].dead) {
        bb_client_t *t = &g_bb.clients[hd->client];
        nxbus_peer_t target = t->peer;
        uint32_t id = h->id;
        uint16_t op = h->op;
        nxb_intent_t *in = (nxb_intent_t *)bb_tx_begin(NXB_OP_INTENT, 0, (uint32_t)sizeof(nxb_intent_t));
        in->caller = c->peer;
        bb_copy(in->verb, verb, NXB_VERB_MAX);
        bb_copy(in->mime, mime, NXB_PATTERN_MAX);
        bb_copy(in->path, path, NXB_PATH_MAX);
        int r = bb_send(t, g_bb.tx, (uint32_t)(sizeof(nxb_hdr_t) + sizeof(nxb_intent_t)), 0);
        bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" INVOKE "); bb_lg_str(verb); bb_lg_str(" ");
        bb_lg_str(path); bb_lg_str(" -> "); bb_lg_peer(&target);
        if (r != 0) { bb_lg_str(" failed: "); bb_lg_dec(r); }
        bb_lg_end();
        if (r != 0) (void)bb_reply_error(c, id, op, r == -NXB_EAGAIN ? -NXB_EAGAIN : -NXB_ENOEXEC);
        else (void)bb_reply_ok(c, id, NXB_INVOKED_APP);
        return;
    }

    if (bb_streq(verb, "open") && g_bb.hooks.open_path) {
        bb_lg_begin(); bb_lg_peer(&c->peer); bb_lg_str(" INVOKE open "); bb_lg_str(path);
        bb_lg_str(" -> shell"); bb_lg_end();
        int r = g_bb.hooks.open_path(&c->peer, path, g_bb.hooks.ctx);
        if (r != 0) {
            bb_lg_begin(); bb_lg_str("  refused by the shell: "); bb_lg_dec(r); bb_lg_end();
            (void)bb_reply_error(c, h->id, h->op, r < 0 ? r : -NXB_EINVAL);
        } else {
            (void)bb_reply_ok(c, h->id, NXB_INVOKED_SHELL);
        }
        return;
    }
    (void)bb_reply_error(c, h->id, h->op, -NXB_ENOEXEC);
}

/* Handle queued requests of one client (bounded per frame). */
static void bb_serve(bb_client_t *c) {
    for (int n = 0; n < BB_MSGS_PER_POLL && c->used && !c->dead; n++) {
        nx_chan_msg_t m;
        m.data = (uint64_t)(uintptr_t)g_bb.rx;
        m.handles = (uint64_t)(uintptr_t)g_bb.rx_handles;
        m.data_len = sizeof(g_bb.rx);
        m.handle_count = NX_CHAN_HANDLES_MAX;
        m.sender_pid = 0;
        m.flags = 0;
        int r = nx_chan_recv(c->chan, &m);
        if (r == -NXB_EAGAIN) return;
        if (r == -NXB_EPIPE) { bb_disconnect(c, "client closed its connection"); return; }
        if (r != 0) {
            bb_lg_begin(); bb_lg_str("chan.recv from "); bb_lg_peer(&c->peer);
            bb_lg_str(" failed: "); bb_lg_dec(r); bb_lg_end();
            bb_disconnect(c, "receive failed");
            return;
        }
        /* No request carries a handle. Whatever came is closed at once so a
         * client cannot fill the desktop's handle table. */
        uint32_t hc = m.handle_count <= NX_CHAN_HANDLES_MAX ? m.handle_count : NX_CHAN_HANDLES_MAX;
        for (uint32_t i = 0; i < hc; i++) bb_close(g_bb.rx_handles[i]);

        nxb_hdr_t h;
        uint32_t len = m.data_len <= sizeof(g_bb.rx) ? m.data_len : 0;
        int v = nxb_check_frame(g_bb.rx, len, m.handle_count, c->hello, &h);
        if (v != NXB_FRAME_OK) { bb_violation(c, v); return; }

        g_bb.stats.requests++;
        int rt = nxb_rate_take(&c->rate, nx_gettime());
        if (rt < 0) { bb_violation(c, NXB_V_FLOOD); return; }
        if (rt == 0) {
            if (bb_reply_error(c, h.id, h.op, -NXB_EAGAIN) != 0) return;
            continue;
        }

        const uint8_t *p = g_bb.rx + sizeof(nxb_hdr_t);
        switch (h.op) {
            case NXB_OP_HELLO:       bb_req_hello(c, &h, (const nxb_hello_t *)(const void *)p); break;
            case NXB_OP_REGISTER:    bb_req_register(c, &h, (const nxb_name_req_t *)(const void *)p); break;
            case NXB_OP_UNREGISTER:  bb_req_unregister(c, &h, (const nxb_name_req_t *)(const void *)p); break;
            case NXB_OP_LOOKUP:      bb_req_lookup(c, &h, (const nxb_name_req_t *)(const void *)p); break;
            case NXB_OP_CONNECT:     bb_req_connect(c, &h, (const nxb_name_req_t *)(const void *)p); break;
            case NXB_OP_SUBSCRIBE:
            case NXB_OP_UNSUBSCRIBE: bb_req_subscribe(c, &h, (const nxb_name_req_t *)(const void *)p); break;
            case NXB_OP_PUBLISH:     bb_req_publish(c, &h, p); break;
            case NXB_OP_HANDLE:
            case NXB_OP_UNHANDLE:    bb_req_handle(c, &h, (const nxb_handle_t *)(const void *)p); break;
            case NXB_OP_INVOKE:      bb_req_invoke(c, &h, (const nxb_invoke_t *)(const void *)p); break;
            default:                 break;     /* nxb_check_frame admits requests only */
        }
    }
}

/* ============ Public entry points ============ */

int nxbus_broker_init(const nxbus_broker_hooks_t *hooks) {
    if (g_bb.ready) return 0;
    bb_zero(&g_bb, (uint32_t)sizeof(g_bb));
    nxb_tables_init(&g_bb.tables);
    if (hooks) g_bb.hooks = *hooks;
    nx_handle_t p = nx_port_listen(NXB_PORT_NAME);
    if (p <= 0) {
        bb_lg_begin(); bb_lg_str("cannot listen on " NXB_PORT_NAME ": "); bb_lg_dec(p);
        bb_lg_str("; apps cannot reach each other or system services"); bb_lg_end();
        return p < 0 ? p : -NXB_EINVAL;
    }
    g_bb.port = p;
    g_bb.ready = 1;
    bb_lg_begin(); bb_lg_str("listening on " NXB_PORT_NAME ", protocol ");
    bb_lg_dec(NXB_PROTO_MAJOR); bb_lg_str("."); bb_lg_dec(NXB_PROTO_MINOR);
    bb_lg_str(g_bb.hooks.allow ? ", policy: embedder" : ", policy: built-in");
    bb_lg_end();
    return 0;
}

void nxbus_broker_shutdown(void) {
    if (!g_bb.ready) return;
    for (int i = 0; i < NXB_CLIENTS_MAX; i++) {
        if (g_bb.clients[i].used) bb_disconnect(&g_bb.clients[i], "broker shutdown");
    }
    bb_close(g_bb.port);
    g_bb.port = 0;
    g_bb.ready = 0;
    bb_lg_begin(); bb_lg_str("stopped"); bb_lg_end();
}

void nxbus_broker_poll(void) {
    if (!g_bb.ready) return;
    nx_wait_item_t items[1 + NXB_CLIENTS_MAX];
    int who[1 + NXB_CLIENTS_MAX];
    uint32_t n = 0;
    items[n].handle = g_bb.port;
    items[n].signals = NX_SIGNAL_READABLE;
    items[n].observed = 0;
    items[n].reserved = 0;
    who[n++] = -1;
    for (int i = 0; i < NXB_CLIENTS_MAX; i++) {
        if (!g_bb.clients[i].used) continue;
        items[n].handle = g_bb.clients[i].chan;
        items[n].signals = NX_SIGNAL_READABLE | NX_SIGNAL_PEER_CLOSED;
        items[n].observed = 0;
        items[n].reserved = 0;
        who[n++] = i;
    }
    int ready = nx_obj_wait(items, n, 0);
    if (ready == -NXB_ETIMEDOUT) ready = 0;         /* nothing ready: the usual case */
    if (ready < 0) {
        static int s_logged;
        if (!s_logged) { s_logged = 1; bb_lg_begin(); bb_lg_str("obj.wait failed: "); bb_lg_dec(ready); bb_lg_end(); }
        return;
    }
    if (ready > 0) {
        for (uint32_t k = 0; k < n; k++) {
            if (!(items[k].observed & items[k].signals)) continue;
            if (who[k] < 0) { bb_accept(); continue; }
            bb_client_t *c = &g_bb.clients[who[k]];
            if (!c->used || c->chan != items[k].handle) continue;
            bb_serve(c);    /* drains messages first; PEER_CLOSED then shows as -EPIPE */
        }
    }
    uint64_t now = nx_gettime();
    for (int i = 0; i < NXB_CLIENTS_MAX; i++) {
        bb_client_t *c = &g_bb.clients[i];
        if (!c->used) continue;
        if (c->dead) { bb_disconnect(c, "client closed its connection"); continue; }
        if (!c->hello && now - c->accepted_ms >= NXB_HELLO_TIMEOUT_MS) {
            bb_disconnect(c, "no HELLO");
            continue;
        }
        bb_flush(c);
        if (c->dead) bb_disconnect(c, "client closed its connection");
    }
}

int nxbus_broker_host(const nxbus_hosted_t *svc) {
    if (!g_bb.ready) return -NXB_EPIPE;
    if (!svc || !svc->name || !svc->allow || !svc->accept) return -NXB_EINVAL;
    char in[NXB_NAME_MAX], name[NXB_NAME_MAX];
    uint32_t n = 0;
    while (n < NXB_NAME_MAX - 1 && svc->name[n]) { in[n] = svc->name[n]; n++; }
    if (svc->name[n] != '\0') return -NXB_EINVAL;
    for (; n < NXB_NAME_MAX; n++) in[n] = '\0';
    if (nxb_name_check(in, name, 0) != 0 || nxb_name_space(name) != NXB_NS_SYS) return -NXB_EINVAL;
    if (bb_hosted(name) || nxb_service_find(&g_bb.tables, name)) return -NXB_EEXIST;
    if (g_bb.hosted_count >= NXB_HOSTED_MAX) return -NXB_ENOMEM;
    g_bb.hosted[g_bb.hosted_count++] = *svc;
    bb_lg_begin(); bb_lg_str("the desktop offers "); bb_lg_str(name); bb_lg_end();
    return 0;
}

int nxbus_broker_publish(const char *topic, const void *data, uint32_t len) {
    if (!g_bb.ready) return -NXB_EPIPE;
    if (!topic || len > NXB_EVENT_DATA_MAX || (len > 0 && !data)) return -NXB_EINVAL;
    char in[NXB_NAME_MAX], checked[NXB_NAME_MAX];
    uint32_t n = 0;
    while (n < NXB_NAME_MAX - 1 && topic[n]) { in[n] = topic[n]; n++; }
    if (topic[n] != '\0') return -NXB_EINVAL;       /* too long */
    for (uint32_t i = n; i < NXB_NAME_MAX; i++) in[i] = '\0';
    if (nxb_name_check(in, checked, 0) != 0 || nxb_name_space(checked) != NXB_NS_SYS) return -NXB_EINVAL;
    return (int)bb_fan_out(checked, NULL, NULL, (const uint8_t *)data, len);
}

void nxbus_broker_stats(nxbus_broker_stats_t *out) {
    if (!out) return;
    *out = g_bb.stats;
    out->clients = out->services = out->subscriptions = out->handlers = out->queued = 0;
    for (int i = 0; i < NXB_CLIENTS_MAX; i++) {
        if (!g_bb.clients[i].used) continue;
        out->clients++;
        out->queued += (uint32_t)g_bb.clients[i].qcount;
    }
    for (int i = 0; i < NXB_SERVICES_MAX; i++) if (g_bb.tables.services[i].used) out->services++;
    for (int i = 0; i < NXB_SUBS_MAX; i++) if (g_bb.tables.subs[i].used) out->subscriptions++;
    for (int i = 0; i < NXB_HANDLERS_MAX; i++) if (g_bb.tables.handlers[i].used) out->handlers++;
}
