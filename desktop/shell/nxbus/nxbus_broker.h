/*
 * NXBus broker - app to app and app to system messaging, inside the desktop
 *
 * Spec: docs/desktop/proposals/nxbus.md (requested by the project owner on
 * 2026-11-30). Listens on port "nx.bus" and speaks NXBus protocol 1.0
 * (sdk/nxbus/nxbus_proto.h): a service registry, introductions (the broker
 * makes a channel and hands one end to each app, then is out of the way),
 * publish/subscribe topics and "open with" intents.
 *
 * The shell calls nxbus_broker_poll once per frame, next to nxserver_poll.
 * Nothing here blocks, allocates or draws: all state is static and bounded
 * (NXB_BROKER_MEM_MAX), and every send is chan.send, which never blocks.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXBUS_BROKER_H
#define NXBUS_BROKER_H

#include <stdint.h>
#include "nxbus_check.h"
#include "nx_ipc.h"

/* Upper bound of the broker's static state, checked at compile time. */
#define NXB_BROKER_MEM_MAX     (256u * 1024u)

/* A connection that has not sent HELLO after this long is closed. */
#define NXB_HELLO_TIMEOUT_MS   5000u

typedef struct {
    /*
     * Who is this PID? Called once per connection, at accept. peer->pid is
     * set; the hook fills peer->app_id (the image path the desktop started
     * for that PID) and peer->flags (NXB_PEER_IDENTIFIED, NXB_PEER_SYSTEM)
     * when it knows, and leaves them alone when it does not. The broker
     * NUL-terminates and masks what comes back. NULL: nobody is identified.
     */
    void (*resolve)(nxbus_peer_t *peer, void *ctx);

    /*
     * The policy: every REGISTER, LOOKUP, CONNECT, SUBSCRIBE, PUBLISH,
     * HANDLE and INVOKE asks it (see nxb_allow_fn in nxbus_check.h). NULL:
     * the built-in policy. A hook that only wants to add rules calls
     * nxbus_broker_default_allow first.
     */
    nxb_allow_fn allow;

    /*
     * INVOKE "open" with no registered handler: open the checked path the
     * way the shell would. 0, or a negative NXB_E* code that goes back to
     * the caller. NULL: such an INVOKE gets -NXB_ENOEXEC.
     */
    int (*open_path)(const nxbus_peer_t *caller, const char *path, void *ctx);

    /*
     * INVOKE of a system verb (nxb_verb_is_system: "install", "store-keys",
     * "store-catalogue"): never routed to an app handler; the verb and the
     * checked path go here. 0 when the system took the request, or a
     * negative NXB_E* code. NULL: -NXB_ENOEXEC.
     */
    int (*system_verb)(const nxbus_peer_t *caller, const char *verb, const char *path, void *ctx);

    /*
     * A connection resolve was called for has closed (any reason). The
     * desktop uses it to stop trusting the PID's identity once the process
     * holds no connection. NULL: nothing to do.
     */
    void (*closed)(const nxbus_peer_t *peer, void *ctx);
    void *ctx;              /* passed to every hook */
} nxbus_broker_hooks_t;

typedef struct {
    uint32_t clients;       /* open connections */
    uint32_t services;
    uint32_t subscriptions;
    uint32_t handlers;
    uint32_t queued;        /* messages held for clients that are not reading */
    uint64_t requests;      /* since init */
    uint64_t denied;        /* refused by the policy or a reserved name */
    uint64_t violations;    /* connections closed for a protocol violation */
    uint64_t events_dropped;
} nxbus_broker_stats_t;

/*
 * Listen on "nx.bus". Call once, after nxserver_init. hooks may be NULL
 * (all defaults); it is copied. On failure the reason is logged, the
 * desktop keeps running without the bus, and every other call does nothing.
 * @return 0, or a negative errno
 */
int nxbus_broker_init(const nxbus_broker_hooks_t *hooks);

/* Once per frame: accept connections, answer requests (a bounded number
 * per client), deliver queued messages, drop dead connections. */
void nxbus_broker_poll(void);

/*
 * Publish a system event from the desktop itself ("sys.appearance.changed").
 * topic must be a valid "sys." topic; data may be NULL when len is 0.
 * @return subscribers reached (>= 0), -NXB_EINVAL, or -NXB_EPIPE when the
 *         broker is not listening
 */
int nxbus_broker_publish(const char *topic, const void *data, uint32_t len);

/*
 * A service the desktop itself offers. A CONNECT to its name makes a link
 * as for an app's service, and the desktop keeps one end.
 *   allow   may this process connect (and learn that the name exists)? It
 *           alone decides: the policy hook and App Permissions are not
 *           asked. A refused caller gets -NXB_ENOENT, and the refusal is
 *           logged and counted.
 *   accept  take the desktop's end of the link. 0: the callee owns the
 *           handle. Anything else: the broker closes both ends and answers
 *           -NXB_EAGAIN.
 */
#define NXB_HOSTED_MAX  4
typedef struct {
    const char *name;       /* a valid "sys." name; the string must stay valid */
    int (*allow)(const nxbus_peer_t *caller, void *ctx);
    int (*accept)(const nxbus_peer_t *caller, nx_handle_t link, void *ctx);
    void *ctx;
} nxbus_hosted_t;
/*
 * Offer a service (copied). Nobody can REGISTER the name afterwards.
 * @return 0, -NXB_EINVAL (NULL, a bad name or a missing callback),
 *         -NXB_EEXIST (the name is taken), -NXB_ENOMEM (NXB_HOSTED_MAX),
 *         -NXB_EPIPE (the broker is not listening)
 */
int nxbus_broker_host(const nxbus_hosted_t *svc);

/* The built-in policy, for hooks that extend it. */
int nxbus_broker_default_allow(const nxbus_peer_t *caller, int op, const char *target);

/* Counters for Settings and tests. out may not be NULL. */
void nxbus_broker_stats(nxbus_broker_stats_t *out);

/* Close every connection and the port. The broker can be started again. */
void nxbus_broker_shutdown(void);

#endif /* NXBUS_BROKER_H */
