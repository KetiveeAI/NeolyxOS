/*
 * NXAudio - audio sink for the NXVideo player
 *
 * NXVideo decodes a file's sound and hands it to an nxvideo_audio_sink_t;
 * it has no output of its own. This adapter is that sink: it puts the sound
 * into a queue voice of an NXAudio mixer, which resamples it to the mixer's
 * rate and mixes it with everything else, and it tells the player how much
 * sound is still on its way to the speaker, which the player uses as its
 * clock for the pictures.
 *
 *   nxaudio_mixer_t *mixer;  nxaudio_output_t *out;      (opened elsewhere)
 *   nxaudio_video_sink_t *vs;
 *   nxvideo_audio_sink_t sink;
 *   nxaudio_video_sink_create(&vs, mixer, out, 0);
 *   nxaudio_video_sink_get(vs, &sink);
 *   nxvideo_player_set_audio_sink(player, &sink);
 *   for (;;) {                           the app's loop, every 5 - 20 ms
 *       uint64_t now = nxsys_time();
 *       nxvideo_player_update(player, now);
 *       nxaudio_output_pump(out, mixer, now);
 *   }
 *   nxvideo_player_set_audio_sink(player, NULL);
 *   nxaudio_video_sink_destroy(vs);
 *
 * This header needs the NXVideo headers on the include path. It is not part
 * of <nxaudio/nxaudio.h>, and src/sink/video_sink.c is only built when
 * NXVideo is there: NXAudio itself does not depend on NXVideo.
 *
 * Single-threaded like the rest of NXAudio: the sink's functions are called
 * from nxvideo_player_update() and must not run at the same time as
 * nxaudio_mixer_render().
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#ifndef NXAUDIO_VIDEO_SINK_H
#define NXAUDIO_VIDEO_SINK_H

#include <nxvideo/nxvideo.h>
#include "nxaudio_mixer.h"
#include "nxaudio_output.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nxaudio_video_sink nxaudio_video_sink_t;

/* queue_ms: how much sound the adapter holds at most, 0 for 500 ms; allowed
 * 300 to 5000 (the player keeps about 250 ms queued).
 * output: the output the mixer is pumped into, so that its queue counts as
 * "not yet heard"; NULL when the mixer is rendered some other way (then only
 * the adapter's own queue is reported). The mixer and the output must stay
 * alive until the adapter is destroyed. */
nxaudio_error_t nxaudio_video_sink_create(nxaudio_video_sink_t **out, nxaudio_mixer_t *mixer,
                                          nxaudio_output_t *output, uint32_t queue_ms);

/* Removes the voice from the mixer. Detach the sink from the player first. */
void nxaudio_video_sink_destroy(nxaudio_video_sink_t *vs);

/* Fill the struct to pass to nxvideo_player_set_audio_sink(). The sink
 * takes float samples (NXVIDEO_SINK_F32). */
nxaudio_error_t nxaudio_video_sink_get(nxaudio_video_sink_t *vs, nxvideo_audio_sink_t *sink);

/* The mixer voice the sound plays on, for gain and pan; NXAUDIO_ERROR_STATE
 * (negative) before the player wrote the first sound. The voice is made
 * again when the stream's rate or channel count changes. */
nxaudio_voice_t nxaudio_video_sink_voice(const nxaudio_video_sink_t *vs);

/* Gain and pan that are applied to the voice, also when it is made again. */
nxaudio_error_t nxaudio_video_sink_set_gain(nxaudio_video_sink_t *vs, float gain);
nxaudio_error_t nxaudio_video_sink_set_pan(nxaudio_video_sink_t *vs, float pan);

/* Frames the player has written, in the stream's own rate. */
uint64_t nxaudio_video_sink_frames_written(const nxaudio_video_sink_t *vs);

#ifdef __cplusplus
}
#endif

#endif /* NXAUDIO_VIDEO_SINK_H */
