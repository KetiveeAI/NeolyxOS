/*
 * NXVideo - version, error names and the (empty) hardware decoder list
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "../nxv_internal.h"

/* The engine has no global state: nothing to set up or tear down. The
 * calls stay because programs written for 1.0 make them. */
nxvideo_error_t nxvideo_init(void) { return NXVIDEO_SUCCESS; }
void nxvideo_shutdown(void) { }

const char *nxvideo_version(void) { return NXVIDEO_VERSION_STRING; }

const char *nxvideo_error_string(nxvideo_error_t error) {
    switch (error) {
    case NXVIDEO_SUCCESS:           return "success";
    case NXVIDEO_ERROR_INIT:        return "initialization failed";
    case NXVIDEO_ERROR_INVALID:     return "invalid argument";
    case NXVIDEO_ERROR_NO_MEMORY:   return "out of memory";
    case NXVIDEO_ERROR_NO_DEVICE:   return "no such device";
    case NXVIDEO_ERROR_IO:          return "read error or file cut short";
    case NXVIDEO_ERROR_FORMAT:      return "unknown or damaged container";
    case NXVIDEO_ERROR_DECODE:      return "damaged compressed data";
    case NXVIDEO_ERROR_EOF:         return "end of stream";
    case NXVIDEO_ERROR_UNSUPPORTED: return "not supported";
    case NXVIDEO_ERROR_AGAIN:       return "nothing ready yet";
    case NXVIDEO_ERROR_LIMIT:       return "file exceeds an engine limit";
    case NXVIDEO_ERROR_STATE:       return "not valid in this state";
    }
    return "unknown error";
}

int nxvideo_has_h264(void) {
#ifdef NXVIDEO_HAVE_H264
    return 1;
#else
    return 0;
#endif
}

/* NeolyxOS has no hardware video decoder, so the list is empty. 1.0
 * invented VAAPI and NVDEC entries here; nothing stood behind them. */
int nxvideo_hw_count(void) { return 0; }

nxvideo_error_t nxvideo_hw_caps(int index, nxvideo_hw_caps_t *caps) {
    (void)index;
    if (!caps) return NXVIDEO_ERROR_INVALID;
    memset(caps, 0, sizeof *caps);
    return NXVIDEO_ERROR_NO_DEVICE;
}

nxvideo_hw_type_t nxvideo_hw_best(nxvideo_codec_t codec) { (void)codec; return NXVIDEO_HW_NONE; }
int nxvideo_hw_available(nxvideo_codec_t codec) { (void)codec; return 0; }
