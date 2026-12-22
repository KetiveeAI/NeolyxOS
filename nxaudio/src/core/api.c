/*
 * NXAudio - handle API (contexts, buffers, objects, streams, devices)
 *
 * The NXAudio 1.0 entry points, implemented on the mixer and the output
 * layer. Handles are small positive numbers looked up in fixed tables; a
 * handle is never reused within one init/shutdown cycle until the counter
 * wraps, so a stale handle is refused instead of reaching another object.
 *
 * Copyright (c) 2025-2026 KetiveeAI
 * SPDX-License-Identifier: MIT
 */

#include <math.h>
#include "nxa_internal.h"
#include "nxaudio/nxaudio.h"

typedef struct {
    int32_t             id;         /* 0: free */
    nxaudio_mixer_t    *mixer;
    nxaudio_output_t   *output;
    nxaudio_context_config_t config;
    nxaudio_listener_t  listener;
    int                 suspended;
} context_t;

typedef struct {
    int32_t     id;
    float      *samples;
    uint64_t    frames;
    uint32_t    rate, channels;
    uint32_t    refs;               /* objects playing it */
    int         dead;               /* destroy was called while refs > 0 */
} buffer_t;

typedef struct {
    int32_t         id;
    int32_t         ctx_id;
    int             buf_slot;
    nxaudio_voice_t voice;
    nxaudio_object_config_t config;
    int             started;        /* play was called at least once */
} object_t;

typedef struct {
    int32_t         id;
    int32_t         ctx_id;
    nxaudio_voice_t voice;
    nxaudio_format_t format;
    uint32_t        channels;
} stream_t;

static struct {
    int         initialized;
    context_t   contexts[NXAUDIO_MAX_CONTEXTS];
    buffer_t    buffers[NXAUDIO_MAX_BUFFERS];
    object_t    objects[NXAUDIO_MAX_OBJECTS];
    stream_t    streams[NXAUDIO_MAX_STREAMS];
    int32_t     next_id;
} g;

static int32_t new_id(void) {
    if (g.next_id <= 0 || g.next_id == INT32_MAX) g.next_id = 1;
    return g.next_id++;
}

static context_t *find_context(int32_t id) {
    if (!g.initialized || id <= 0) return NULL;
    for (int i = 0; i < NXAUDIO_MAX_CONTEXTS; i++) if (g.contexts[i].id == id) return &g.contexts[i];
    return NULL;
}

static buffer_t *find_buffer(int32_t id) {
    if (!g.initialized || id <= 0) return NULL;
    for (int i = 0; i < NXAUDIO_MAX_BUFFERS; i++) if (g.buffers[i].id == id && !g.buffers[i].dead) return &g.buffers[i];
    return NULL;
}

static object_t *find_object(int32_t id) {
    if (!g.initialized || id <= 0) return NULL;
    for (int i = 0; i < NXAUDIO_MAX_OBJECTS; i++) if (g.objects[i].id == id) return &g.objects[i];
    return NULL;
}

static stream_t *find_stream(int32_t id) {
    if (!g.initialized || id <= 0) return NULL;
    for (int i = 0; i < NXAUDIO_MAX_STREAMS; i++) if (g.streams[i].id == id) return &g.streams[i];
    return NULL;
}

/* ============ System ============ */
nxaudio_error_t nxaudio_init(void) {
    if (g.initialized) return NXAUDIO_SUCCESS;
    memset(&g, 0, sizeof g);
    g.next_id = 1;
    g.initialized = 1;
    return NXAUDIO_SUCCESS;
}

static void buffer_release(buffer_t *b) {
    nxa_free(b->samples);
    memset(b, 0, sizeof *b);
}

static void object_release(object_t *o) {
    context_t *c = find_context(o->ctx_id);
    buffer_t *b = &g.buffers[o->buf_slot];
    if (c) (void)nxaudio_voice_remove(c->mixer, o->voice);
    if (b->refs > 0 && --b->refs == 0 && b->dead) buffer_release(b);
    memset(o, 0, sizeof *o);
}

static void context_release(context_t *c) {
    for (int i = 0; i < NXAUDIO_MAX_OBJECTS; i++)
        if (g.objects[i].id && g.objects[i].ctx_id == c->id) object_release(&g.objects[i]);
    for (int i = 0; i < NXAUDIO_MAX_STREAMS; i++)
        if (g.streams[i].id && g.streams[i].ctx_id == c->id) memset(&g.streams[i], 0, sizeof g.streams[i]);
    nxaudio_output_close(c->output);
    nxaudio_mixer_destroy(c->mixer);    /* frees the voices of the objects and streams above */
    memset(c, 0, sizeof *c);
}

void nxaudio_shutdown(void) {
    if (!g.initialized) return;
    for (int i = 0; i < NXAUDIO_MAX_CONTEXTS; i++) if (g.contexts[i].id) context_release(&g.contexts[i]);
    for (int i = 0; i < NXAUDIO_MAX_BUFFERS; i++) if (g.buffers[i].id) buffer_release(&g.buffers[i]);
    memset(&g, 0, sizeof g);
}

/* ============ Devices ============ */
static const struct {
    const char *id;
    const char *name;
    int available;
} g_devices[] = {
    { "neolyx",  "System output (not available: no kernel audio path yet)", 0 },
    { "null",    "Null output (discards audio, keeps time)", 1 },
    { "wavfile", "WAV file writer", 1 },
};
#define DEVICE_COUNT ((int)(sizeof g_devices / sizeof g_devices[0]))

static const nxaudio_backend_t *device_backend(int index) {
    switch (index) {
    case 0: return nxaudio_backend_neolyx();
    case 1: return nxaudio_backend_null();
    case 2: return nxaudio_backend_wavfile();
    default: return NULL;
    }
}

int nxaudio_device_count(void) {
    return DEVICE_COUNT;
}

nxaudio_error_t nxaudio_device_info(int index, nxaudio_device_info_t *info) {
    if (!info || index < 0 || index >= DEVICE_COUNT) return NXAUDIO_ERROR_INVALID;
    memset(info, 0, sizeof *info);
    strncpy(info->name, g_devices[index].name, sizeof info->name - 1);
    strncpy(info->id, g_devices[index].id, sizeof info->id - 1);
    info->channels = 2;
    info->sample_rate = 48000;
    info->format = NXAUDIO_FORMAT_F32;
    info->is_default = index == 0;
    info->is_output = 1;
    info->available = (uint8_t)(g_devices[index].available && device_backend(index) != NULL);
    return NXAUDIO_SUCCESS;
}

nxaudio_device_t nxaudio_device_default_output(void) {
    /* The default device is "neolyx"; it is reported only once it works. */
    return g_devices[0].available ? 0 : NXAUDIO_INVALID_HANDLE;
}

nxaudio_device_t nxaudio_device_find(const char *id) {
    if (!id) return NXAUDIO_INVALID_HANDLE;
    for (int i = 0; i < DEVICE_COUNT; i++) if (strcmp(g_devices[i].id, id) == 0) return i;
    return NXAUDIO_INVALID_HANDLE;
}

/* ============ Contexts ============ */
nxaudio_context_t nxaudio_context_create_ex(const nxaudio_context_config_t *config) {
    context_t *c = NULL;
    nxaudio_mixer_config_t mc;
    if (!g.initialized || !config) return NXAUDIO_INVALID_HANDLE;
    if ((unsigned)config->distance_model > NXAUDIO_DISTANCE_NONE) return NXAUDIO_INVALID_HANDLE;
    if (!(config->doppler_factor >= 0.0f) || !(config->speed_of_sound >= 0.0f)) return NXAUDIO_INVALID_HANDLE;
    for (int i = 0; i < NXAUDIO_MAX_CONTEXTS; i++) if (!g.contexts[i].id) { c = &g.contexts[i]; break; }
    if (!c) return NXAUDIO_INVALID_HANDLE;
    mc.sample_rate = config->sample_rate;
    mc.channels = 2;
    mc.max_voices = config->max_objects ? config->max_objects : 64;
    if (nxaudio_mixer_create(&c->mixer, &mc) != NXAUDIO_SUCCESS) return NXAUDIO_INVALID_HANDLE;
    c->config = *config;
    c->config.sample_rate = nxaudio_mixer_sample_rate(c->mixer);
    if (c->config.speed_of_sound == 0.0f) c->config.speed_of_sound = 343.3f;
    c->listener.orientation.w = 1.0f;
    c->listener.gain = 1.0f;
    c->id = new_id();
    return c->id;
}

nxaudio_context_t nxaudio_context_create(void) {
    nxaudio_context_config_t config;
    memset(&config, 0, sizeof config);
    config.distance_model = NXAUDIO_DISTANCE_INVERSE;
    config.doppler_factor = 1.0f;
    return nxaudio_context_create_ex(&config);
}

void nxaudio_context_destroy(nxaudio_context_t ctx) {
    context_t *c = find_context(ctx);
    if (c) context_release(c);
}

/* v rotated by the inverse of q (q need not be normalised; a zero q is the
 * identity). */
static nxaudio_vec3_t rotate_inverse(nxaudio_quat_t q, nxaudio_vec3_t v) {
    float n = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    float x, y, z, w, tx, ty, tz;
    nxaudio_vec3_t r;
    if (!(n > 1.0e-12f)) return v;
    x = -q.x / n; y = -q.y / n; z = -q.z / n; w = q.w / n;
    tx = 2.0f * (y * v.z - z * v.y);
    ty = 2.0f * (z * v.x - x * v.z);
    tz = 2.0f * (x * v.y - y * v.x);
    r.x = v.x + w * tx + (y * tz - z * ty);
    r.y = v.y + w * ty + (z * tx - x * tz);
    r.z = v.z + w * tz + (x * ty - y * tx);
    return r;
}

/* Push an object's gain, pan and pitch to its voice. */
static void object_apply(const context_t *c, const object_t *o) {
    const nxaudio_object_config_t *cf = &o->config;
    float gain = cf->gain * c->listener.gain;
    float pan = 0.0f;
    float pitch = cf->pitch > 0.0f ? cf->pitch : 1.0f;

    if (cf->spatial) {
        nxaudio_vec3_t rel = { cf->position.x - c->listener.position.x, cf->position.y - c->listener.position.y,
                               cf->position.z - c->listener.position.z };
        float dist = sqrtf(rel.x * rel.x + rel.y * rel.y + rel.z * rel.z);
        float mind = cf->min_distance > 0.0f ? cf->min_distance : 1.0f;
        float maxd = cf->max_distance > 0.0f ? cf->max_distance : 100.0f;
        float roll = cf->rolloff > 0.0f ? cf->rolloff : 1.0f;
        float d = dist, att = 1.0f;
        if (maxd < mind) maxd = mind;
        if (d < mind) d = mind;
        if (d > maxd) d = maxd;
        switch (c->config.distance_model) {
        case NXAUDIO_DISTANCE_INVERSE:     att = mind / (mind + roll * (d - mind)); break;
        case NXAUDIO_DISTANCE_LINEAR:      att = maxd > mind ? 1.0f - roll * (d - mind) / (maxd - mind) : 1.0f; break;
        case NXAUDIO_DISTANCE_EXPONENTIAL: att = powf(d / mind, -roll); break;
        case NXAUDIO_DISTANCE_NONE:        break;
        }
        if (!(att >= 0.0f)) att = 0.0f;
        if (att > 1.0f) att = 1.0f;
        gain *= att;
        if (dist > 1.0e-6f) {
            nxaudio_vec3_t local = rotate_inverse(c->listener.orientation, rel);
            pan = local.x / dist;
            if (pan > 1.0f) pan = 1.0f; else if (pan < -1.0f) pan = -1.0f;
            if (c->config.doppler_factor > 0.0f) {
                /* Speeds along the line from the source to the listener. */
                const float cs = c->config.speed_of_sound, df = c->config.doppler_factor;
                float vl = -(rel.x * c->listener.velocity.x + rel.y * c->listener.velocity.y +
                             rel.z * c->listener.velocity.z) / dist;
                float vs = -(rel.x * cf->velocity.x + rel.y * cf->velocity.y + rel.z * cf->velocity.z) / dist;
                float lim = cs / df * 0.99f;
                if (vl > lim) vl = lim; else if (vl < -lim) vl = -lim;
                if (vs > lim) vs = lim; else if (vs < -lim) vs = -lim;
                pitch *= (cs - df * vl) / (cs - df * vs);
            }
        }
    }
    if (!(gain >= 0.0f)) gain = 0.0f;
    if (gain > 1.0e6f) gain = 1.0e6f;
    (void)nxaudio_voice_set_gain(c->mixer, o->voice, gain);
    (void)nxaudio_voice_set_pan(c->mixer, o->voice, pan);
    /* A pitch the resampler cannot reach keeps the last valid one. */
    (void)nxaudio_voice_set_pitch(c->mixer, o->voice, pitch);
    (void)nxaudio_voice_set_loop(c->mixer, o->voice, cf->looping);
}

static void context_apply_all(const context_t *c) {
    for (int i = 0; i < NXAUDIO_MAX_OBJECTS; i++)
        if (g.objects[i].id && g.objects[i].ctx_id == c->id) object_apply(c, &g.objects[i]);
}

static int finite3(nxaudio_vec3_t v) {
    return v.x == v.x && v.y == v.y && v.z == v.z && fabsf(v.x) < 1.0e18f && fabsf(v.y) < 1.0e18f && fabsf(v.z) < 1.0e18f;
}

nxaudio_error_t nxaudio_context_set_listener(nxaudio_context_t ctx, const nxaudio_listener_t *listener) {
    context_t *c = find_context(ctx);
    if (!c || !listener) return NXAUDIO_ERROR_INVALID;
    if (!finite3(listener->position) || !finite3(listener->velocity) || !(listener->gain >= 0.0f) ||
        !(listener->orientation.x == listener->orientation.x && listener->orientation.y == listener->orientation.y &&
          listener->orientation.z == listener->orientation.z && listener->orientation.w == listener->orientation.w))
        return NXAUDIO_ERROR_INVALID;
    c->listener = *listener;
    context_apply_all(c);
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_context_get_listener(nxaudio_context_t ctx, nxaudio_listener_t *listener) {
    context_t *c = find_context(ctx);
    if (!c || !listener) return NXAUDIO_ERROR_INVALID;
    *listener = c->listener;
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_context_set_gain(nxaudio_context_t ctx, float gain) {
    context_t *c = find_context(ctx);
    if (!c) return NXAUDIO_ERROR_INVALID;
    return nxaudio_mixer_set_gain(c->mixer, gain);
}

nxaudio_error_t nxaudio_context_suspend(nxaudio_context_t ctx) {
    context_t *c = find_context(ctx);
    if (!c) return NXAUDIO_ERROR_INVALID;
    c->suspended = 1;
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_context_resume(nxaudio_context_t ctx) {
    context_t *c = find_context(ctx);
    if (!c) return NXAUDIO_ERROR_INVALID;
    c->suspended = 0;
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_context_open_output(nxaudio_context_t ctx, nxaudio_device_t device,
                                            const char *path, uint64_t now_ms) {
    context_t *c = find_context(ctx);
    const nxaudio_backend_t *backend;
    nxaudio_output_config_t oc;
    uint64_t ms;
    if (!c) return NXAUDIO_ERROR_INVALID;
    if (device < 0 || device >= DEVICE_COUNT) return NXAUDIO_ERROR_NO_DEVICE;
    if (c->output) return NXAUDIO_ERROR_STATE;
    backend = device_backend(device);
    if (!backend) return NXAUDIO_ERROR_NOT_AVAILABLE;
    memset(&oc, 0, sizeof oc);
    oc.sample_rate = c->config.sample_rate;
    oc.channels = 2;
    ms = c->config.buffer_size ? ((uint64_t)c->config.buffer_size * 1000u + oc.sample_rate - 1) / oc.sample_rate : 0;
    if (ms > 2000) return NXAUDIO_ERROR_INVALID;
    oc.latency_ms = (uint32_t)ms;
    oc.path = path;
    return nxaudio_output_open(&c->output, backend, &oc, now_ms);
}

nxaudio_error_t nxaudio_context_close_output(nxaudio_context_t ctx) {
    context_t *c = find_context(ctx);
    if (!c) return NXAUDIO_ERROR_INVALID;
    nxaudio_output_close(c->output);
    c->output = NULL;
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_context_update(nxaudio_context_t ctx, uint64_t now_ms) {
    context_t *c = find_context(ctx);
    if (!c) return NXAUDIO_ERROR_INVALID;
    if (!c->output) return NXAUDIO_ERROR_STATE;
    if (c->suspended) return NXAUDIO_SUCCESS;
    return nxaudio_output_pump(c->output, c->mixer, now_ms);
}

nxaudio_error_t nxaudio_context_render(nxaudio_context_t ctx, float *out, size_t frames) {
    context_t *c = find_context(ctx);
    if (!c) return NXAUDIO_ERROR_INVALID;
    if (c->suspended || c->output) return NXAUDIO_ERROR_STATE;
    return nxaudio_mixer_render(c->mixer, out, frames);
}

nxaudio_mixer_t *nxaudio_context_mixer(nxaudio_context_t ctx) {
    context_t *c = find_context(ctx);
    return c ? c->mixer : NULL;
}

uint32_t nxaudio_context_output_queued_ms(nxaudio_context_t ctx) {
    context_t *c = find_context(ctx);
    return (c && c->output) ? nxaudio_output_queued_ms(c->output) : 0;
}

/* ============ Buffers ============ */
static nxaudio_buffer_t buffer_adopt(nxaudio_pcm_t *pcm) {
    buffer_t *b = NULL;
    for (int i = 0; i < NXAUDIO_MAX_BUFFERS; i++) if (!g.buffers[i].id) { b = &g.buffers[i]; break; }
    if (!b) { nxaudio_pcm_free(pcm); return NXAUDIO_INVALID_HANDLE; }
    b->samples = pcm->samples;
    b->frames = pcm->frames;
    b->rate = pcm->sample_rate;
    b->channels = pcm->channels;
    b->id = new_id();
    return b->id;
}

nxaudio_buffer_t nxaudio_buffer_create(const char *filepath) {
#ifndef NXAUDIO_NO_STDIO
    nxaudio_pcm_t pcm;
    if (!g.initialized || !filepath) return NXAUDIO_INVALID_HANDLE;
    if (nxaudio_load_file(filepath, &pcm) != NXAUDIO_SUCCESS) return NXAUDIO_INVALID_HANDLE;
    return buffer_adopt(&pcm);
#else
    (void)filepath;
    return NXAUDIO_INVALID_HANDLE;
#endif
}

nxaudio_buffer_t nxaudio_buffer_create_encoded(const void *data, size_t size) {
    nxaudio_pcm_t pcm;
    if (!g.initialized || !data || !size) return NXAUDIO_INVALID_HANDLE;
    if (nxaudio_load_memory(data, size, &pcm) != NXAUDIO_SUCCESS) return NXAUDIO_INVALID_HANDLE;
    return buffer_adopt(&pcm);
}

nxaudio_buffer_t nxaudio_buffer_create_mem(const void *data, size_t size, nxaudio_format_t format,
                                           uint32_t sample_rate, uint32_t channels) {
    nxaudio_pcm_t pcm;
    size_t bytes, samples;
    if (!g.initialized || !data || !size) return NXAUDIO_INVALID_HANDLE;
    if (channels == 0 || channels > NXAUDIO_MAX_CHANNELS || sample_rate == 0 || sample_rate > NXAUDIO_MAX_SAMPLE_RATE)
        return NXAUDIO_INVALID_HANDLE;
    switch (format) {
    case NXAUDIO_FORMAT_S16: bytes = 2; break;
    case NXAUDIO_FORMAT_S24: bytes = 3; break;
    case NXAUDIO_FORMAT_S32: bytes = 4; break;
    case NXAUDIO_FORMAT_F32: bytes = 4; break;
    default: return NXAUDIO_INVALID_HANDLE;
    }
    memset(&pcm, 0, sizeof pcm);
    pcm.frames = size / (bytes * channels);
    samples = (size_t)pcm.frames * channels;
    if (pcm.frames == 0 || samples > NXAUDIO_MAX_LOAD_SAMPLES) return NXAUDIO_INVALID_HANDLE;
    pcm.samples = (float *)nxa_calloc(samples, sizeof(float));
    if (!pcm.samples) return NXAUDIO_INVALID_HANDLE;
    if (nxaudio_pcm_to_f32(data, format, pcm.samples, samples) != NXAUDIO_SUCCESS) {
        nxa_free(pcm.samples);
        return NXAUDIO_INVALID_HANDLE;
    }
    pcm.sample_rate = sample_rate;
    pcm.channels = channels;
    return buffer_adopt(&pcm);
}

void nxaudio_buffer_destroy(nxaudio_buffer_t buffer) {
    buffer_t *b = find_buffer(buffer);
    if (!b) return;
    if (b->refs > 0) b->dead = 1;   /* objects still play it */
    else buffer_release(b);
}

float nxaudio_buffer_duration(nxaudio_buffer_t buffer) {
    buffer_t *b = find_buffer(buffer);
    return b ? (float)((double)b->frames / (double)b->rate) : 0.0f;
}

/* ============ Objects ============ */
static int config_valid(const nxaudio_object_config_t *cf) {
    return finite3(cf->position) && finite3(cf->velocity) && cf->gain >= 0.0f && cf->gain <= 1.0e6f &&
           cf->pitch >= 0.0f && cf->min_distance >= 0.0f && cf->max_distance >= 0.0f && cf->rolloff >= 0.0f &&
           cf->reserved[0] == 0 && cf->reserved[1] == 0;
}

nxaudio_object_t nxaudio_object_create(nxaudio_context_t ctx, nxaudio_buffer_t buffer,
                                       const nxaudio_object_config_t *config) {
    context_t *c = find_context(ctx);
    buffer_t *b = find_buffer(buffer);
    object_t *o = NULL;
    nxaudio_object_config_t cf;
    nxaudio_voice_t voice;

    if (!c || !b) return NXAUDIO_INVALID_HANDLE;
    if (config) cf = *config;
    else { memset(&cf, 0, sizeof cf); cf.gain = 1.0f; cf.pitch = 1.0f; }
    if (!config_valid(&cf)) return NXAUDIO_INVALID_HANDLE;

    for (int pass = 0; pass < 2 && !o; pass++) {
        for (int i = 0; i < NXAUDIO_MAX_OBJECTS; i++) if (!g.objects[i].id) { o = &g.objects[i]; break; }
        if (o || pass == 1) break;
        /* Table full: take back objects that were played once and are done.
         * UI sounds are often created, played and never destroyed. */
        for (int i = 0; i < NXAUDIO_MAX_OBJECTS; i++) {
            object_t *x = &g.objects[i];
            context_t *xc = find_context(x->ctx_id);
            if (x->id && x->started && !x->config.looping && xc &&
                nxaudio_voice_state(xc->mixer, x->voice) == NXAUDIO_VOICE_STOPPED)
                object_release(x);
        }
    }
    if (!o) return NXAUDIO_INVALID_HANDLE;

    voice = nxaudio_mixer_add_pcm(c->mixer, b->samples, b->frames, b->rate, b->channels);
    if (voice == NXAUDIO_ERROR_BUSY) {
        /* The mixer is out of voices: the same reclaim, within this context. */
        for (int i = 0; i < NXAUDIO_MAX_OBJECTS; i++) {
            object_t *x = &g.objects[i];
            if (x->id && x->ctx_id == c->id && x->started && !x->config.looping &&
                nxaudio_voice_state(c->mixer, x->voice) == NXAUDIO_VOICE_STOPPED)
                object_release(x);
        }
        voice = nxaudio_mixer_add_pcm(c->mixer, b->samples, b->frames, b->rate, b->channels);
    }
    if (voice < 0) return NXAUDIO_INVALID_HANDLE;
    o->ctx_id = c->id;
    o->buf_slot = (int)(b - g.buffers);
    o->voice = voice;
    o->config = cf;
    o->started = 0;
    o->id = new_id();
    b->refs++;
    object_apply(c, o);
    return o->id;
}

void nxaudio_object_destroy(nxaudio_object_t obj) {
    object_t *o = find_object(obj);
    if (o) object_release(o);
}

nxaudio_error_t nxaudio_object_play(nxaudio_object_t obj) {
    object_t *o = find_object(obj);
    context_t *c = o ? find_context(o->ctx_id) : NULL;
    if (!c) return NXAUDIO_ERROR_INVALID;
    o->started = 1;
    return nxaudio_voice_play(c->mixer, o->voice);
}

nxaudio_error_t nxaudio_object_pause(nxaudio_object_t obj) {
    object_t *o = find_object(obj);
    context_t *c = o ? find_context(o->ctx_id) : NULL;
    if (!c) return NXAUDIO_ERROR_INVALID;
    return nxaudio_voice_pause(c->mixer, o->voice);
}

nxaudio_error_t nxaudio_object_stop(nxaudio_object_t obj) {
    object_t *o = find_object(obj);
    context_t *c = o ? find_context(o->ctx_id) : NULL;
    if (!c) return NXAUDIO_ERROR_INVALID;
    return nxaudio_voice_stop(c->mixer, o->voice);
}

nxaudio_error_t nxaudio_object_update(nxaudio_object_t obj, const nxaudio_object_config_t *config) {
    object_t *o = find_object(obj);
    context_t *c = o ? find_context(o->ctx_id) : NULL;
    if (!c || !config || !config_valid(config)) return NXAUDIO_ERROR_INVALID;
    o->config = *config;
    object_apply(c, o);
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_object_set_position(nxaudio_object_t obj, float x, float y, float z) {
    object_t *o = find_object(obj);
    context_t *c = o ? find_context(o->ctx_id) : NULL;
    nxaudio_vec3_t p = { x, y, z };
    if (!c || !finite3(p)) return NXAUDIO_ERROR_INVALID;
    o->config.position = p;
    object_apply(c, o);
    return NXAUDIO_SUCCESS;
}

nxaudio_error_t nxaudio_object_set_gain(nxaudio_object_t obj, float gain) {
    object_t *o = find_object(obj);
    context_t *c = o ? find_context(o->ctx_id) : NULL;
    if (!c || !(gain >= 0.0f) || gain > 1.0e6f) return NXAUDIO_ERROR_INVALID;
    o->config.gain = gain;
    object_apply(c, o);
    return NXAUDIO_SUCCESS;
}

int nxaudio_object_is_playing(nxaudio_object_t obj) {
    object_t *o = find_object(obj);
    context_t *c = o ? find_context(o->ctx_id) : NULL;
    return c && nxaudio_voice_state(c->mixer, o->voice) == NXAUDIO_VOICE_PLAYING;
}

/* ============ Streams ============ */
nxaudio_stream_t nxaudio_stream_create(nxaudio_context_t ctx, uint32_t sample_rate, uint32_t channels,
                                       nxaudio_format_t format) {
    context_t *c = find_context(ctx);
    stream_t *s = NULL;
    nxaudio_voice_t voice;
    if (!c || (unsigned)format > NXAUDIO_FORMAT_F32) return NXAUDIO_INVALID_HANDLE;
    if (sample_rate < 1000 || sample_rate > NXAUDIO_MAX_SAMPLE_RATE) return NXAUDIO_INVALID_HANDLE;
    for (int i = 0; i < NXAUDIO_MAX_STREAMS; i++) if (!g.streams[i].id) { s = &g.streams[i]; break; }
    if (!s) return NXAUDIO_INVALID_HANDLE;
    voice = nxaudio_mixer_add_queue(c->mixer, sample_rate, channels, sample_rate / 2);
    if (voice < 0) return NXAUDIO_INVALID_HANDLE;
    if (nxaudio_voice_play(c->mixer, voice) != NXAUDIO_SUCCESS) {
        (void)nxaudio_voice_remove(c->mixer, voice);
        return NXAUDIO_INVALID_HANDLE;
    }
    s->ctx_id = c->id;
    s->voice = voice;
    s->format = format;
    s->channels = channels;
    s->id = new_id();
    return s->id;
}

nxaudio_error_t nxaudio_stream_write(nxaudio_stream_t stream, const void *data, size_t frames) {
    stream_t *s = find_stream(stream);
    context_t *c = s ? find_context(s->ctx_id) : NULL;
    const uint8_t *p = (const uint8_t *)data;
    float tmp[1024];
    size_t bytes, chunk;
    if (!c || (!data && frames)) return NXAUDIO_ERROR_INVALID;
    if (frames > nxaudio_voice_queue_space(c->mixer, s->voice)) return NXAUDIO_ERROR_BUSY;
    bytes = (s->format == NXAUDIO_FORMAT_S16) ? 2 : (s->format == NXAUDIO_FORMAT_S24) ? 3 : 4;
    chunk = (sizeof tmp / sizeof tmp[0]) / s->channels;
    while (frames > 0) {
        size_t n = frames > chunk ? chunk : frames;
        nxaudio_error_t err = nxaudio_pcm_to_f32(p, s->format, tmp, n * s->channels);
        if (err != NXAUDIO_SUCCESS) return err;
        if (nxaudio_voice_queue_write(c->mixer, s->voice, tmp, n) != (int64_t)n) return NXAUDIO_ERROR_BUSY;
        p += n * s->channels * bytes;
        frames -= n;
    }
    return NXAUDIO_SUCCESS;
}

uint32_t nxaudio_stream_space(nxaudio_stream_t stream) {
    stream_t *s = find_stream(stream);
    context_t *c = s ? find_context(s->ctx_id) : NULL;
    return c ? nxaudio_voice_queue_space(c->mixer, s->voice) : 0;
}

uint32_t nxaudio_stream_pending(nxaudio_stream_t stream) {
    stream_t *s = find_stream(stream);
    context_t *c = s ? find_context(s->ctx_id) : NULL;
    return c ? nxaudio_voice_queue_pending(c->mixer, s->voice) : 0;
}

void nxaudio_stream_destroy(nxaudio_stream_t stream) {
    stream_t *s = find_stream(stream);
    context_t *c = s ? find_context(s->ctx_id) : NULL;
    if (!s) return;
    if (c) (void)nxaudio_voice_remove(c->mixer, s->voice);
    memset(s, 0, sizeof *s);
}
