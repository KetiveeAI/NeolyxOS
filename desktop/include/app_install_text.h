/*
 * NeolyxOS Desktop - what the install dialog says (see app_install.h)
 *
 * Kept apart from the dialog so that the wording, above all which
 * permissions an update adds, is tested on the host
 * (tests/host/app_install_text_test.c). No I/O and no state.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_APP_INSTALL_TEXT_H
#define NEOLYX_APP_INSTALL_TEXT_H

#include "nxmanifest.h"

/* Room for the longest text: every permission, name and version */
#define APP_INSTALL_TEXT_MAX 1024

/**
 * app_install_title - "Install Name?" or, when @installed is an older
 * version, "Update Name?" (the same version: "Reinstall Name?").
 * app_install_describe - The question's text: what changes, who signed the
 * package, its permissions (for an update the added ones first), and who
 * asked. The dialog shows a limited number of lines, so what matters most
 * for the decision comes first.
 * @out, @cap:  always NUL-terminated; text that does not fit is cut
 * @m:          the package's manifest
 * @installed:  the copy that will be replaced, or NULL
 * @signer:     name of the trusted key
 * @requester:  the app that asked
 */
void app_install_title(char *out, int cap, const nxmanifest_t *m, const nxmanifest_t *installed);
void app_install_describe(char *out, int cap, const nxmanifest_t *m, const nxmanifest_t *installed,
                          const char *signer, const char *requester);

/**
 * app_remove_title - "Remove Name?".
 * app_remove_describe - What goes and what stays.
 * @m:         the installed manifest
 * @withdrawn: the store withdrew this version
 */
void app_remove_title(char *out, int cap, const nxmanifest_t *m);
void app_remove_describe(char *out, int cap, const nxmanifest_t *m, int withdrawn);

#endif /* NEOLYX_APP_INSTALL_TEXT_H */
