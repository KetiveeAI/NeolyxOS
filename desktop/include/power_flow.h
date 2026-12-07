/*
 * NeolyxOS - Shut Down / Restart flow (pure logic)
 *
 * The states and texts of the power dialog, with the kernel call passed
 * in, so the whole flow runs in a host test (tests/host/power_flow_test.c).
 * Drawing and input are in desktop/shell/power_dialog.c.
 *
 *   CONFIRM  --Shut Down/Restart-->  WORKING  --call returns -EIO-->  FLUSH_FAILED
 *      |                                |                                |
 *    Cancel                    any other return                 "... Anyway" (FORCE)
 *      v                                v                                v
 *   HIDDEN                            ERROR --OK--> HIDDEN            WORKING
 *
 * WORKING is drawn for one frame ("Saving files...") before the call runs,
 * because the call blocks while the kernel flushes every disk. On success
 * the call never returns.
 *
 * Spec: docs/kernel/proposals/shutdown-flush.md, section 5.
 *
 * Copyright (c) 2025 KetiveeAI
 */

#ifndef POWER_FLOW_H
#define POWER_FLOW_H

#include <stdint.h>

/* Flag for the shutdown (101) and reboot (100) syscalls: turn off or
 * restart even when some files could not be flushed. Same value as
 * NX_POWER_FORCE in kernel/include/core/nx_power.h. */
#define PF_POWER_FORCE  0x1u

typedef enum {
    PF_HIDDEN = 0,
    PF_CONFIRM,
    PF_WORKING,
    PF_FLUSH_FAILED,
    PF_ERROR,
} pf_state_t;

/* What a dialog button does */
typedef enum {
    PF_BTN_CANCEL = 0,
    PF_BTN_GO,          /* Shut Down / Restart */
    PF_BTN_FORCE,       /* Shut Down Anyway / Restart Anyway */
    PF_BTN_OK,          /* dismiss an error */
} pf_button_t;

#define PF_MAX_BUTTONS 2

typedef struct {
    pf_state_t state;
    int        restart;     /* 0 = shut down, 1 = restart */
    uint32_t   flags;       /* passed to the kernel call */
    int64_t    last_rc;     /* what the last call returned */
    int        drawn;       /* WORKING has been on screen for a frame */
} pf_t;

/* Kernel call: restart ? reboot(flags) : shutdown(flags). Returns only on
 * failure (a negative errno), or wrongly with >= 0. */
typedef int64_t (*pf_call_fn)(int restart, uint32_t flags);

void pf_init(pf_t *pf);
/* Ask to shut down (restart = 0) or restart. Ignored while WORKING. */
void pf_open(pf_t *pf, int restart);
/* A button was chosen (one of pf_buttons()). */
void pf_choose(pf_t *pf, pf_button_t b);
/* Esc: like Cancel/OK; ignored while WORKING. */
void pf_escape(pf_t *pf);
/* Call once per frame after drawing. In WORKING it runs the call on the
 * second frame (the first one shows "Saving files..."). Returns 1 when it
 * ran the call. */
int  pf_tick(pf_t *pf, pf_call_fn call);

int  pf_visible(const pf_t *pf);
const char *pf_title(const pf_t *pf);
/* Body text; out must hold at least 160 bytes. */
void pf_message(const pf_t *pf, char *out, int cap);
/* Buttons for the current state, primary first (drawn right-most).
 * Returns the count (0 while WORKING or HIDDEN); *default_idx is the one
 * Enter picks. */
int  pf_buttons(const pf_t *pf, const char **labels, pf_button_t *ids, int *default_idx);

#endif /* POWER_FLOW_H */
