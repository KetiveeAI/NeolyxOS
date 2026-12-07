/*
 * NeolyxOS - Files: handing a text file to the shell
 *
 * A hosted view cannot open another app itself. Path calls
 * notes_view_open_file() to open a text file; in the Files program that
 * asks the shell through the window protocol (SHELL_OPEN), and the shell
 * opens it in Notes (/apps/Notes).
 *
 * Copyright (c) 2025 KetiveeAI
 */

#include "../viewhost.h"
#include "app_view.h"
#include "nxsyscall.h"

int notes_view_open_file(const char *path) {
    if (!path || path[0] != '/') return -1;
    return viewhost_shell_open(path);
}
