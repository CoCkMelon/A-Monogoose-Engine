/* ame-next — SDL3 audio backend (#134 Phase 1).
 *
 * This is the LEGACY device path, moved here from audio.c without behavior
 * change: the SDL stream callback pulls from audio_render() in <=1024-frame
 * chunks and pushes into the stream. Chunking matters - commands apply at the
 * top of every audio_render call, so the callback cadence decides where they
 * land; changing it would change the output bytes (test_audio's golden hash
 * pins exactly this property).
 *
 * submit() is the interface's uniform feed (push mode): it puts PCM straight
 * into the stream. The engine drive (callback pull) and push feeding are
 * alternative paths - an app uses one, never both.
 *
 * All four SDL3 calls in the audio subsystem live in this file:
 * SDL_OpenAudioDeviceStream, SDL_ResumeAudioStreamDevice,
 * SDL_PutAudioStreamData, SDL_DestroyAudioStream. Nothing else in the engine
 * links audio to SDL3.
 */
#include <ame/audio.h>
#include <ame/error.h>

#include "internal/audio_backend_impl.h"

#include <SDL3/SDL.h>
#include <stdlib.h>

typedef struct {
    ame_audio_backend base;    /* MUST be first: ops cast back through it */
    SDL_AudioStream *stream;   /* NULL = no device (CI): submit discards */
    int channels;
} sdl3_backend;

/* the legacy callback: byte-identical to the old au_sdl_callback */
static void sdl3_callback(void *userdata, SDL_AudioStream *stream,
                          int additional_amount, int total_amount) {
    sdl3_backend *be = userdata;
    (void)total_amount;
    if (additional_amount <= 0)
        return;
    int frames = additional_amount / (int)(sizeof(float) * (size_t)be->channels);
    if (frames <= 0)
        return;
    static float buf[4096]; /* mix in chunks; callback never allocates */
    while (frames > 0) {
        int n = frames > 1024 ? 1024 : frames;
        audio_render(buf, n);
        SDL_PutAudioStreamData(stream, buf,
                               (int)(sizeof(float) * (size_t)n
                                     * (size_t)be->channels));
        frames -= n;
    }
}

static bool sdl3_submit(ame_audio_backend *base, const float *pcm, int frames) {
    sdl3_backend *be = (sdl3_backend *)base;
    if (!be->stream)
        return true; /* no device (CI): accept and discard, silent path */
    SDL_PutAudioStreamData(be->stream, pcm,
                           (int)(sizeof(float) * (size_t)frames
                                 * (size_t)be->channels));
    return true;
}

static void sdl3_destroy(ame_audio_backend *base) {
    sdl3_backend *be = (sdl3_backend *)base;
    if (be->stream) {
        SDL_DestroyAudioStream(be->stream);
        ame_audio_backend_puller_leave(); /* its callback pulled audio_render */
    }
    free(be);
}

static const ame_audio_backend_ops SDL3_OPS = {
    .submit = sdl3_submit,
    .destroy = sdl3_destroy,
};

ame_audio_backend *ame_audio_backend_sdl3_create(int sample_rate, int channels,
                                                  int buffer_frames) {
    (void)buffer_frames; /* SDL3 negotiates its own period from the spec */
    sdl3_backend *be = calloc(1, sizeof *be);
    if (!be) {
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "audio backend (sdl3): no memory for the handle");
        return NULL;
    }
    be->base.ops = &SDL3_OPS;
    be->base.kind = AME_AUDIO_BACKEND_SDL3;
    be->base.name = "sdl3";
    be->channels = channels;

    SDL_AudioSpec spec = { .format = SDL_AUDIO_F32, .channels = channels,
                           .freq = sample_rate };
    be->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                           &spec, sdl3_callback, be);
    if (!be->stream)
        return &be->base; /* keep running silent (CI dummy audio) */
    SDL_ResumeAudioStreamDevice(be->stream);
    be->base.live = true; /* stream open: the callback drains audio_render */
    ame_audio_backend_puller_enter();
    return &be->base;
}
