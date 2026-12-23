/*
 * NeolyxOS - per-app policy store
 *
 * What each app may do, as one of three states (allow / ask / deny) for
 * a fixed set of permissions. The desktop owns the store: it is kept in
 * /System/Config/app_policy.nlc, which System Integrity Protection lets
 * only system processes write, so an app cannot change its own policy.
 *
 * App id: the image path the desktop started ("/apps/Calculator"), or
 * "view:<name>" for an app view drawn by the desktop itself
 * ("view:Notes"). Ids are validated (nxpolicy_id_valid); anything else
 * is treated as an unknown third-party app.
 *
 * Classes and defaults (nxpolicy_default):
 *   system view   part of the desktop process: everything allowed and
 *                 fixed (a policy cannot restrict code inside the desktop)
 *   built-in app  ships with NeolyxOS as its own program
 *   third party   everything else, including callers with no known id
 *
 * Enforcement today (nxpolicy_enforcer): the desktop enforces the
 * permissions that pass through it (shell open in the window server; the
 * message bus through its policy callback). The others are recorded and
 * shown but nothing checks them until the kernel does
 * (docs/desktop/proposals/devices-policy-passwords.md).
 *
 * "Ask": there is no permission prompt yet, so nxpolicy_check() treats
 * ask as deny (fail closed) and records it; the user can then switch the
 * permission to allow in System Settings.
 *
 * All logic here is pure; the system is reached only through
 * nxsec_platform.h. Not thread-safe: the desktop is single-threaded.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef NXPOLICY_H
#define NXPOLICY_H

#include <stddef.h>
#include <stdint.h>

#define NXPOLICY_PATH       "/System/Config/app_policy.nlc"
#define NXPOLICY_VERSION    1
#define NXPOLICY_ID_MAX     96      /* bytes, NUL included */
#define NXPOLICY_NAME_MAX   48      /* bytes, NUL included */
#define NXPOLICY_MAX_APPS   48
#define NXPOLICY_FILE_MAX   16384   /* bytes; a larger file is refused */
#define NXPOLICY_LINE_MAX   192     /* bytes per line, newline excluded */
#define NXPOLICY_DENIALS    16      /* recent denials kept for the UI */

typedef enum {
    NXPOLICY_ALLOW = 0,
    NXPOLICY_ASK   = 1,
    NXPOLICY_DENY  = 2
} nxpolicy_state_t;

typedef enum {
    NXPERM_FILES = 0,       /* files outside the app's own folder */
    NXPERM_NETWORK,         /* use the network */
    NXPERM_AUDIO_OUT,       /* play sound */
    NXPERM_MICROPHONE,      /* declared; no device path yet */
    NXPERM_CAMERA,          /* declared; no device path yet */
    NXPERM_BUS_TALK,        /* send messages to other apps */
    NXPERM_BUS_SERVICE,     /* register a system-wide service name */
    NXPERM_NOTIFY,          /* post notifications */
    NXPERM_SHELL_OPEN,      /* ask the desktop to open another app or file */
    NXPERM_BACKGROUND,      /* keep running with no window */
    NXPERM_COUNT
} nxpolicy_perm_t;

typedef enum {
    NXPOLICY_CLASS_SYSTEM_VIEW = 0,
    NXPOLICY_CLASS_BUILTIN_APP = 1,
    NXPOLICY_CLASS_THIRD_PARTY = 2
} nxpolicy_class_t;

/* Who checks a permission today. */
typedef enum {
    NXPOLICY_ENFORCER_NONE = 0,     /* not enforced yet: needs kernel support */
    NXPOLICY_ENFORCER_DESKTOP,      /* the desktop's window server */
    NXPOLICY_ENFORCER_BUS           /* the desktop's message bus */
} nxpolicy_enforcer_t;

#define NXPOLICY_OK            0
#define NXPOLICY_ERR_ARG      (-1)   /* NULL, bad id, unknown permission or state */
#define NXPOLICY_ERR_FULL     (-2)   /* NXPOLICY_MAX_APPS reached */
#define NXPOLICY_ERR_FIXED    (-3)   /* system views cannot be restricted */
#define NXPOLICY_ERR_IO       (-4)   /* the change is in memory but was not saved */
#define NXPOLICY_ERR_FORMAT   (-5)   /* not a policy file, or damaged */
#define NXPOLICY_ERR_CHECKSUM (-6)   /* truncated or modified outside Settings */
#define NXPOLICY_ERR_VERSION  (-7)   /* written by a newer NeolyxOS */
#define NXPOLICY_ERR_SIZE     (-8)   /* larger than NXPOLICY_FILE_MAX / buffer too small */
#define NXPOLICY_NO_FILE       1     /* nxpolicy_load: no file yet, defaults in use */

typedef struct {
    char             id[NXPOLICY_ID_MAX];
    char             name[NXPOLICY_NAME_MAX];   /* display name; the id when unnamed */
    nxpolicy_class_t cls;
    int              registered;                /* known to the desktop's launch tables */
    int              overrides;                 /* permissions that differ from the default */
} nxpolicy_app_info_t;

typedef struct {
    char            id[NXPOLICY_ID_MAX];        /* "(unknown app)" for a caller with no id */
    nxpolicy_perm_t perm;
    nxpolicy_state_t state;                     /* the state that refused it: ask or deny */
    uint64_t        uptime_ms;                  /* time of the latest one */
    uint32_t        count;                      /* times in a row for this app and permission */
} nxpolicy_denial_t;

/* ---- names ---- */

/* File key of a permission ("shell-open"), NULL when out of range. */
const char *nxpolicy_perm_key(nxpolicy_perm_t perm);
/* Short UI title ("Open other apps and files"), NULL when out of range. */
const char *nxpolicy_perm_title(nxpolicy_perm_t perm);
/* "allow" / "ask" / "deny", NULL when out of range. */
const char *nxpolicy_state_key(nxpolicy_state_t state);
nxpolicy_enforcer_t nxpolicy_enforcer(nxpolicy_perm_t perm);
/* The message bus calls this with 1 once its policy callback asks
 * nxpolicy_check(); until then the two bus permissions report
 * NXPOLICY_ENFORCER_NONE and Settings shows them as not enforced. */
void nxpolicy_bus_attached(int attached);
/* Default of a class; NXPOLICY_DENY for an out-of-range argument. */
nxpolicy_state_t nxpolicy_default(nxpolicy_class_t cls, nxpolicy_perm_t perm);
/* 1 when id is a well-formed app id (see the file header). */
int nxpolicy_id_valid(const char *id);

/* ---- store ---- */

/* Forget everything: no apps, no overrides, no denials, not loaded. */
void nxpolicy_reset_store(void);

/*
 * Tell the store about an app the desktop can start (class and display
 * name). Keeps any overrides already loaded for that id. Returns
 * NXPOLICY_OK, NXPOLICY_ERR_ARG or NXPOLICY_ERR_FULL.
 */
int nxpolicy_register(const char *id, const char *name, nxpolicy_class_t cls);

/*
 * Read NXPOLICY_PATH. NXPOLICY_OK: loaded. NXPOLICY_NO_FILE: no file,
 * defaults in use. Any error: the file is ignored, every app is back on
 * its defaults, and the reason is logged. Called by the first query if
 * the desktop did not call it.
 */
int nxpolicy_load(void);
/* Write the current overrides to NXPOLICY_PATH. Refused (NXPOLICY_ERR_IO)
 * when the last load could not read an existing file (I/O error or over
 * the size limit), so a read error never overwrites the user's rules. */
int nxpolicy_save(void);

/* Pure halves of load and save (host-testable, no I/O). parse replaces
 * all overrides only when the whole text is valid. */
int nxpolicy_parse(const char *text, size_t len);
int nxpolicy_serialize(char *out, size_t cap, size_t *len);

/*
 * The stored state for an app (its override, else its class default).
 * A NULL or malformed id gets the third-party defaults.
 */
nxpolicy_state_t nxpolicy_query(const char *app_id, nxpolicy_perm_t perm);

/*
 * The decision for an enforcement point: 1 = let it through, 0 = refuse.
 * Allow passes; ask and deny refuse (see "Ask" above). A refusal is
 * logged and recorded for System Settings. This is the function to call
 * from the message bus policy callback.
 */
int nxpolicy_check(const char *app_id, nxpolicy_perm_t perm);

/*
 * Change one permission, write the audit line
 *   [POLICY] <id> <perm>: <old> -> <new>
 * and save. Setting the class default removes the override. Returns
 * NXPOLICY_ERR_IO when the change is in memory but the save failed.
 */
int nxpolicy_set(const char *app_id, nxpolicy_perm_t perm, nxpolicy_state_t state);
/* Remove every override of one app (audit-logged, saved). */
int nxpolicy_reset_app(const char *app_id);

/*
 * Remove the overrides of every app for which @gone returns 1 (audit-logged,
 * saved once). Also saves what an earlier failed save left in memory only,
 * so NXPOLICY_OK means that the file holds none of these rules.
 */
int nxpolicy_forget_apps(int (*gone)(void *ctx, const char *app_id), void *ctx);

/* Apps known to the store, registered ones first in registration order. */
int nxpolicy_app_count(void);
int nxpolicy_app_at(int index, nxpolicy_app_info_t *out);

/* Recent refusals, newest first. */
int nxpolicy_denial_count(void);
int nxpolicy_denial_at(int index, nxpolicy_denial_t *out);
void nxpolicy_clear_denials(void);

/* 1 once a load ran; *rc gets its result (may be NULL). */
int nxpolicy_loaded(int *rc);

#endif /* NXPOLICY_H */
