/* ame-next — audio backend dispatcher (#134 Phase 1).
 *
 * One place that answers "which backends exist in THIS build". The TUs are
 * selected at build time (AME_WITH_AUDIO_BACKEND: sdl3 | miniaudio | dummy);
 * a kind whose TU is absent fails creation with AME_ERR_UNSUPPORTED and a
 * message naming the build option - never a silent stub. */
#include <ame/audio_backend.h>
#include <ame/error.h>

#include "internal/audio_backend_impl.h"

#include <stdatomic.h>

/* live sdl3 backends whose callback pulls audio_render (see impl.h) */
static _Atomic int g_pullers;

void ame_audio_backend_puller_enter(void) {
    atomic_fetch_add_explicit(&g_pullers, 1, memory_order_relaxed);
}

void ame_audio_backend_puller_leave(void) {
    atomic_fetch_sub_explicit(&g_pullers, 1, memory_order_relaxed);
}

bool ame_audio_backend_puller_live(void) {
    return atomic_load_explicit(&g_pullers, memory_order_relaxed) > 0;
}

void ame_audio_backend_set_test_gate(ame_audio_backend *be,
                                      void (*gate)(void *user), void *user) {
    if (!be)
        return;
    /* user FIRST, then the gate: the device thread reads the gate and only
     * dereferences user through it, so publishing user afterwards could hand
     * the callback a stale pointer. */
    atomic_store_explicit(&be->test_gate_user, user, memory_order_relaxed);
    atomic_store_explicit(&be->test_gate, gate, memory_order_release);
}

ame_audio_backend *ame_audio_backend_create(ame_audio_backend_kind kind,
                                             int sample_rate, int channels,
                                             int buffer_frames) {
    /* The MUXER produces 1 or 2 channels (audio_init); the web sink is
     * for any host, so its create accepts 1..8 (#266: the ring must be
     * right for 5.1/6.1/7.1 too - the mask bug was latent only because
     * this check refused the case). Every other kind keeps the mixer's
     * contract. */
    int max_channels = kind == AME_AUDIO_BACKEND_WEB ? 8 : 2;
    if (sample_rate <= 0 || channels < 1 || channels > max_channels) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "ame_audio_backend_create: %d Hz / %d channels is not a "
                       "device request", sample_rate, channels);
        return NULL;
    }
    /* 65536 frames ~1.4 s at 48 kHz: past it the request is a bug and the
     * ring sized from it absurd (#134 audit). Refused like audio_init_cap
     * refuses absurd rings. */
    if (buffer_frames < 0 || buffer_frames > 65536) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "ame_audio_backend_create: %d buffer frames is not in "
                       "0..65536", buffer_frames);
        return NULL;
    }
    /* if/else, not switch: the cases are #ifdef'd and an unhandled-enum
     * warning per build variant is noise, not signal */
#ifdef AME_AUDIO_HAVE_SDL3
    if (kind == AME_AUDIO_BACKEND_SDL3)
        return ame_audio_backend_sdl3_create(sample_rate, channels,
                                             buffer_frames);
#endif
#ifdef AME_AUDIO_HAVE_MINIAUDIO
    if (kind == AME_AUDIO_BACKEND_MINIAUDIO)
        return ame_audio_backend_miniaudio_create(sample_rate, channels,
                                                  buffer_frames);
#endif
    if (kind == AME_AUDIO_BACKEND_WEB)
        return ame_audio_backend_web_create(sample_rate, channels,
                                             buffer_frames);
    if (kind == AME_AUDIO_BACKEND_DUMMY)
        return ame_audio_backend_dummy_create(sample_rate, channels,
                                              buffer_frames);
    ame_set_errorf(AME_ERR_UNSUPPORTED,
                   "ame_audio_backend_create: backend %d is not compiled into "
                   "this build (AME_WITH_AUDIO_BACKEND selects sdl3, miniaudio "
                   "or dummy)", (int)kind);
    return NULL;
}

void ame_audio_backend_destroy(ame_audio_backend *backend) {
    if (backend)
        backend->ops->destroy(backend); /* free(NULL) is fine inside */
}

bool ame_audio_backend_submit(ame_audio_backend *backend, const float *pcm,
                               int frames) {
    /* frames is bounded at 2^28: past it, frames * channels overflows the
     * 32-bit sample counts the backends multiply in (#134 research - a
     * wrapped count would pass the ring's check as a small chunk). */
    if (!backend || !pcm || frames < 0 || frames > (1 << 28))
        return false;
    return backend->ops->submit(backend, pcm, frames);
}

ame_audio_backend_kind ame_audio_backend_active(const ame_audio_backend *backend) {
    /* NULL = no device can be active: report the discard kind (#134 audit:
     * every entry point tolerates NULL the same way, none dereferences) */
    return backend ? backend->kind : AME_AUDIO_BACKEND_DUMMY;
}

const char *ame_audio_backend_name(const ame_audio_backend *backend) {
    return backend ? backend->name : "none";
}

bool ame_audio_backend_live(const ame_audio_backend *backend) {
    return backend ? backend->live : false;
}
