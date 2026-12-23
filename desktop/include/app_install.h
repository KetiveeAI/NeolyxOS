/*
 * NeolyxOS Desktop - installing application packages (.nxpkg)
 *
 * The desktop is the only process that installs apps: /Applications is
 * writable by system processes only (System Integrity Protection, rule
 * SIP_PROT_ADMIN), and the desktop is the system process the user sees.
 * An app asks for an install over NXBus (INVOKE "install" with the
 * package path; see docs/desktop/proposals/nxbus.md), which App
 * Permissions gate like any other INVOKE. The desktop then:
 *
 *   1. reads the package once into memory (at most APP_INSTALL_MAX_BYTES);
 *      everything after works on that copy, so the file cannot change
 *      between the check and the install;
 *   2. checks it with sdk/nxpkg (nxapp_check_package) and its signature
 *      against the trusted keys in /System/Library/Keys/packages
 *      (nxsign_verify); a package that fails is refused, logged and the
 *      user is told why. The store's lists apply to every package, also
 *      one from a file (nxstore_allow): a revoked key and a version the
 *      store withdrew are refused;
 *      an older version than the installed one is refused as well
 *      (nxinstall_check_installed), without an override;
 *   3. shows a dialog with the app, its version (for an update, the installed
 *      one too), the signer, the permissions it declares, for an update the
 *      added ones first, and the app that asked (app_install_text.h). Only the user's own
 *      click on Install (real input reaches the desktop, never an app)
 *      continues; Cancel, Esc and Enter cancel;
 *   4. installs with the shared engine (nxinstall_package) into
 *      /Applications/<name>.app, logs the outcome to
 *      /Library/Logs/install.log and the serial log, rescans the app
 *      drawer and shows the result.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 */

#ifndef NEOLYX_APP_INSTALL_H
#define NEOLYX_APP_INSTALL_H

#include <stdint.h>
#include "nxcanvas.h"
#include "nxinstall.h"

#define APP_INSTALL_ROOT       "/Applications"
#define APP_INSTALL_KEYS_DIR   "/System/Library/Keys/packages"
#define APP_INSTALL_LOG_DIR    "/Library/Logs"
#define APP_INSTALL_LOG        "/Library/Logs/install.log"
#define APP_INSTALL_MAX_BYTES  (32u * 1024u * 1024u)

/*
 * app_install_request - Start an install the user must confirm.
 * @path:       absolute path of a .nxpkg file (already checked by NXBus)
 * @requester:  app id of the asking app ("" or NULL when unidentified)
 * Returns 0 when the confirm dialog is shown, -16 (busy) while another
 * request is open, or another negative errno-style code when the package
 * cannot be read or fails verification (the user is told in a dialog).
 */
int app_install_request(const char *path, const char *requester);

/*
 * app_remove_request - Ask the user whether to remove an installed app; it
 * goes only on a click on Remove. No app can call this: the app drawer does,
 * on the user's own input. An app that is running has to be closed first.
 * @bundle:  "/Applications/<name>.app"
 * The permissions the user gave it are forgotten once it is gone, not before
 * (app_remove.h).
 * Returns 0 when a dialog is shown, else a negative errno-style code.
 */
int app_remove_request(const char *bundle);

/*
 * app_install_warn_withdrawn - Notify the user about installed apps the
 * store has withdrawn. Nothing is blocked or deleted. Called at start and
 * when a newer catalogue was accepted.
 */
void app_install_warn_withdrawn(void);

/*
 * app_install_recover - Repair what an install cut by a power loss or a
 * crash left in /Applications (nxinstall_recover). Call once at start,
 * before the app drawer first lists the apps and before anything else is
 * written: files that were being written at the cut may use clusters the
 * disk still lists as free, and must be removed before those are given out.
 */
void app_install_recover(void);

/* Forget the permissions of apps that are not installed any more. Call once
 * at start, after app_install_recover and nxpolicy_load. */
void app_install_tidy_permissions(void);

/* The desktop's file system callbacks, for other code of sdk/nxpkg. Its log
 * is the install log. */
const nxinstall_fs_t *app_install_fs(void);

/* Whether a dialog is showing (it owns pointer and keys while it is). */
int app_install_active(void);

/* Draw the dialog over everything (after the app drawer). */
void app_install_render(nxc_canvas_t *c);

/* Input while active; return 1 when consumed (always, while active). */
int app_install_handle_mouse(int32_t x, int32_t y, uint8_t buttons, uint8_t prev_buttons);
int app_install_handle_key(uint8_t scancode, uint8_t pressed);

#endif /* NEOLYX_APP_INSTALL_H */
