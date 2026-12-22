/*
 * NeolyxOS file commands - program entry. NXF_COMMAND is the command's
 * function (nxf_ls, nxf_cat, ...), set by the Makefile.
 *
 * Copyright (c) 2025 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxf.h"

int main(int argc, char **argv) {
    return NXF_COMMAND(argc, argv);
}
