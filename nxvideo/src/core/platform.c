/*
 * NXVideo - a steady millisecond clock for apps that have none
 *
 * The engine never calls this itself: the player is driven by the time the
 * app passes to nxvideo_player_update().
 *
 *   NeolyxOS (built with NXVIDEO_NEOLYX): nxsys_time(), milliseconds since
 *   boot, from nxlibc.
 *   Elsewhere (host tests): C11 timespec_get(TIME_UTC). That is wall-clock
 *   time and can jump; it is only meant for tests on a development machine.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxvideo/nxvideo.h"

#ifdef NXVIDEO_NEOLYX
#include <nx/sys.h>

uint64_t nxvideo_platform_time_ms(void) {
    return nxsys_time();
}
#else
#include <time.h>

uint64_t nxvideo_platform_time_ms(void) {
    struct timespec ts;
    if (timespec_get(&ts, TIME_UTC) != TIME_UTC || ts.tv_sec < 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}
#endif
