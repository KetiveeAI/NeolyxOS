/*
 * NXBus broker - message checks, routing tables and the default policy
 *
 * Pure functions: no syscalls, no shell state and no clock of their own
 * (the caller passes the time). Every rule of
 * docs/desktop/proposals/nxbus.md ("Errors and limits", "Security model")
 * is therefore checked the same way in the desktop and in
 * tests/host/nxbus_check_test.c.
 *
 * A "client" here is the broker's connection slot index
 * (0..NXB_CLIENTS_MAX-1).
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXBUS_CHECK_H
#define NXBUS_CHECK_H

#include <stdint.h>
#include "../../../sdk/nxbus/nxbus_proto.h"

/* ============ Framing ============ */

/* Protocol violations: the connection is closed with the reason logged.
 * 0 means the frame is well formed. */
typedef enum {
    NXB_FRAME_OK = 0,
    NXB_V_SHORT,            /* shorter than the header */
    NXB_V_MAGIC,            /* not NXB_MAGIC */
    NXB_V_LEN,              /* hdr.len differs from the bytes received */
    NXB_V_OP,               /* unknown op, or a reply or event op sent to the broker */
    NXB_V_FLAGS,            /* hdr.flags not 0 */
    NXB_V_ID,               /* request id 0 */
    NXB_V_SIZE,             /* length does not match the op's struct */
    NXB_V_HANDLES,          /* a handle came with a request */
    NXB_V_BEFORE_HELLO,     /* anything other than HELLO first */
    NXB_V_HELLO_TWICE,      /* a second HELLO */
    NXB_V_FLOOD,            /* kept sending while rate limited */
    NXB_V_STUCK,            /* does not read its replies */
    NXB_V_COUNT
} nxb_violation_t;

/* Short reason for the log. Never NULL. */
const char *nxb_violation_str(int v);

/*
 * Check one received request's framing.
 * @data, @data_len: the bytes received (data may be NULL only if data_len 0)
 * @handle_count:    handles that came with it
 * @hello_done:      nonzero once HELLO was accepted on this connection
 * @hdr_out:         a copy of the header when the result is NXB_FRAME_OK (may be NULL)
 * @return NXB_FRAME_OK or an nxb_violation_t
 */
int nxb_check_frame(const void *data, uint32_t data_len, uint32_t handle_count,
                    int hello_done, nxb_hdr_t *hdr_out);

/* ============ Text fields ============ */
/* Each check copies a valid field to out with the rest zeroed and returns
 * 0, or returns -NXB_EINVAL and leaves out untouched. in and out may not
 * be NULL (-NXB_EINVAL). */

/*
 * Service name or topic: 2 to 8 segments of a-z 0-9 _ - joined by ".",
 * at most NXB_NAME_MAX - 1 bytes, NUL inside the field. With
 * allow_wildcard a last segment "*" is accepted (subscription pattern
 * "sys.media.*": that name and everything under it).
 */
int nxb_name_check(const char in[NXB_NAME_MAX], char out[NXB_NAME_MAX], int allow_wildcard);

/* Verb: 1 to 15 bytes of a-z 0-9 -. */
int nxb_verb_check(const char in[NXB_VERB_MAX], char out[NXB_VERB_MAX]);

/* Handler pattern: "*", an extension (".txt": a dot and 1 to 15 bytes of
 * a-z 0-9 _ + -) or a MIME type ("text/plain"). */
int nxb_pattern_check(const char in[NXB_PATTERN_MAX], char out[NXB_PATTERN_MAX]);

/* INVOKE MIME hint: "" or a MIME type (type "/" subtype, a-z 0-9 . + -). */
int nxb_mime_check(const char in[NXB_PATTERN_MAX], char out[NXB_PATTERN_MAX]);

/* Path: the rules of the window protocol's SHELL_OPEN (absolute, valid
 * UTF-8, no control characters or backslash, no empty, "." or ".."
 * component; a trailing "/" is allowed). */
int nxb_path_check(const char in[NXB_PATH_MAX], char out[NXB_PATH_MAX]);

/* Extension of a checked path's last component, lower-cased, with its dot
 * (".txt"); "" when it has none, it is longer than 15 bytes, or it has
 * other characters than a pattern allows. Always NUL-terminates ext. */
void nxb_path_ext(const char *path, char ext[NXB_PATTERN_MAX]);

/* Namespaces: the first segment of a name */
#define NXB_NS_OTHER   0
#define NXB_NS_SYS     1    /* "sys."  system processes */
#define NXB_NS_APP     2    /* "app.<app name>."  the identified app of that name */
#define NXB_NS_USER    3    /* "user." anyone; nothing about the owner is verified */
int nxb_name_space(const char *name);

/* 1 when name is prefix itself or lies under it ("a.b" and "a.b.c" for
 * prefix "a.b"; not "a.bc"). NULL arguments give 0. */
int nxb_name_under(const char *name, const char *prefix);

/* App name of an app id: the last path component, ASCII lower-cased
 * ("/apps/Calculator" gives "calculator"). 0, or -NXB_EINVAL when the id is
 * empty, too long or has a character a name segment cannot hold. */
int nxb_app_name(const char *app_id, char out[NXB_APPID_MAX]);

/* ============ Rate limit ============ */

typedef struct {
    uint32_t started;       /* 0 until the first call */
    uint32_t tokens;        /* requests that may pass now */
    uint64_t last_ms;       /* time the tokens were last topped up */
    uint32_t strikes;       /* refused requests since the last one that passed */
} nxb_rate_t;

/*
 * Account one request at time now_ms (token bucket: NXB_RATE_BURST,
 * refilled at NXB_RATE_PER_SEC).
 * @return 1 handle it, 0 refuse it (-NXB_EAGAIN to the client), -1 the
 *         client ignored NXB_RATE_STRIKES refusals in a row: close it
 */
int nxb_rate_take(nxb_rate_t *r, uint64_t now_ms);

/* ============ Routing tables ============ */

typedef struct {
    int          used;
    int          client;
    uint32_t     flags;             /* NXB_SVC_* */
    nxbus_peer_t owner;             /* copied at REGISTER */
    char         name[NXB_NAME_MAX];
} nxb_service_t;

typedef struct {
    int  used;
    int  client;
    char pattern[NXB_NAME_MAX];
} nxb_sub_t;

typedef struct {
    int  used;
    int  client;
    int  identified;                /* the owner had NXB_PEER_IDENTIFIED */
    char verb[NXB_VERB_MAX];
    char pattern[NXB_PATTERN_MAX];
} nxb_handler_t;

typedef struct {
    nxb_service_t services[NXB_SERVICES_MAX];
    nxb_sub_t     subs[NXB_SUBS_MAX];
    nxb_handler_t handlers[NXB_HANDLERS_MAX];
} nxb_tables_t;

void nxb_tables_init(nxb_tables_t *t);

/* All arguments are checked: NULL tables or text, or a client outside
 * 0..NXB_CLIENTS_MAX-1, give -NXB_EINVAL. Names must have passed their
 * nxb_*_check. */

/* 0, -NXB_EEXIST (any client has the name), -NXB_EMFILE (the client has
 * NXB_SERVICES_PER_CLIENT), -NXB_ENOMEM (table full). */
int nxb_service_add(nxb_tables_t *t, int client, const nxbus_peer_t *owner,
                    const char *name, uint32_t flags);
/* 0, or -NXB_ENOENT when the client has no such service. */
int nxb_service_remove(nxb_tables_t *t, int client, const char *name);
const nxb_service_t *nxb_service_find(const nxb_tables_t *t, const char *name);
/* The registered service whose name is the longest one that topic lies
 * under, or NULL. It owns the topic. */
const nxb_service_t *nxb_topic_owner(const nxb_tables_t *t, const char *topic);

/* 0, -NXB_EEXIST (the client has this pattern), -NXB_EMFILE, -NXB_ENOMEM. */
int nxb_sub_add(nxb_tables_t *t, int client, const char *pattern);
int nxb_sub_remove(nxb_tables_t *t, int client, const char *pattern);
/* 1 when pattern selects topic: equal, or pattern "x.*" and topic under "x". */
int nxb_sub_match(const char *pattern, const char *topic);
/* 1 when the client has a subscription that selects topic. */
int nxb_sub_wants(const nxb_tables_t *t, int client, const char *topic);

/*
 * 0 added, 1 added in place of another client's handler (an identified app
 * replaces a handler of a process that is not identified; *replaced gets
 * that client, may be NULL), -NXB_EEXIST, -NXB_EMFILE, -NXB_ENOMEM.
 */
int nxb_handler_add(nxb_tables_t *t, int client, int identified, const char *verb,
                    const char *pattern, int *replaced);
int nxb_handler_remove(nxb_tables_t *t, int client, const char *verb, const char *pattern);
/* Handler for a verb on a path: its extension first, then the MIME hint
 * (may be "" or NULL), then "*". NULL when none. */
const nxb_handler_t *nxb_handler_find(const nxb_tables_t *t, const char *verb,
                                      const char *path, const char *mime);

/* Forget everything a client registered (its connection closed).
 * Returns the number of entries removed; the three counts go to the
 * pointers that are not NULL. */
int nxb_tables_drop_client(nxb_tables_t *t, int client, int *services, int *subs, int *handlers);

/* ============ Policy ============ */

/*
 * The policy hook. op is the request's NXB_OP_* (REGISTER, LOOKUP, CONNECT,
 * SUBSCRIBE, PUBLISH, HANDLE, INVOKE); target is the checked service name,
 * topic or pattern, and for HANDLE and INVOKE the verb.
 * @return nonzero to allow, 0 to deny
 */
typedef int (*nxb_allow_fn)(const nxbus_peer_t *caller, int op, const char *target, void *ctx);

/*
 * The built-in policy. ctx must be the broker's nxb_tables_t.
 *   system callers            everything
 *   REGISTER                  "sys." system only; "app.<name>." only the
 *                             identified app whose app name is <name>;
 *                             "user." anyone; other namespaces nobody
 *   LOOKUP, CONNECT           the service is public, or belongs to the same
 *                             identified app; "sys." services also need a
 *                             connect entry in the system table
 *   SUBSCRIBE                 "sys." topics per the system table; "app." and
 *                             "user." anyone (delivery is filtered, see
 *                             nxb_event_visible)
 *   PUBLISH                   "sys." system only; others allowed here (the
 *                             broker has already checked topic ownership)
 *   HANDLE                    allowed, except the system's own verbs
 *                             (nxb_verb_is_system): system only
 *   INVOKE                    allowed
 * Anything else, a NULL argument or an unknown op: denied.
 */
int nxb_default_allow(const nxbus_peer_t *caller, int op, const char *target, void *ctx);

/* What apps may do with a "sys." name (longest matching prefix wins) */
#define NXB_SYS_SUBSCRIBE  0x1u
#define NXB_SYS_CONNECT    0x2u
uint32_t nxb_sys_app_ops(const char *name_or_pattern);

/*
 * May subscriber receive an event of a topic owned by service owner?
 * owner NULL (published by the desktop itself) is always visible: the
 * subscription already passed the policy. Otherwise: the service is
 * public, the subscriber is a system process, or both are the same
 * identified app.
 */
int nxb_event_visible(const nxb_service_t *owner, const nxbus_peer_t *subscriber);

#endif /* NXBUS_CHECK_H */
