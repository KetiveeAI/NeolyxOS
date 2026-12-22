/*
 * NXAudio - decoder front end: format probe, read, seek, whole-file load
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxa_internal.h"

/* Look at the first bytes and name the codec. *err is the error to return
 * when the result is NULL. */
static const nxa_codec_t *probe(nxa_src_t *src, nxaudio_error_t *err) {
    uint8_t h[16];
    size_t n;
    uint64_t skip = 0;

    *err = NXAUDIO_ERROR_FORMAT;
    n = nxa_src_read(src, h, 12);
    if (src->io_error) { *err = NXAUDIO_ERROR_IO; return NULL; }
    if (n < 4) return NULL;

    /* An ID3v2 tag can sit in front of MP3 and of FLAC data. */
    if (n >= 10) {
        uint32_t tag = nxa_id3v2_size(h);
        if (tag) {
            if (tag > NXAUDIO_MAX_TAG_BYTES) { *err = NXAUDIO_ERROR_LIMIT; return NULL; }
            skip = tag;
            if (nxa_src_seek(src, 0) != 0 || nxa_src_skip(src, skip) != 0) { *err = NXAUDIO_ERROR_IO; return NULL; }
            n = nxa_src_read(src, h, 12);
            if (src->io_error) { *err = NXAUDIO_ERROR_IO; return NULL; }
            if (n < 4) return NULL;
        }
    }

    if (memcmp(h, "fLaC", 4) == 0) return &nxa_codec_flac;
    if (skip == 0 && n >= 12) {
        if (memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WAVE", 4) == 0) return &nxa_codec_wav;
        if (memcmp(h, "FORM", 4) == 0 && (memcmp(h + 8, "AIFF", 4) == 0 || memcmp(h + 8, "AIFC", 4) == 0))
            return &nxa_codec_aiff;
    }
    if (memcmp(h, "OggS", 4) == 0) {
        /* Ogg (Vorbis, Opus, FLAC-in-Ogg): recognised, no decoder. */
        *err = NXAUDIO_ERROR_UNSUPPORTED;
        return NULL;
    }
    /* Everything else is tried as MPEG audio: its open searches for two
     * frame headers in a row and returns NXAUDIO_ERROR_FORMAT without them. */
    return &nxa_codec_mp3;
}

nxaudio_error_t nxaudio_decoder_open(nxaudio_decoder_t **out, const nxaudio_reader_t *reader) {
    nxaudio_decoder_t *dec;
    const nxa_codec_t *codec;
    nxaudio_error_t err;
    nxaudio_reader_t rd;

    if (out) *out = NULL;
    if (!reader) return NXAUDIO_ERROR_INVALID;
    rd = *reader;
    if (!out || !rd.read) {
        if (rd.close) rd.close(rd.user);
        return NXAUDIO_ERROR_INVALID;
    }
    dec = (nxaudio_decoder_t *)nxa_calloc(1, sizeof *dec);
    if (!dec) {
        if (rd.close) rd.close(rd.user);
        return NXAUDIO_ERROR_NO_MEMORY;
    }
    nxa_src_init(&dec->src, &rd);

    codec = probe(&dec->src, &err);
    if (codec) {
        if (nxa_src_seek(&dec->src, 0) != 0) {
            /* Only a reader without seek, on a file with a tag larger than
             * the buffer, ends here. */
            err = NXAUDIO_ERROR_UNSUPPORTED;
        } else {
            dec->codec = codec;
            err = codec->open(dec);
        }
    }
    if (err == NXAUDIO_SUCCESS) {
        if (dec->info.channels == 0 || dec->info.channels > NXAUDIO_MAX_CHANNELS ||
            dec->info.sample_rate == 0 || dec->info.sample_rate > NXAUDIO_MAX_SAMPLE_RATE) {
            codec->close(dec);
            err = NXAUDIO_ERROR_LIMIT;
        }
    }
    if (err != NXAUDIO_SUCCESS) {
        if (rd.close) rd.close(rd.user);
        nxa_free(dec);
        return err;
    }
    dec->info.seekable = nxa_src_can_seek(&dec->src) ? 1u : 0u;
    *out = dec;
    return NXAUDIO_SUCCESS;
}

#ifndef NXAUDIO_NO_STDIO
nxaudio_error_t nxaudio_decoder_open_file(nxaudio_decoder_t **out, const char *path) {
    nxaudio_reader_t rd;
    nxaudio_error_t err;
    if (out) *out = NULL;
    if (!out) return NXAUDIO_ERROR_INVALID;
    err = nxaudio_reader_open_file(&rd, path);
    if (err != NXAUDIO_SUCCESS) return err;
    return nxaudio_decoder_open(out, &rd);
}
#endif

nxaudio_error_t nxaudio_decoder_open_memory(nxaudio_decoder_t **out, const void *data, size_t size) {
    nxaudio_reader_t rd;
    nxaudio_error_t err;
    if (out) *out = NULL;
    if (!out) return NXAUDIO_ERROR_INVALID;
    err = nxaudio_reader_open_memory(&rd, data, size);
    if (err != NXAUDIO_SUCCESS) return err;
    return nxaudio_decoder_open(out, &rd);
}

nxaudio_error_t nxaudio_decoder_info(const nxaudio_decoder_t *dec, nxaudio_stream_info_t *info) {
    if (!dec || !info) return NXAUDIO_ERROR_INVALID;
    *info = dec->info;
    return NXAUDIO_SUCCESS;
}

int64_t nxaudio_decoder_read(nxaudio_decoder_t *dec, float *out, size_t frames) {
    if (!dec || (!out && frames)) return NXAUDIO_ERROR_INVALID;
    if (frames > (size_t)INT64_MAX / NXAUDIO_MAX_CHANNELS) return NXAUDIO_ERROR_INVALID;
    return dec->codec->read_f32(dec, out, frames);
}

int64_t nxaudio_decoder_read_s32(nxaudio_decoder_t *dec, int32_t *out, size_t frames) {
    if (!dec || (!out && frames)) return NXAUDIO_ERROR_INVALID;
    if (frames > (size_t)INT64_MAX / NXAUDIO_MAX_CHANNELS) return NXAUDIO_ERROR_INVALID;
    if (!dec->codec->read_s32 || !dec->info.lossless) return NXAUDIO_ERROR_UNSUPPORTED;
    return dec->codec->read_s32(dec, out, frames);
}

nxaudio_error_t nxaudio_decoder_seek(nxaudio_decoder_t *dec, uint64_t frame) {
    if (!dec) return NXAUDIO_ERROR_INVALID;
    if (!nxa_src_can_seek(&dec->src)) return NXAUDIO_ERROR_UNSUPPORTED;
    return dec->codec->seek(dec, frame);
}

uint64_t nxaudio_decoder_tell(const nxaudio_decoder_t *dec) {
    return dec ? dec->codec->tell(dec) : 0;
}

int nxaudio_decoder_verified(const nxaudio_decoder_t *dec) {
    if (!dec || !dec->codec->verified) return 0;
    return dec->codec->verified(dec);
}

void nxaudio_decoder_close(nxaudio_decoder_t *dec) {
    if (!dec) return;
    dec->codec->close(dec);
    if (dec->src.rd.close) dec->src.rd.close(dec->src.rd.user);
    nxa_free(dec);
}

/* ============ Whole-file load ============ */
void nxaudio_pcm_free(nxaudio_pcm_t *pcm) {
    if (!pcm) return;
    nxa_free(pcm->samples);
    memset(pcm, 0, sizeof *pcm);
}

static nxaudio_error_t load_from(nxaudio_decoder_t *dec, nxaudio_pcm_t *pcm) {
    const uint32_t ch = dec->info.channels;
    uint64_t cap_frames, frames = 0;
    float *buf;

    /* Start from the declared length when there is one, but never trust it
     * for more than a first guess: the buffer grows as frames arrive. */
    cap_frames = dec->info.total_frames ? dec->info.total_frames : 65536;
    if (cap_frames > NXAUDIO_MAX_LOAD_SAMPLES / ch) {
        if (dec->info.total_frames) return NXAUDIO_ERROR_LIMIT;
        cap_frames = NXAUDIO_MAX_LOAD_SAMPLES / ch;
    }
    if (cap_frames > 1u << 20) cap_frames = 1u << 20;
    buf = (float *)nxa_alloc((size_t)cap_frames * ch * sizeof(float));
    if (!buf) return NXAUDIO_ERROR_NO_MEMORY;

    for (;;) {
        int64_t n;
        if (frames == cap_frames) {
            uint64_t ncap = cap_frames * 2;
            float *nb;
            if (ncap > NXAUDIO_MAX_LOAD_SAMPLES / ch) ncap = NXAUDIO_MAX_LOAD_SAMPLES / ch;
            if (ncap <= cap_frames) { nxa_free(buf); return NXAUDIO_ERROR_LIMIT; }
            nb = (float *)nxa_alloc((size_t)ncap * ch * sizeof(float));
            if (!nb) { nxa_free(buf); return NXAUDIO_ERROR_NO_MEMORY; }
            memcpy(nb, buf, (size_t)frames * ch * sizeof(float));
            nxa_free(buf);
            buf = nb;
            cap_frames = ncap;
        }
        n = nxaudio_decoder_read(dec, buf + frames * ch, (size_t)(cap_frames - frames));
        if (n < 0) { nxa_free(buf); return (nxaudio_error_t)n; }
        if (n == 0) break;
        frames += (uint64_t)n;
    }
    if (frames == 0) { nxa_free(buf); return NXAUDIO_ERROR_CORRUPT; }
    pcm->samples = buf;
    pcm->frames = frames;
    pcm->sample_rate = dec->info.sample_rate;
    pcm->channels = ch;
    pcm->codec = dec->info.codec;
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_load(const nxaudio_reader_t *reader, nxaudio_pcm_t *pcm) {
    nxaudio_decoder_t *dec = NULL;
    nxaudio_error_t err;
    if (!pcm) {
        if (reader && reader->close) reader->close(reader->user);
        return NXAUDIO_ERROR_INVALID;
    }
    memset(pcm, 0, sizeof *pcm);
    err = nxaudio_decoder_open(&dec, reader);
    if (err != NXAUDIO_SUCCESS) return err;
    err = load_from(dec, pcm);
    nxaudio_decoder_close(dec);
    return err;
}

#ifndef NXAUDIO_NO_STDIO
nxaudio_error_t nxaudio_load_file(const char *path, nxaudio_pcm_t *pcm) {
    nxaudio_reader_t rd;
    nxaudio_error_t err;
    if (!pcm) return NXAUDIO_ERROR_INVALID;
    memset(pcm, 0, sizeof *pcm);
    err = nxaudio_reader_open_file(&rd, path);
    if (err != NXAUDIO_SUCCESS) return err;
    return nxaudio_load(&rd, pcm);
}
#endif

nxaudio_error_t nxaudio_load_memory(const void *data, size_t size, nxaudio_pcm_t *pcm) {
    nxaudio_reader_t rd;
    nxaudio_error_t err;
    if (!pcm) return NXAUDIO_ERROR_INVALID;
    memset(pcm, 0, sizeof *pcm);
    err = nxaudio_reader_open_memory(&rd, data, size);
    if (err != NXAUDIO_SUCCESS) return err;
    return nxaudio_load(&rd, pcm);
}
