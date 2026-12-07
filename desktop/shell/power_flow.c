/*
 * NeolyxOS - Shut Down / Restart flow (pure logic). See power_flow.h.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "../include/power_flow.h"

/* Kernel errno values (kernel/include/core/syscall.h) */
#define PF_EPERM   1
#define PF_EIO     5
#define PF_EINVAL  22
#define PF_ENOSYS  38

void pf_init(pf_t *pf) {
    if (!pf) return;
    pf->state = PF_HIDDEN;
    pf->restart = 0;
    pf->flags = 0;
    pf->last_rc = 0;
    pf->drawn = 0;
}

void pf_open(pf_t *pf, int restart) {
    if (!pf || pf->state == PF_WORKING) return;
    pf->state = PF_CONFIRM;
    pf->restart = restart ? 1 : 0;
    pf->flags = 0;
    pf->last_rc = 0;
    pf->drawn = 0;
}

static void start(pf_t *pf, uint32_t flags) {
    pf->state = PF_WORKING;
    pf->flags = flags;
    pf->drawn = 0;
}

void pf_choose(pf_t *pf, pf_button_t b) {
    if (!pf) return;
    switch (pf->state) {
    case PF_CONFIRM:
        if (b == PF_BTN_GO) start(pf, 0);
        else if (b == PF_BTN_CANCEL) pf->state = PF_HIDDEN;
        break;
    case PF_FLUSH_FAILED:
        if (b == PF_BTN_FORCE) start(pf, PF_POWER_FORCE);
        else if (b == PF_BTN_CANCEL) pf->state = PF_HIDDEN;
        break;
    case PF_ERROR:
        if (b == PF_BTN_OK || b == PF_BTN_CANCEL) pf->state = PF_HIDDEN;
        break;
    default:
        break;                      /* HIDDEN, WORKING: no buttons */
    }
}

void pf_escape(pf_t *pf) {
    if (!pf || pf->state == PF_WORKING || pf->state == PF_HIDDEN) return;
    pf->state = PF_HIDDEN;
}

int pf_tick(pf_t *pf, pf_call_fn call) {
    if (!pf || pf->state != PF_WORKING) return 0;
    if (!pf->drawn) { pf->drawn = 1; return 0; }     /* let "Saving files..." show */
    if (!call) {
        pf->last_rc = -PF_ENOSYS;
        pf->state = PF_ERROR;
        return 0;
    }
    int64_t rc = call(pf->restart, pf->flags);
    /* Only failures come back: on success the machine is off or resetting */
    pf->last_rc = rc;
    if (rc == -PF_EIO && !(pf->flags & PF_POWER_FORCE)) pf->state = PF_FLUSH_FAILED;
    else pf->state = PF_ERROR;
    return 1;
}

int pf_visible(const pf_t *pf) {
    return pf && pf->state != PF_HIDDEN;
}

const char *pf_title(const pf_t *pf) {
    if (!pf) return "";
    switch (pf->state) {
    case PF_CONFIRM:
        return pf->restart ? "Restart now?" : "Shut down now?";
    case PF_WORKING:
        return pf->restart ? "Restarting" : "Shutting down";
    case PF_FLUSH_FAILED:
        return "Some files could not be saved";
    case PF_ERROR:
        return pf->restart ? "Could not restart" : "Could not shut down";
    default:
        return "";
    }
}

static int put(char *out, int cap, int n, const char *s) {
    while (s && *s && n < cap - 1) out[n++] = *s++;
    out[n] = '\0';
    return n;
}

void pf_message(const pf_t *pf, char *out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = '\0';
    if (!pf) return;
    int n = 0;
    switch (pf->state) {
    case PF_CONFIRM:
        n = put(out, cap, n, "Unsaved changes in open apps will be lost. Files already saved are written to disk first.");
        break;
    case PF_WORKING:
        n = put(out, cap, n, "Saving files to disk...");
        break;
    case PF_FLUSH_FAILED:
        n = put(out, cap, n, pf->restart
            ? "A disk did not confirm that it saved everything. Restarting now may lose recent changes."
            : "A disk did not confirm that it saved everything. Shutting down now may lose recent changes.");
        break;
    case PF_ERROR:
        if (pf->last_rc == -PF_EPERM)
            n = put(out, cap, n, "The system did not allow it. Nothing was changed.");
        else if (pf->last_rc == -PF_ENOSYS || pf->last_rc == -PF_EINVAL)
            n = put(out, cap, n, "This version of the system cannot do it yet. Nothing was changed.");
        else if (pf->last_rc == -PF_EIO)
            n = put(out, cap, n, "Files could not be saved and the computer is still on. Check the disk and try again.");
        else
            n = put(out, cap, n, "The computer did not turn off. Try again, or hold the power button.");
        break;
    default:
        break;
    }
    (void)n;
}

int pf_buttons(const pf_t *pf, const char **labels, pf_button_t *ids, int *default_idx) {
    if (!pf || !labels || !ids || !default_idx) return 0;
    *default_idx = 0;
    switch (pf->state) {
    case PF_CONFIRM:
        labels[0] = pf->restart ? "Restart" : "Shut Down"; ids[0] = PF_BTN_GO;
        labels[1] = "Cancel";                              ids[1] = PF_BTN_CANCEL;
        *default_idx = 0;
        return 2;
    case PF_FLUSH_FAILED:
        labels[0] = "Cancel";                                          ids[0] = PF_BTN_CANCEL;
        labels[1] = pf->restart ? "Restart Anyway" : "Shut Down Anyway"; ids[1] = PF_BTN_FORCE;
        *default_idx = 0;           /* Enter keeps the machine on */
        return 2;
    case PF_ERROR:
        labels[0] = "OK"; ids[0] = PF_BTN_OK;
        *default_idx = 0;
        return 1;
    default:
        return 0;
    }
}
