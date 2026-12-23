/*
 * NeolyxOS - Erase and Start Over: the file calls erase.c works with.
 *
 * Copyright (c) 2026 KetiveeAI
 */

#ifndef NEOLYX_ERASE_FS_H
#define NEOLYX_ERASE_FS_H

#include "erase.h"

const erase_fs_t *erase_fs(void);
erase_entry_t    *erase_scratch(void);      /* ERASE_BATCH entries */

#endif /* NEOLYX_ERASE_FS_H */
