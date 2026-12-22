/*
 * NXAudio - uncompressed PCM: sample conversion, WAV and AIFF / AIFF-C
 *
 * WAV:  RIFF/WAVE with a 'fmt ' chunk of type PCM (1), IEEE float (3) or
 *       EXTENSIBLE (0xFFFE) carrying one of those. 8-bit unsigned, 16/24/32
 *       bit signed, 32/64 bit float, little-endian.
 * AIFF: FORM/AIFF, and FORM/AIFC with compression NONE, sowt (little-endian
 *       16 bit), fl32 and fl64. 8/16/24/32 bit signed, big-endian.
 * Other compression types are refused with NXAUDIO_ERROR_UNSUPPORTED.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include "nxa_internal.h"

/* ============ Sample conversion ============ */
static inline int32_t sext24(uint32_t v) {
    return (int32_t)((v ^ 0x800000u) - 0x800000u);
}

static float f32_from_bits(uint32_t u) {
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

static float f64_from_bits(uint64_t u) {
    double d;
    memcpy(&d, &u, sizeof d);
    /* NaN and infinities in a file become silence instead of poisoning
     * every filter after the decoder. */
    if (!(d == d) || d > 3.0e38 || d < -3.0e38) return 0.0f;
    return (float)d;
}

static void convert(nxa_pcm_layout_t layout, const uint8_t *p, size_t samples, float *of, int32_t *oi) {
    for (size_t i = 0; i < samples; i++) {
        int32_t v = 0;
        float f = 0.0f;
        switch (layout) {
        case NXA_PCM_U8:    v = (int32_t)p[0] - 128; f = (float)v / 128.0f; p += 1; break;
        case NXA_PCM_S8:    v = (int8_t)p[0]; f = (float)v / 128.0f; p += 1; break;
        case NXA_PCM_S16LE: v = (int16_t)nxa_rd16le(p); f = (float)v / 32768.0f; p += 2; break;
        case NXA_PCM_S16BE: v = (int16_t)nxa_rd16be(p); f = (float)v / 32768.0f; p += 2; break;
        case NXA_PCM_S24LE: v = sext24((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
                            f = (float)v / 8388608.0f; p += 3; break;
        case NXA_PCM_S24BE: v = sext24((uint32_t)p[2] | ((uint32_t)p[1] << 8) | ((uint32_t)p[0] << 16));
                            f = (float)v / 8388608.0f; p += 3; break;
        case NXA_PCM_S32LE: v = (int32_t)nxa_rd32le(p); f = (float)((double)v / 2147483648.0); p += 4; break;
        case NXA_PCM_S32BE: v = (int32_t)nxa_rd32be(p); f = (float)((double)v / 2147483648.0); p += 4; break;
        case NXA_PCM_F32LE: f = f32_from_bits(nxa_rd32le(p)); if (!(f == f) || f > 3.0e38f || f < -3.0e38f) f = 0.0f; p += 4; break;
        case NXA_PCM_F32BE: f = f32_from_bits(nxa_rd32be(p)); if (!(f == f) || f > 3.0e38f || f < -3.0e38f) f = 0.0f; p += 4; break;
        case NXA_PCM_F64LE: f = f64_from_bits((uint64_t)nxa_rd32le(p) | ((uint64_t)nxa_rd32le(p + 4) << 32)); p += 8; break;
        case NXA_PCM_F64BE: f = f64_from_bits((uint64_t)nxa_rd32be(p + 4) | ((uint64_t)nxa_rd32be(p) << 32)); p += 8; break;
        }
        if (of) of[i] = f;
        if (oi) oi[i] = v;
    }
}

int64_t nxa_pcm_read(nxaudio_decoder_t *dec, nxa_pcm_stream_t *st, float *out_f, int32_t *out_i, size_t frames) {
    uint8_t tmp[4096];
    const uint32_t ch = dec->info.channels;
    const size_t max_frames = sizeof tmp / st->block_align;
    size_t done = 0;

    if (st->pos >= st->total_frames) return 0;
    if ((uint64_t)frames > st->total_frames - st->pos) frames = (size_t)(st->total_frames - st->pos);
    while (done < frames) {
        size_t want = frames - done, got;
        if (want > max_frames) want = max_frames;
        got = nxa_src_read(&dec->src, tmp, want * st->block_align) / st->block_align;
        if (got == 0) break;
        convert(st->layout, tmp, got * ch, out_f ? out_f + done * ch : NULL, out_i ? out_i + done * ch : NULL);
        done += got;
        if (got < want) break;
    }
    st->pos += done;
    if (done == 0) {
        if (dec->src.io_error) return NXAUDIO_ERROR_IO;
        /* The file ended before the length its header declared. */
        st->total_frames = st->pos;
    }
    return (int64_t)done;
}

nxaudio_error_t nxa_pcm_seek(nxaudio_decoder_t *dec, nxa_pcm_stream_t *st, uint64_t frame) {
    if (frame > st->total_frames) frame = st->total_frames;
    if (nxa_src_seek(&dec->src, st->data_offset + frame * st->block_align) != 0) return NXAUDIO_ERROR_IO;
    st->pos = frame;
    return NXAUDIO_SUCCESS;
}

/* Fill the stream geometry once format and data position are known.
 * data_bytes is the declared size of the sample data; it is cut to what the
 * source really holds when the source knows its size. */
static nxaudio_error_t pcm_finish(nxaudio_decoder_t *dec, nxa_pcm_stream_t *st, uint32_t channels,
                                  uint32_t rate, uint64_t data_offset, uint64_t data_bytes,
                                  uint64_t declared_frames, int have_declared) {
    int64_t size = nxa_src_size(&dec->src);
    if (channels == 0 || channels > NXAUDIO_MAX_CHANNELS || rate == 0 || rate > NXAUDIO_MAX_SAMPLE_RATE)
        return NXAUDIO_ERROR_LIMIT;
    st->block_align = st->bytes_per_sample * channels;
    st->data_offset = data_offset;
    if (size >= 0) {
        uint64_t avail = (uint64_t)size > data_offset ? (uint64_t)size - data_offset : 0;
        if (data_bytes > avail) data_bytes = avail;
    }
    st->total_frames = data_bytes / st->block_align;
    if (have_declared && declared_frames < st->total_frames) st->total_frames = declared_frames;
    st->pos = 0;
    dec->info.sample_rate = rate;
    dec->info.channels = channels;
    dec->info.bits_per_sample = st->bytes_per_sample * 8;
    dec->info.is_float = (st->layout >= NXA_PCM_F32LE) ? 1u : 0u;
    dec->info.lossless = dec->info.is_float ? 0u : 1u;
    /* A size the header did not give and the source does not know. */
    dec->info.total_frames = (data_bytes >= UINT64_MAX / 2) ? 0 : st->total_frames;
    if (nxa_src_seek(&dec->src, data_offset) != 0) return NXAUDIO_ERROR_IO;
    return NXAUDIO_SUCCESS;
}

static int64_t pcm_read_f32(nxaudio_decoder_t *dec, float *out, size_t frames) {
    return nxa_pcm_read(dec, (nxa_pcm_stream_t *)dec->priv, out, NULL, frames);
}

static int64_t pcm_read_s32(nxaudio_decoder_t *dec, int32_t *out, size_t frames) {
    return nxa_pcm_read(dec, (nxa_pcm_stream_t *)dec->priv, NULL, out, frames);
}

static nxaudio_error_t pcm_seek(nxaudio_decoder_t *dec, uint64_t frame) {
    return nxa_pcm_seek(dec, (nxa_pcm_stream_t *)dec->priv, frame);
}

static uint64_t pcm_tell(const nxaudio_decoder_t *dec) {
    return ((const nxa_pcm_stream_t *)dec->priv)->pos;
}

static void pcm_close(nxaudio_decoder_t *dec) {
    nxa_free(dec->priv);
    dec->priv = NULL;
}

/* ============ WAV ============ */
static nxaudio_error_t wav_open(nxaudio_decoder_t *dec) {
    nxa_src_t *s = &dec->src;
    uint8_t h[40];
    nxa_pcm_stream_t *st;
    uint32_t channels = 0, rate = 0, bits = 0, tag = 0;
    int have_fmt = 0;
    nxaudio_error_t err;

    if (nxa_src_read(s, h, 12) != 12) return NXAUDIO_ERROR_CORRUPT;
    for (;;) {
        uint32_t size;
        uint64_t body;
        if (nxa_src_read(s, h, 8) != 8) return s->io_error ? NXAUDIO_ERROR_IO : NXAUDIO_ERROR_CORRUPT;
        size = nxa_rd32le(h + 4);
        body = nxa_src_tell(s);
        if (memcmp(h, "fmt ", 4) == 0) {
            size_t want = size < 40 ? size : 40;
            if (size < 16 || nxa_src_read(s, h, want) != want) return NXAUDIO_ERROR_CORRUPT;
            tag = nxa_rd16le(h);
            channels = nxa_rd16le(h + 2);
            rate = nxa_rd32le(h + 4);
            bits = nxa_rd16le(h + 14);
            if (tag == 0xFFFE) {
                if (size < 40) return NXAUDIO_ERROR_CORRUPT;
                tag = nxa_rd16le(h + 24);   /* first field of the SubFormat GUID */
            }
            have_fmt = 1;
        } else if (memcmp(h, "data", 4) == 0) {
            uint64_t data_bytes = size;
            if (!have_fmt) return NXAUDIO_ERROR_CORRUPT;
            /* 0 and 0xFFFFFFFF are written by encoders that could not go
             * back to fill in the size: the data runs to the end. */
            if (size == 0 || size == 0xFFFFFFFFu) data_bytes = UINT64_MAX / 2;
            if (tag != 1 && tag != 3) return NXAUDIO_ERROR_UNSUPPORTED;
            st = (nxa_pcm_stream_t *)nxa_calloc(1, sizeof *st);
            if (!st) return NXAUDIO_ERROR_NO_MEMORY;
            if (tag == 1 && bits == 8)        { st->layout = NXA_PCM_U8;    st->bytes_per_sample = 1; }
            else if (tag == 1 && bits == 16)  { st->layout = NXA_PCM_S16LE; st->bytes_per_sample = 2; }
            else if (tag == 1 && bits == 24)  { st->layout = NXA_PCM_S24LE; st->bytes_per_sample = 3; }
            else if (tag == 1 && bits == 32)  { st->layout = NXA_PCM_S32LE; st->bytes_per_sample = 4; }
            else if (tag == 3 && bits == 32)  { st->layout = NXA_PCM_F32LE; st->bytes_per_sample = 4; }
            else if (tag == 3 && bits == 64)  { st->layout = NXA_PCM_F64LE; st->bytes_per_sample = 8; }
            else { nxa_free(st); return NXAUDIO_ERROR_UNSUPPORTED; }
            dec->info.codec = NXAUDIO_CODEC_WAV;
            err = pcm_finish(dec, st, channels, rate, body, data_bytes, 0, 0);
            if (err != NXAUDIO_SUCCESS) { nxa_free(st); return err; }
            dec->priv = st;
            return NXAUDIO_SUCCESS;
        }
        /* Next chunk: bodies are padded to an even size. */
        if (nxa_src_skip(s, (body + size + (size & 1)) - nxa_src_tell(s)) != 0) return NXAUDIO_ERROR_IO;
    }
}

const nxa_codec_t nxa_codec_wav = {
    "wav", wav_open, pcm_read_f32, pcm_read_s32, pcm_seek, pcm_tell, NULL, pcm_close,
};

/* ============ AIFF / AIFF-C ============ */

/* 80-bit IEEE 754 extended, big-endian, as a rate in Hz (rounded). 0 when
 * it is negative, not finite or out of range. */
static uint32_t aiff_rate(const uint8_t *p) {
    int exp = ((p[0] & 0x7f) << 8) | p[1];
    uint64_t mant = ((uint64_t)nxa_rd32be(p + 2) << 32) | nxa_rd32be(p + 6);
    int shift;
    if ((p[0] & 0x80) || exp == 0x7fff || mant == 0) return 0;
    shift = 16383 + 63 - exp;      /* value = mant >> shift */
    if (shift < 32 || shift > 63) return 0;
    return (uint32_t)((mant + (1ull << (shift - 1))) >> shift);
}

static nxaudio_error_t aiff_open(nxaudio_decoder_t *dec) {
    nxa_src_t *s = &dec->src;
    uint8_t h[32];
    nxa_pcm_stream_t *st;
    uint32_t channels = 0, rate = 0, bits = 0, frames = 0;
    int have_comm = 0, is_aifc, le = 0, flt = 0;
    nxaudio_error_t err;

    if (nxa_src_read(s, h, 12) != 12) return NXAUDIO_ERROR_CORRUPT;
    is_aifc = memcmp(h + 8, "AIFC", 4) == 0;
    for (;;) {
        uint32_t size;
        uint64_t body;
        if (nxa_src_read(s, h, 8) != 8) return s->io_error ? NXAUDIO_ERROR_IO : NXAUDIO_ERROR_CORRUPT;
        size = nxa_rd32be(h + 4);
        body = nxa_src_tell(s);
        if (memcmp(h, "COMM", 4) == 0) {
            size_t want = is_aifc ? 22 : 18;
            if (size < want || nxa_src_read(s, h, want) != want) return NXAUDIO_ERROR_CORRUPT;
            channels = nxa_rd16be(h);
            frames = nxa_rd32be(h + 2);
            bits = nxa_rd16be(h + 6);
            rate = aiff_rate(h + 8);
            if (is_aifc) {
                const uint8_t *c = h + 18;
                if (memcmp(c, "NONE", 4) == 0 || memcmp(c, "twos", 4) == 0) { /* big-endian PCM */ }
                else if (memcmp(c, "sowt", 4) == 0) le = 1;
                else if (memcmp(c, "fl32", 4) == 0 || memcmp(c, "FL32", 4) == 0) { flt = 1; bits = 32; }
                else if (memcmp(c, "fl64", 4) == 0 || memcmp(c, "FL64", 4) == 0) { flt = 1; bits = 64; }
                else return NXAUDIO_ERROR_UNSUPPORTED;
            }
            have_comm = 1;
        } else if (memcmp(h, "SSND", 4) == 0) {
            uint32_t offset;
            uint32_t bytes;
            if (!have_comm) return NXAUDIO_ERROR_CORRUPT;   /* COMM after SSND is legal but not handled */
            if (size < 8 || nxa_src_read(s, h, 8) != 8) return NXAUDIO_ERROR_CORRUPT;
            offset = nxa_rd32be(h);
            if (offset > size - 8) return NXAUDIO_ERROR_CORRUPT;
            if (bits == 0 || bits > 64 || rate == 0) return NXAUDIO_ERROR_CORRUPT;
            bytes = (bits + 7) / 8;
            st = (nxa_pcm_stream_t *)nxa_calloc(1, sizeof *st);
            if (!st) return NXAUDIO_ERROR_NO_MEMORY;
            st->bytes_per_sample = bytes;
            if (flt && bytes == 4)       st->layout = NXA_PCM_F32BE;
            else if (flt && bytes == 8)  st->layout = NXA_PCM_F64BE;
            else if (!flt && bytes == 1) st->layout = NXA_PCM_S8;
            else if (!flt && bytes == 2) st->layout = le ? NXA_PCM_S16LE : NXA_PCM_S16BE;
            else if (!flt && bytes == 3) st->layout = le ? NXA_PCM_S24LE : NXA_PCM_S24BE;
            else if (!flt && bytes == 4) st->layout = le ? NXA_PCM_S32LE : NXA_PCM_S32BE;
            else { nxa_free(st); return NXAUDIO_ERROR_UNSUPPORTED; }
            dec->info.codec = NXAUDIO_CODEC_AIFF;
            err = pcm_finish(dec, st, channels, rate, body + 8 + offset, (uint64_t)size - 8 - offset, frames, 1);
            if (err != NXAUDIO_SUCCESS) { nxa_free(st); return err; }
            dec->priv = st;
            return NXAUDIO_SUCCESS;
        }
        if (nxa_src_skip(s, (body + size + (size & 1)) - nxa_src_tell(s)) != 0) return NXAUDIO_ERROR_IO;
    }
}

const nxa_codec_t nxa_codec_aiff = {
    "aiff", aiff_open, pcm_read_f32, pcm_read_s32, pcm_seek, pcm_tell, NULL, pcm_close,
};
