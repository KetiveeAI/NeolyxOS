/*
 * NeolyxOS - System Settings service: the checks (see settings_proto.h)
 *
 * Pure functions: no syscalls, no shell state, no clock. Everything that
 * decides whether a request is carried out is here, so
 * tests/host/settings_check_test.c covers the rules the desktop uses.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef SETTINGS_CHECK_H
#define SETTINGS_CHECK_H

#include <stdint.h>
#include "../include/settings_proto.h"
#include "../../sdk/nxbus/nxbus_proto.h"

typedef enum { SETTINGS_BOOL = 0, SETTINGS_INT, SETTINGS_CHOICE } settings_kind_t;

#define SETTINGS_F_PREVIEW    0x1u  /* may be applied without saving */
#define SETTINGS_F_DOCK       0x2u  /* the dock keeps and saves it */
#define SETTINGS_F_PROTECTED  0x4u  /* weakens or strengthens the computer's security: logged as such */

typedef struct {
    const char        *section, *key;   /* in the user preferences file */
    settings_kind_t    kind;
    int32_t            min, max, def;   /* CHOICE: 0..count-1; BOOL: 0..1 */
    const char *const *choices;         /* CHOICE: stored words, else NULL */
    uint32_t           flags;           /* SETTINGS_F_* */
} settings_def_t;

/* NULL when id is out of range. */
const settings_def_t *settings_def(uint32_t id);
/* The id of a preference, or -1. NULL arguments give -1. */
int settings_find(const char *section, const char *key);

/* ---- who may ask ---- */

/* A change counts as the user's when a key or button reached the Settings
 * window at most this long ago, or a button pressed in it is still held. */
#define SETTINGS_INPUT_MS  2000u

typedef struct {
    int      is_settings;       /* the PID is the Settings program the desktop started */
    uint32_t link_pid;          /* PID the link was made for */
    uint32_t sender_pid;        /* PID the kernel put on this message */
    int      locked;            /* lock screen or first-run Setup is up */
    int      focused;           /* the Settings window is the active one */
    int      button_held;       /* a pointer button is held */
    uint64_t now_ms;
    uint64_t last_input_ms;     /* last key or button sent to the window, 0 = never */
} settings_who_t;

/* May this process read? 0, or -NXB_EPERM with *why set (why may be NULL). */
int settings_check_sender(const settings_who_t *who, const char **why);
/* May it change something now? Includes settings_check_sender. */
int settings_check_change(const settings_who_t *who, const char **why);

/* ---- messages ---- */

/*
 * Check one received link message completely: framing, flags, type, exact
 * size, reserved fields, ids and value ranges.
 * @data, @len, @handles: what chan.recv returned
 * @hdr:     filled when at least the header is sound (may not be NULL)
 * @type:    the request type (may not be NULL)
 * @body:    points into data at the request struct (may not be NULL)
 * @changes: 1 when the request changes something (may not be NULL)
 * @return 0 carry on; -NXB_EINVAL or another code to answer with ERROR; or
 *         -NXB_EPROTO: not a request at all, close the link
 */
int settings_check_message(const void *data, uint32_t len, uint32_t handles, nxb_hdr_t *hdr,
                           uint32_t *type, const void **body, int *changes);

/* One value against its definition. 0 or -NXB_EINVAL. */
int settings_check_set(const settings_set_t *m);
/* A page id or alias as the shell passes it: 1..31 of a-z 0-9 -. 1 = valid. */
int settings_pane_valid(const char *pane);

/* 1 when the request (already checked) touches a protected setting. */
int settings_is_protected(uint32_t type, const void *body);

#endif /* SETTINGS_CHECK_H */
