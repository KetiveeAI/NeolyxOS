/*
 * NXVideo - the NeolyxOS system video engine
 *
 * One library that opens a media file and gives back decoded pictures and
 * sound: the video player, the Zepra browser and editors all call it.
 *
 * What it is today (see nxvideo/README.md for the exact list):
 *   containers  MP4 / MOV (also fragmented), AVI
 *   video       Motion JPEG, uncompressed video, H.264 when the engine is
 *               built with its H.264 decoder (NXVIDEO_HAVE_H264)
 *   audio       PCM
 *   decoding    software only, single-threaded. There is no hardware
 *               decoding on NeolyxOS yet and the API says so.
 *
 * Layers, lowest first:
 *   nxvideo_io.h       reader (file, memory, or your own callbacks)
 *   nxvideo_media.h    demuxer, packets, decoders
 *   nxvideo_convert.h  Y'CbCr to BGRA, scaling
 *   nxvideo.h          the player: timing, A/V sync, seeking, callbacks
 *
 * The player has no thread. The app calls nxvideo_player_update() from its
 * own loop with the current time, and the player decodes and hands over
 * whatever is due.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXVIDEO_H
#define NXVIDEO_H

#include "nxvideo_types.h"
#include "nxvideo_io.h"
#include "nxvideo_media.h"
#include "nxvideo_convert.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============ Handles ============
 * Handles are pointers to objects the engine allocates. (In 1.0 they were
 * int32_t slots in a fixed global table.) */
typedef struct nxvideo_player *nxvideo_player_t;
#define NXVIDEO_INVALID_HANDLE  NULL

/* ============ Hardware decoders ============
 * NeolyxOS has no hardware video decoding. The names are kept so code
 * written for 1.0 compiles; nxvideo_hw_count() is 0 and none of them is
 * ever reported. */
typedef enum {
    NXVIDEO_HW_NONE             = 0,    /* software: the only one there is */
    NXVIDEO_HW_VAAPI            = 1,
    NXVIDEO_HW_NVDEC            = 2,
    NXVIDEO_HW_VDPAU            = 3,
    NXVIDEO_HW_VIDEOTOOLBOX     = 4,
    NXVIDEO_HW_D3D11VA          = 5,
    NXVIDEO_HW_VULKAN           = 6,
} nxvideo_hw_type_t;

typedef struct {
    nxvideo_hw_type_t   type;
    char                name[64];
    int                 supports_h264;
    int                 supports_h265;
    int                 supports_vp9;
    int                 supports_av1;
    int                 supports_10bit;
    int                 max_width;
    int                 max_height;
} nxvideo_hw_caps_t;

/* ============ Playback state ============ */
typedef enum {
    NXVIDEO_STATE_STOPPED       = 0,    /* nothing open, or open and at the start */
    NXVIDEO_STATE_PLAYING       = 1,
    NXVIDEO_STATE_PAUSED        = 2,
    NXVIDEO_STATE_BUFFERING     = 3,    /* not used yet (no network sources) */
    NXVIDEO_STATE_SEEKING       = 4,    /* not used: seeks complete inside the call */
    NXVIDEO_STATE_ENDED         = 5,
    NXVIDEO_STATE_ERROR         = 6,    /* the source failed; close and reopen */
} nxvideo_state_t;

/* ============ Media info ============ */
typedef struct {
    nxvideo_codec_t     codec;
    int32_t             width;
    int32_t             height;
    double              fps;
    double              duration;       /* seconds */
    int64_t             bitrate;
    int32_t             bit_depth;      /* 8 */
    nxvideo_pixel_format_t pixel_format;
    char                codec_name[32];
    char                profile[32];    /* empty: not reported */
    int                 decodable;      /* 0: the engine has no decoder for this codec */
} nxvideo_stream_info_t;

typedef struct {
    int32_t             sample_rate;
    int32_t             channels;
    int64_t             bitrate;
    double              duration;
    char                codec_name[32];
    int                 decodable;
} nxvideo_audio_info_t;

typedef struct {
    int                     has_video;
    int                     has_audio;
    nxvideo_stream_info_t   video;
    nxvideo_audio_info_t    audio;
    double                  duration;       /* seconds */
    int64_t                 size_bytes;     /* -1 when the reader does not know */
    char                    container[32];
    char                    title[256];     /* empty: metadata is not read yet */
} nxvideo_media_info_t;

/* ============ Player config ============ */
typedef struct {
    int                 hw_decode;          /* ignored: software only */
    int                 loop;
    float               volume;             /* 0.0 - 1.0 */
    float               playback_rate;      /* 0.25 - 4.0; 0 means 1.0 */
    int                 muted;
} nxvideo_player_config_t;

/* ============ Audio sink ============
 * The player does not talk to the sound system. It pushes decoded audio
 * into these callbacks, so NXAudio (or a test) can be plugged in.
 * When a sink is attached and the file has decodable audio, the sink is
 * the clock: video follows what has actually been played. */
typedef enum {
    NXVIDEO_SINK_F32    = 0,    /* interleaved float, -1..1 */
    NXVIDEO_SINK_S16    = 1,    /* interleaved int16_t */
} nxvideo_sink_format_t;

typedef struct nxvideo_audio_sink {
    void *user;
    nxvideo_sink_format_t format;
    /* Queue frames of audio (frames * channels samples). Returns how many
     * frames were taken, 0 when the queue is full, negative on failure.
     * The player offers the rest again on the next update. */
    int (*write)(void *user, const void *pcm, int frames, int sample_rate, int channels);
    /* Milliseconds of audio taken by write() and not yet heard. */
    int (*queued_ms)(void *user);
    /* Throw away queued audio (seek, stop). May be NULL. */
    void (*flush)(void *user);
    /* 1: stop consuming the queue; 0: go on. May be NULL. */
    void (*pause)(void *user, int paused);
} nxvideo_audio_sink_t;

typedef struct {
    uint64_t frames_presented;  /* given to the frame callback / current frame */
    uint64_t frames_dropped;    /* too late: decoded (or skipped) and not shown */
    uint64_t decode_errors;     /* damaged packets that produced no picture */
    uint64_t audio_frames;      /* PCM frames accepted by the sink */
} nxvideo_player_stats_t;

/* ============ Callbacks ============
 * Called from inside nxvideo_player_update() and the control calls, never
 * from another thread. The frame passed to the frame callback is borrowed:
 * take a reference with nxvideo_frame_ref() to keep it. */
typedef void (*nxvideo_frame_cb)(void *userdata, const nxvideo_frame_info_t *frame);
typedef void (*nxvideo_state_cb)(void *userdata, nxvideo_state_t state);
typedef void (*nxvideo_error_cb)(void *userdata, nxvideo_error_t error, const char *msg);
typedef void (*nxvideo_progress_cb)(void *userdata, double current, double total);

/* ===========================================================================
 * System
 * =========================================================================*/

/* The engine keeps no global state, so these do nothing and are safe to
 * call any number of times. Kept from 1.0. */
nxvideo_error_t nxvideo_init(void);
void nxvideo_shutdown(void);

const char *nxvideo_version(void);
const char *nxvideo_error_string(nxvideo_error_t error);
/* 1 when this build can decode H.264 */
int nxvideo_has_h264(void);

/* Hardware decoding: there is none. count is 0, caps fails with
 * NXVIDEO_ERROR_NO_DEVICE, best is NXVIDEO_HW_NONE, available is 0. */
int nxvideo_hw_count(void);
nxvideo_error_t nxvideo_hw_caps(int index, nxvideo_hw_caps_t *caps);
nxvideo_hw_type_t nxvideo_hw_best(nxvideo_codec_t codec);
int nxvideo_hw_available(nxvideo_codec_t codec);

/* Milliseconds from a steady clock (src/platform). Only for callers that
 * have no clock of their own; the engine itself never calls it. */
uint64_t nxvideo_platform_time_ms(void);

/* ===========================================================================
 * Player
 * =========================================================================*/

/* config may be NULL (volume 1, rate 1, no loop). NULL when out of memory
 * or the config is out of range. */
nxvideo_player_t nxvideo_player_create(const nxvideo_player_config_t *config);
void nxvideo_player_destroy(nxvideo_player_t player);

/* Open a file by path. Network URLs are not supported here: fetch the data
 * and use nxvideo_player_open_memory() or a reader.
 * A file whose video codec has no decoder fails with
 * NXVIDEO_ERROR_UNSUPPORTED and nxvideo_player_last_error() names the
 * codec. Undecodable audio next to decodable video opens as video only
 * and is reported through the error callback. */
nxvideo_error_t nxvideo_player_open(nxvideo_player_t player, const char *path);
/* The buffer must stay alive and unchanged until close. */
nxvideo_error_t nxvideo_player_open_memory(nxvideo_player_t player, const void *data, size_t size);
/* The player takes over the reader on success and closes it later. */
nxvideo_error_t nxvideo_player_open_reader(nxvideo_player_t player, const nxvideo_reader_t *reader);
nxvideo_error_t nxvideo_player_close(nxvideo_player_t player);

nxvideo_error_t nxvideo_player_info(nxvideo_player_t player, nxvideo_media_info_t *info);

nxvideo_error_t nxvideo_player_play(nxvideo_player_t player);
nxvideo_error_t nxvideo_player_pause(nxvideo_player_t player);
/* Pause and go back to the start. */
nxvideo_error_t nxvideo_player_stop(nxvideo_player_t player);
/* Exact: decoding restarts at the keyframe before the position and the
 * pictures up to it are not shown. Works in any state with media open. */
nxvideo_error_t nxvideo_player_seek(nxvideo_player_t player, double seconds);

double nxvideo_player_position(nxvideo_player_t player);    /* seconds; 0 when nothing is open */
double nxvideo_player_duration(nxvideo_player_t player);
nxvideo_state_t nxvideo_player_state(nxvideo_player_t player);

nxvideo_error_t nxvideo_player_set_volume(nxvideo_player_t player, float volume);  /* 0.0 - 1.0 */
nxvideo_error_t nxvideo_player_set_muted(nxvideo_player_t player, int muted);
/* 0.25 - 4.0. Audio is only played at exactly 1.0 (there is no time
 * stretching yet); at other rates the sink gets nothing and the system
 * clock drives the video. */
nxvideo_error_t nxvideo_player_set_rate(nxvideo_player_t player, float rate);
nxvideo_error_t nxvideo_player_set_loop(nxvideo_player_t player, int loop);

/* Attach (or with NULL, detach) the audio output. The struct is copied. */
nxvideo_error_t nxvideo_player_set_audio_sink(nxvideo_player_t player, const nxvideo_audio_sink_t *sink);

/* Drive the player. Call it from the app's loop, as often as the app
 * redraws (every 5 - 20 ms), with a steady millisecond clock such as
 * nxsys_time(). It feeds the audio sink, decodes the pictures that are due,
 * drops the ones that are already late, and calls the callbacks.
 * (1.0 took no time argument and read the clock of the host system.) */
nxvideo_error_t nxvideo_player_update(nxvideo_player_t player, uint64_t now_ms);

/* The picture that should be on screen now, as a new reference: free it
 * with nxvideo_frame_free(). NXVIDEO_ERROR_AGAIN before the first one. */
nxvideo_error_t nxvideo_player_current_frame(nxvideo_player_t player, nxvideo_frame_info_t *frame);

void nxvideo_player_on_frame(nxvideo_player_t player, nxvideo_frame_cb callback, void *userdata);
void nxvideo_player_on_state(nxvideo_player_t player, nxvideo_state_cb callback, void *userdata);
void nxvideo_player_on_error(nxvideo_player_t player, nxvideo_error_cb callback, void *userdata);
void nxvideo_player_on_progress(nxvideo_player_t player, nxvideo_progress_cb callback, void *userdata);

/* The text of the last error on this player ("" when none). */
const char *nxvideo_player_last_error(nxvideo_player_t player);
nxvideo_error_t nxvideo_player_stats(nxvideo_player_t player, nxvideo_player_stats_t *stats);

/* ===========================================================================
 * A/V sync
 * =========================================================================*/

/* For apps that play the sound themselves instead of attaching a sink:
 * tell the player where the audio is (seconds) and it becomes the clock,
 * running on from that value until the next call. A negative value turns
 * the external clock off again. */
nxvideo_error_t nxvideo_player_set_audio_clock(nxvideo_player_t player, double audio_time);

/* How far the last shown picture was from the clock, in milliseconds
 * (positive: shown late). */
double nxvideo_player_av_offset(nxvideo_player_t player);

/* Shift the video against the clock (-5000 .. 5000 ms; positive shows
 * pictures later), for outputs with a known delay. */
nxvideo_error_t nxvideo_player_set_av_offset(nxvideo_player_t player, double offset_ms);

#ifdef __cplusplus
}
#endif

#endif /* NXVIDEO_H */
