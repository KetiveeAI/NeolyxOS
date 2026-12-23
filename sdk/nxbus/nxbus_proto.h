/*
 * NXBus protocol 1.0 - wire format
 *
 * Spec: docs/desktop/proposals/nxbus.md (requested by the project owner on
 * 2026-11-30). Shared by the broker inside the desktop
 * (desktop/shell/nxbus) and the client library (sdk/nxbus/nxbus.c).
 *
 * Two kinds of channel carry these messages:
 *   - a broker connection: port.connect("nx.bus"). Requests go to the
 *     broker, replies and events come back.
 *   - a link: a channel between two apps that the broker created for a
 *     CONNECT. Only NXB_OP_MSG travels on it; the broker never sees it.
 *
 * Every message starts with nxb_hdr_t. Fixed-width little-endian fields,
 * natural alignment with no implicit padding (each struct has a size
 * assert). Reserved fields and unknown flag bits must be 0. Text fields are
 * NUL-terminated inside their fixed size with the rest zeroed.
 *
 * A client never states who it is. The broker takes the PID from
 * port.accept and the app id from the desktop, and puts both in every
 * message that tells one app about another (nxbus_peer_t).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXBUS_PROTO_H
#define NXBUS_PROTO_H

#include <stdint.h>

#define NXB_PORT_NAME          "nx.bus"
#define NXB_MAGIC              0x3142584Eu      /* bytes "NXB1"; the digit is the major version */
#define NXB_PROTO_MAJOR        1
#define NXB_PROTO_MINOR        0

/* ---- Limits (enforced by the broker; the client library checks the same
 * values before sending) ---- */
#define NXB_MSG_MAX            1024     /* one message, header included (NX_CHAN_DATA_MAX) */
#define NXB_NAME_MAX           64       /* service name, topic or pattern, NUL included */
#define NXB_APPID_MAX          48       /* app id, NUL included */
#define NXB_VERB_MAX           16       /* intent verb, NUL included */
#define NXB_PATTERN_MAX        32       /* intent pattern or MIME type, NUL included */
#define NXB_PATH_MAX           256      /* intent path, NUL included */
#define NXB_EVENT_DATA_MAX     256      /* bytes of data in one published event */
#define NXB_CLIENTS_MAX        24       /* broker connections */
#define NXB_CONNS_PER_PID      2        /* broker connections of one process */
#define NXB_SERVICES_MAX       64       /* registered services, all apps */
#define NXB_SERVICES_PER_CLIENT 8
#define NXB_SUBS_MAX           128      /* subscriptions, all apps */
#define NXB_SUBS_PER_CLIENT    16
#define NXB_HANDLERS_MAX       32       /* intent handlers, all apps */
#define NXB_HANDLERS_PER_CLIENT 8
#define NXB_QUEUE              16       /* messages the broker holds for a client that is not reading */
#define NXB_RATE_BURST         64       /* requests a client may send at once */
#define NXB_RATE_PER_SEC       32       /* requests per second after the burst */
#define NXB_RATE_STRIKES       256      /* refused requests in a row before the connection is closed */
#define NXB_INVOKE_INTERVAL_MS 500u     /* one INVOKE per client in this time */
#define NXB_SHM_LEN_MAX        (64ULL << 20)    /* bytes one link message may refer to (NX_SHM_SIZE_MAX) */

/* ---- Error codes (ERROR.code is the negative value; kernel errno numbers) ---- */
#define NXB_EPERM              1        /* refused by the policy, or the name is reserved */
#define NXB_ENOENT             2        /* no such service, subscription, handler or path */
#define NXB_ENOEXEC            8        /* INVOKE: nothing handles it */
#define NXB_EAGAIN             11       /* rate limit, or the other side cannot take a message now */
#define NXB_ENOMEM             12       /* a broker table is full */
#define NXB_EEXIST             17       /* the name is registered already */
#define NXB_EINVAL             22       /* bad name, topic, verb, pattern, path, flags or size */
#define NXB_EMFILE             24       /* this client's own limit is reached */
#define NXB_EPIPE              32       /* the connection or link is gone */
#define NXB_EPROTO             71       /* the other side sent something malformed */
#define NXB_EMSGSIZE           90       /* does not fit in one message */
#define NXB_ETIMEDOUT          110      /* no answer in time */

/* ---- Message header ---- */
typedef struct {
    uint32_t magic;         /* NXB_MAGIC */
    uint16_t op;            /* NXB_OP_* */
    uint16_t flags;         /* broker connection: 0. Link: NXB_F_* */
    uint32_t id;            /* request id chosen by the sender, never 0; a reply
                             * echoes it; events carry 0 */
    uint32_t len;           /* payload bytes after this header */
} nxb_hdr_t;
_Static_assert(sizeof(nxb_hdr_t) == 16, "nxb_hdr_t is 16 bytes");

#define NXB_PAYLOAD_MAX        (NXB_MSG_MAX - 16)

/* Requests: client to broker */
#define NXB_OP_HELLO           0x0001   /* nxb_hello_t        reply WELCOME */
#define NXB_OP_REGISTER        0x0002   /* nxb_name_req_t     reply OK */
#define NXB_OP_UNREGISTER      0x0003   /* nxb_name_req_t     reply OK */
#define NXB_OP_LOOKUP          0x0004   /* nxb_name_req_t     reply FOUND */
#define NXB_OP_CONNECT         0x0005   /* nxb_name_req_t     reply CONNECTED + 1 handle */
#define NXB_OP_SUBSCRIBE       0x0006   /* nxb_name_req_t     reply OK */
#define NXB_OP_UNSUBSCRIBE     0x0007   /* nxb_name_req_t     reply OK */
#define NXB_OP_PUBLISH         0x0008   /* nxb_publish_t+data reply OK (value = subscribers reached) */
#define NXB_OP_HANDLE          0x0009   /* nxb_handle_t       reply OK */
#define NXB_OP_UNHANDLE        0x000A   /* nxb_handle_t       reply OK */
#define NXB_OP_INVOKE          0x000B   /* nxb_invoke_t       reply OK (value = NXB_INVOKED_*) */
#define NXB_OP_REQ_FIRST       NXB_OP_HELLO
#define NXB_OP_REQ_LAST        NXB_OP_INVOKE

/* Replies: broker to client, id = the request's id. Every request gets
 * exactly one reply: its own reply type, or ERROR. */
#define NXB_OP_WELCOME         0x0080   /* nxb_welcome_t */
#define NXB_OP_OK              0x0081   /* nxb_ok_t */
#define NXB_OP_ERROR           0x0082   /* nxb_error_t */
#define NXB_OP_FOUND           0x0083   /* nxb_found_t */
#define NXB_OP_CONNECTED       0x0084   /* nxb_found_t + 1 handle (the link) */

/* Events: broker to client, id = 0 */
#define NXB_OP_INCOMING        0x00C0   /* nxb_incoming_t + 1 handle (the link) */
#define NXB_OP_EVENT           0x00C1   /* nxb_event_t + data */
#define NXB_OP_INTENT          0x00C2   /* nxb_intent_t */

/* Link messages: app to app */
#define NXB_OP_MSG             0x0100   /* nxb_msg_t [+ nxb_shm_ref_t] + data */

/* hdr.flags on a link */
#define NXB_F_REPLY            0x0001u  /* answers the request with the same id */
#define NXB_F_ERROR            0x0002u  /* with REPLY: msg.type is a negative error code */
#define NXB_F_SHM              0x0004u  /* nxb_shm_ref_t follows nxb_msg_t; exactly 1 handle */
#define NXB_F_ONEWAY           0x0008u  /* no reply is expected */
#define NXB_F_ALL              0x000Fu

/* ---- Identity, as the broker verified it ---- */
#define NXB_PEER_IDENTIFIED    0x1u     /* app_id names the program the desktop started for this PID */
#define NXB_PEER_SYSTEM        0x2u     /* the desktop says it is a system process */
#define NXB_PEER_FLAGS_ALL     0x3u

typedef struct {
    uint32_t pid;                       /* from port.accept */
    uint32_t flags;                     /* NXB_PEER_* */
    char     app_id[NXB_APPID_MAX];     /* image path such as "/apps/Calculator"; "" when not identified */
} nxbus_peer_t;
_Static_assert(sizeof(nxbus_peer_t) == 56, "nxbus_peer_t layout");

/* ---- Payloads ---- */

typedef struct {
    uint16_t major;         /* NXB_PROTO_MAJOR */
    uint16_t minor;         /* highest minor the client speaks */
    uint32_t reserved;      /* must be 0 (there is no field for a PID or a name) */
} nxb_hello_t;
_Static_assert(sizeof(nxb_hello_t) == 8, "nxb_hello_t layout");

typedef struct {
    uint16_t     major;
    uint16_t     minor;             /* min(client minor, broker minor) */
    uint32_t     event_data_max;    /* NXB_EVENT_DATA_MAX */
    nxbus_peer_t self;              /* who the broker says you are */
    uint32_t     services_max;      /* per client */
    uint32_t     subs_max;          /* per client */
    uint32_t     handlers_max;      /* per client */
    uint32_t     reserved;
} nxb_welcome_t;
_Static_assert(sizeof(nxb_welcome_t) == 80, "nxb_welcome_t layout");

/* REGISTER flags */
#define NXB_SVC_PUBLIC         0x1u     /* any app may look it up, connect and get its events */
#define NXB_SVC_FLAGS_ALL      0x1u

typedef struct {
    uint32_t flags;         /* REGISTER: NXB_SVC_*. Others: 0 */
    uint32_t reserved;
    char     name[NXB_NAME_MAX];    /* service name, topic, or subscription pattern */
} nxb_name_req_t;
_Static_assert(sizeof(nxb_name_req_t) == 72, "nxb_name_req_t layout");

typedef struct {
    uint32_t value;         /* PUBLISH: subscribers reached. INVOKE: NXB_INVOKED_*. Others: 0 */
    uint32_t reserved;
} nxb_ok_t;
_Static_assert(sizeof(nxb_ok_t) == 8, "nxb_ok_t layout");

#define NXB_INVOKED_APP        1u       /* an app's handler got the INTENT */
#define NXB_INVOKED_SHELL      2u       /* no handler; the shell opened the path */
#define NXB_INVOKED_SYSTEM     3u       /* a system verb (nxb_verb_is_system): the desktop took the request */

/* INVOKE verb served by the system itself, never by an app's handler: the
 * path is an .nxpkg file; the desktop verifies it and asks the user
 * before installing it (docs/desktop/proposals/nxbus.md, "Installing apps") */
#define NXB_VERB_INSTALL       "install"
/* The path is a key list or a catalogue of the store; the desktop checks it
 * and keeps it when it is correctly signed and newer
 * (docs/desktop/proposals/store-client.md, section 6) */
#define NXB_VERB_STORE_KEYS      "store-keys"
#define NXB_VERB_STORE_CATALOGUE "store-catalogue"

/* 1 for a verb the system itself serves. @verb: NUL-terminated, lower case */
static inline int nxb_verb_is_system(const char *verb) {
    static const char *const names[3] = { NXB_VERB_INSTALL, NXB_VERB_STORE_KEYS, NXB_VERB_STORE_CATALOGUE };
    for (int i = 0; verb && i < 3; i++) {
        const char *a = verb, *b = names[i];
        while (*a && *a == *b) { a++; b++; }
        if (*a == *b) return 1;
    }
    return 0;
}

typedef struct {
    int32_t  code;          /* negative NXB_E* */
    uint16_t op;            /* the request's op */
    uint16_t reserved;
} nxb_error_t;
_Static_assert(sizeof(nxb_error_t) == 8, "nxb_error_t layout");

typedef struct {            /* FOUND and CONNECTED */
    nxbus_peer_t owner;     /* the service's owner */
    uint32_t     svc_flags; /* NXB_SVC_* */
    uint32_t     reserved;
} nxb_found_t;
_Static_assert(sizeof(nxb_found_t) == 64, "nxb_found_t layout");

typedef struct {
    nxbus_peer_t caller;    /* who asked to connect */
    char         service[NXB_NAME_MAX];
} nxb_incoming_t;
_Static_assert(sizeof(nxb_incoming_t) == 120, "nxb_incoming_t layout");

typedef struct {
    char     topic[NXB_NAME_MAX];
    uint32_t data_len;      /* 0..NXB_EVENT_DATA_MAX; hdr.len = sizeof(nxb_publish_t) + data_len */
    uint32_t reserved;
    /* data follows */
} nxb_publish_t;
_Static_assert(sizeof(nxb_publish_t) == 72, "nxb_publish_t layout");

typedef struct {
    char     topic[NXB_NAME_MAX];
    uint32_t data_len;
    uint32_t missed;            /* events dropped for this client since the last one it got */
    uint32_t publisher_pid;     /* 0: the desktop itself */
    uint32_t publisher_flags;   /* NXB_PEER_* */
    /* data follows */
} nxb_event_t;
_Static_assert(sizeof(nxb_event_t) == 80, "nxb_event_t layout");

typedef struct {            /* HANDLE and UNHANDLE */
    uint32_t flags;         /* 0 */
    uint32_t reserved;
    char     verb[NXB_VERB_MAX];        /* "open", "edit", ...: a-z 0-9 - */
    char     pattern[NXB_PATTERN_MAX];  /* ".txt" (extension), "text/plain" (MIME) or "*" */
} nxb_handle_t;
_Static_assert(sizeof(nxb_handle_t) == 56, "nxb_handle_t layout");

typedef struct {
    uint32_t flags;         /* 0 */
    uint32_t reserved;
    char     verb[NXB_VERB_MAX];
    char     mime[NXB_PATTERN_MAX];     /* "" when the caller does not know the type */
    char     path[NXB_PATH_MAX];        /* absolute path */
} nxb_invoke_t;
_Static_assert(sizeof(nxb_invoke_t) == 312, "nxb_invoke_t layout");

typedef struct {
    nxbus_peer_t caller;
    char         verb[NXB_VERB_MAX];
    char         mime[NXB_PATTERN_MAX];
    char         path[NXB_PATH_MAX];    /* checked by the broker */
} nxb_intent_t;
_Static_assert(sizeof(nxb_intent_t) == 360, "nxb_intent_t layout");

/* ---- Link messages ---- */

typedef struct {
    uint32_t type;          /* meaning belongs to the two apps; with
                             * NXB_F_REPLY | NXB_F_ERROR: a negative error code */
    uint32_t reserved;
} nxb_msg_t;
_Static_assert(sizeof(nxb_msg_t) == 8, "nxb_msg_t layout");

/*
 * Large data: the message carries one shared-memory handle and says which
 * bytes of the object are meant. The sender passes a duplicate with READ,
 * MAP and TRANSFER rights only; the receiver maps it read-only, checks
 * offset + length against the object size the kernel reports, and never
 * trusts the numbers before that check.
 */
typedef struct {
    uint64_t offset;        /* first byte inside the object */
    uint64_t length;        /* 1..NXB_SHM_LEN_MAX */
} nxb_shm_ref_t;
_Static_assert(sizeof(nxb_shm_ref_t) == 16, "nxb_shm_ref_t layout");

#define NXB_LINK_DATA_MAX      (NXB_PAYLOAD_MAX - 8)        /* 1000 */
#define NXB_LINK_SHM_DATA_MAX  (NXB_LINK_DATA_MAX - 16)     /* 984 */

_Static_assert(sizeof(nxb_event_t) + NXB_EVENT_DATA_MAX <= NXB_PAYLOAD_MAX, "EVENT fits in one message");
_Static_assert(sizeof(nxb_intent_t) <= NXB_PAYLOAD_MAX, "INTENT fits in one message");

#endif /* NXBUS_PROTO_H */
