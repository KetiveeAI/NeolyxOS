/*
 * libnxbus - app to app messaging for NeolyxOS apps (client side)
 *
 * Spec: docs/desktop/proposals/nxbus.md. Wire format: nxbus_proto.h.
 *
 * An app opens one connection to the bus broker (port "nx.bus", inside the
 * desktop). Through it the app can:
 *   - register a service name others can find ("user.notes.sync"),
 *   - connect to a service: the broker makes a private channel (a "link")
 *     between the two apps and steps out of the way,
 *   - publish events on topics under a service it owns, and subscribe to
 *     topics of others,
 *   - handle and invoke "open with" intents ("open" a ".txt" path).
 *
 * The broker tells each side who the other is (PID and, when the desktop
 * started it, the program path). A client never states its own identity.
 *
 * Every request call waits for its reply (at most NXBUS_REPLY_TIMEOUT_MS).
 * Events, intents and incoming links that arrive meanwhile are kept (up to
 * NXBUS_PENDING_MAX) and returned by nxbus_next().
 *
 * Freestanding, no libc, no allocation; one nxbus_conn_t per thread.
 * Results are 0 / a positive count, or a negative NXB_E* code
 * (nxbus_proto.h) or kernel errno.
 *
 * Build with -I<root>/sdk/nxbus -I<root>/desktop/include
 * -I<root>/kernel/include/core and link libnxbus.a.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXBUS_H
#define NXBUS_H

#include <stdint.h>
#include <stddef.h>
#include "nxbus_proto.h"
#include "nx_ipc.h"

#define NXBUS_REPLY_TIMEOUT_MS  2000u
#define NXBUS_PENDING_MAX       8

/* What nxbus_next() returns */
typedef enum {
    NXBUS_EV_NONE = 0,
    NXBUS_EV_EVENT,         /* a published event: topic, data */
    NXBUS_EV_INCOMING,      /* another app connected to a service of ours: link, peer, name */
    NXBUS_EV_INTENT         /* an intent we handle: peer, verb, mime, path */
} nxbus_ev_kind_t;

typedef struct {
    nxbus_ev_kind_t kind;
    nxbus_peer_t    peer;                       /* INCOMING, INTENT: the other app; EVENT: pid/flags of the publisher */
    nx_handle_t     link;                       /* INCOMING: the new link (the receiver owns it) */
    char            name[NXB_NAME_MAX];         /* EVENT: topic. INCOMING: our service name */
    char            verb[NXB_VERB_MAX];         /* INTENT */
    char            mime[NXB_PATTERN_MAX];      /* INTENT */
    char            path[NXB_PATH_MAX];         /* INTENT, checked by the broker */
    uint32_t        missed;                     /* EVENT: events dropped before this one */
    uint32_t        data_len;                   /* EVENT */
    uint8_t         data[NXB_EVENT_DATA_MAX];   /* EVENT */
} nxbus_event_t;

typedef struct {
    nx_handle_t   chan;                         /* 0 when closed */
    uint32_t      next_id;
    nxbus_peer_t  self;                         /* who the broker says we are */
    int           pending_count, pending_head;
    nxbus_event_t pending[NXBUS_PENDING_MAX];
    uint32_t      pending_dropped;              /* parked messages lost to a full queue */
    uint8_t       buf[NXB_MSG_MAX];
} nxbus_conn_t;

/* Connect to the broker and say HELLO. 0, -ENOENT (no broker), or another
 * negative code. On failure c is left closed. */
int  nxbus_open(nxbus_conn_t *c);
/* Close the connection (the broker then forgets our services, subscriptions
 * and handlers). Links already made stay open: close them yourself. */
void nxbus_close(nxbus_conn_t *c);

int nxbus_register(nxbus_conn_t *c, const char *name, uint32_t svc_flags);
int nxbus_unregister(nxbus_conn_t *c, const char *name);
/* owner may be NULL */
int nxbus_lookup(nxbus_conn_t *c, const char *name, nxbus_peer_t *owner);
/* On success *link is a channel to the service's owner (close it when done). */
int nxbus_connect(nxbus_conn_t *c, const char *name, nx_handle_t *link, nxbus_peer_t *owner);
int nxbus_subscribe(nxbus_conn_t *c, const char *pattern);
int nxbus_unsubscribe(nxbus_conn_t *c, const char *pattern);
/* Returns the number of subscribers reached (>= 0). */
int nxbus_publish(nxbus_conn_t *c, const char *topic, const void *data, uint32_t len);
int nxbus_handle(nxbus_conn_t *c, const char *verb, const char *pattern);
int nxbus_unhandle(nxbus_conn_t *c, const char *verb, const char *pattern);
/* Returns NXB_INVOKED_APP, NXB_INVOKED_SHELL or, for the
 * system's own verbs (nxb_verb_is_system), NXB_INVOKED_SYSTEM. mime may be NULL. */
int nxbus_invoke(nxbus_conn_t *c, const char *verb, const char *mime, const char *path);

/*
 * Next event, intent or incoming link: parked ones first, then whatever
 * arrives within timeout_ms (0 = do not wait). 1 with *ev filled, 0 when
 * nothing came, or a negative code (-NXB_EPIPE: the broker is gone).
 */
int nxbus_next(nxbus_conn_t *c, nxbus_event_t *ev, uint32_t timeout_ms);

/* ---- Links (app to app, the broker is not involved) ---- */

typedef struct {
    uint16_t flags;         /* NXB_F_* */
    uint32_t id;            /* the sender's request id, or the id a reply answers */
    uint32_t type;
    uint32_t len;           /* bytes in data */
    uint8_t  data[NXB_LINK_DATA_MAX];
} nxbus_msg_t;

/* Send one message (no shared memory). id must not be 0. len <= NXB_LINK_DATA_MAX. */
int nxbus_link_send(nx_handle_t link, uint16_t flags, uint32_t id, uint32_t type,
                    const void *data, uint32_t len);
/*
 * Receive one message within timeout_ms. 1 with *m filled, 0 on timeout,
 * -NXB_EPIPE when the other app closed the link, -NXB_EPROTO for a
 * malformed message (it is discarded; handles that came with it are closed).
 */
int nxbus_link_recv(nx_handle_t link, nxbus_msg_t *m, uint32_t timeout_ms);

#endif /* NXBUS_H */
