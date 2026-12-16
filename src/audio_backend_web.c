/* ame-next — web device sink (#134 phases 3-4 / #241 decision 2).
 *
 * The audio device for the wasm target, with NEITHER Emscripten NOR
 * miniaudio: pure C across a host boundary. Push model like the miniaudio
 * backend (the app_runtime pump feeds submit() -> SPSC ring), and the HOST
 * drains via the exported ame_web_audio_drain() from wherever it schedules
 * audio (an AudioWorklet, a host timer - the host's choice). This TU never
 * sleeps, never threads, never imports: the only coupling is one exported
 * function, which is exactly the SDLop-web contract shape
 * (host calls in per frame / per quantum).
 *
 * The ring is the same SPSC pattern as audio_backend_miniaudio.c (audio.h
 * ruling verbatim: fixed length for life; free only in destroy). Underrun:
 * the drain zero-fills. Overflow: drop-newest, submit() returns false. */
#include <ame/audio_backend.h>
#include <ame/error.h>

#include "internal/audio_backend_impl.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    ame_audio_backend base; /* MUST be first: ops cast back through it */
    float *ring;
    uint32_t cap_samples;   /* power of two, in SAMPLES */
    _Atomic uint32_t head;  /* consumer (the host) advances */
    _Atomic uint32_t tail;  /* producer (submit) advances */
    int channels;
} web_backend;

/* one device per process (the backend contract); the host's drain export
 * addresses it directly */
static web_backend *g_web_be;

static uint32_t web_pow2_at_least(uint32_t v) {
    uint32_t p = 1;
    while (p < v && p < 0x80000000u)
        p <<= 1;
    return p;
}

static bool web_submit(ame_audio_backend *base, const float *pcm, int frames) {
    web_backend *be = (web_backend *)base;
    if (frames <= 0)
        return true;
    if ((uint32_t)frames >= be->cap_samples)
        return false; /* can never fit; refuse before the multiply */
    const uint32_t n = (uint32_t)frames * (uint32_t)be->channels;
    const uint32_t head = atomic_load_explicit(&be->head, memory_order_acquire);
    const uint32_t tail = atomic_load_explicit(&be->tail, memory_order_relaxed);
    if (n > be->cap_samples - (tail - head))
        return false; /* drop-newest, whole chunk */
    const uint32_t mask = be->cap_samples - 1;
    uint32_t pos = tail & mask;
    uint32_t first = n < be->cap_samples - pos ? n : be->cap_samples - pos;
    memcpy(be->ring + pos, pcm, (size_t)first * sizeof(float));
    if (n > first)
        memcpy(be->ring, pcm + first, (size_t)(n - first) * sizeof(float));
    atomic_store_explicit(&be->tail, tail + n, memory_order_release);
    return true;
}

/* THE host boundary: drain up to frames of interleaved PCM into out.
 * Returns frames actually filled (short + zero tail on underrun). The
 * host schedules this; it must stay callable from an audio callback -
 * atomics and memcpys only, exactly like the miniaudio data callback. */
int ame_web_audio_drain(float *out, int frames) {
    web_backend *be = g_web_be;
    if (!be || !out || frames <= 0)
        return 0;
    const uint32_t want = (uint32_t)frames * (uint32_t)be->channels;
    const uint32_t head = atomic_load_explicit(&be->head, memory_order_relaxed);
    const uint32_t tail = atomic_load_explicit(&be->tail, memory_order_acquire);
    uint32_t take = tail - head;
    if (take > want)
        take = want;
    const uint32_t mask = be->cap_samples - 1;
    uint32_t pos = head & mask;
    uint32_t first = take < be->cap_samples - pos ? take : be->cap_samples - pos;
    memcpy(out, be->ring + pos, (size_t)first * sizeof(float));
    if (take > first)
        memcpy(out + first, be->ring, (size_t)(take - first) * sizeof(float));
    if (take < want)
        memset(out + take, 0, (size_t)(want - take) * sizeof(float));
    atomic_store_explicit(&be->head, head + take, memory_order_release);
    return (int)(take / (uint32_t)be->channels);
}

int ame_web_audio_channels(void) {
    return g_web_be ? g_web_be->channels : 0;
}

static void web_destroy(ame_audio_backend *base) {
    web_backend *be = (web_backend *)base;
    g_web_be = NULL;
    free(be->ring);
    free(be);
}

static const ame_audio_backend_ops WEB_OPS = {
    .submit = web_submit,
    .destroy = web_destroy,
};

ame_audio_backend *ame_audio_backend_web_create(int sample_rate, int channels,
                                                 int buffer_frames) {
    (void)sample_rate; /* the host owns the device clock; the mixer rate is
                        * what the ring carries (the #134 contract) */
    if (g_web_be) {
        ame_set_errorf(AME_ERR_ALREADY_INITIALIZED,
                       "app platform (web): one sink per process");
        return NULL;
    }
    web_backend *be = calloc(1, sizeof *be);
    if (!be) {
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "audio backend (web): no memory for the handle");
        return NULL;
    }
    /* power-of-two in SAMPLES, rounded AFTER the multiply (#266 review:
     * pow2(frames) * channels is not a power of two for 3+ channels, and
     * the mask arithmetic below would corrupt - 5.1/6.1/7.1 were traps) */
    uint32_t request = buffer_frames > 0 ? (uint32_t)buffer_frames
                                         : (uint32_t)AME_WEB_AUDIO_DEFAULT_BUFFER_FRAMES;
    uint32_t want = request * 2u * (uint32_t)channels;
    if (want < (uint32_t)AME_WEB_AUDIO_DEFAULT_BUFFER_FRAMES * (uint32_t)channels)
        want = (uint32_t)AME_WEB_AUDIO_DEFAULT_BUFFER_FRAMES * (uint32_t)channels;
    be->cap_samples = web_pow2_at_least(want);
    be->ring = calloc(be->cap_samples, sizeof(float));
    if (!be->ring) {
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "audio backend (web): no memory for the ring");
        free(be);
        return NULL;
    }
    be->base.ops = &WEB_OPS;
    be->base.kind = AME_AUDIO_BACKEND_WEB;
    be->base.name = "web";
    be->base.live = true; /* the host is the device; a suspended audio
                          * context simply stops draining (the ring holds,
                          * then drops - the honest overflow policy) */
    be->channels = channels;
    g_web_be = be;
    return &be->base;
}
