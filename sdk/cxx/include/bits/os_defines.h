/*
 * NeolyxOS C++ runtime - libstdc++ operating-system definitions.
 *
 * Replaces the host's bits/os_defines.h (which is written for glibc and
 * includes <features.h>). NeolyxOS is its own target: nothing here assumes
 * another operating system.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef _GLIBCXX_OS_DEFINES
#define _GLIBCXX_OS_DEFINES 1

#ifndef __NEOLYXOS__
# define __NEOLYXOS__ 1
#endif

/* nxlibc's <ctype.h> functions are real functions, not macros */
#define __NO_CTYPE 1

/* thread::id for this_thread::get_id() */
#define _GLIBCXX_NATIVE_THREAD_ID __gthread_self()

/* The thread layer is always linked in (no weak pthread symbols) */
#define _GLIBCXX_GTHREAD_USE_WEAK 0

#endif
