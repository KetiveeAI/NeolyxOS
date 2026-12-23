/*
 * NeolyxOS Desktop - an installed app and its permissions, kept together
 *
 * The rules the user set for an app (nxpolicy.h) are stored apart from the
 * app, so removing both cannot be one step. The order is fixed:
 *
 *   1. the app goes (nxinstall_remove: all of it or nothing, on the disk);
 *   2. then its rules are forgotten.
 *
 * So a removal that fails, or is cut before the app is gone, leaves the app
 * with every rule the user set. Rules left over after step 1, by a power cut
 * or because the disk could not save, belong to an app that is not installed:
 * app_permissions_tidy forgets them at the next start, and before anything
 * new is installed, so that no app gets the permissions of an earlier one.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NEOLYX_APP_REMOVE_H
#define NEOLYX_APP_REMOVE_H

#include <stdint.h>
#include "nxinstall.h"

/*
 * app_remove_run - Remove <root>/<name>.app, then forget its permissions.
 * Arguments and result as nxinstall_remove. Rules that could not be saved as
 * forgotten do not fail the removal: see app_permissions_tidy.
 */
nxinstall_status_t app_remove_run(const char *root, const char *name, const char *bundle_id, const nxinstall_fs_t *fs,
                                  uint8_t *scratch, int *changed, char *error);

/*
 * app_permissions_tidy - Forget the rules of apps under @root that are not
 * installed. An app that cannot be looked at, or that an interrupted update
 * may bring back, keeps its rules. Call at start, after nxinstall_recover
 * and nxpolicy_load. Returns 0, or -1 when the disk could not save it.
 */
int app_permissions_tidy(const char *root, const nxinstall_fs_t *fs);

/*
 * app_permissions_ready - Call right before installing <root>/<name>.app.
 * Returns 0, or -1 when it would be a new app and an earlier app's rules
 * could still be on the disk: then it must not be installed.
 */
int app_permissions_ready(const char *root, const char *name, const nxinstall_fs_t *fs);

#endif /* NEOLYX_APP_REMOVE_H */
