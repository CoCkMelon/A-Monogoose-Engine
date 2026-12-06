/* ame-next — audio backend abstraction (audio.txt, #134 Phase 1).
 *
 * The mixer (audio_render) is backend-agnostic and lives in audio.c. This
 * interface owns the DEVICE side only: open, accept PCM, close. Exactly one
 * backend exists per process; it is created after audio_init() (the mixer
 * owns rate/channels) and destroyed before the mixer goes away.
 *
 * PCM contract: interleaved float32, `frames * channels` samples, produced by
 * audio_render(). A backend either plays it (sdl3/miniaudio) or discards it
 * (dummy) - never resamples the caller's buffer, never calls back into the
 * engine from its device thread beyond consuming what submit() delivered.
 */
#ifndef AME_AUDIO_BACKEND_H
#define AME_AUDIO_BACKEND_H

#include <ame/ame.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    AME_AUDIO_BACKEND_SDL3,
    AME_AUDIO_BACKEND_MINIAUDIO,
    AME_AUDIO_BACKEND_WEB,   /* wasm host sink: no Emscripten, no miniaudio */
    AME_AUDIO_BACKEND_DUMMY  /* headless CI, no output */
} ame_audio_backend_kind;

typedef struct ame_audio_backend ame_audio_backend;

/* Backend lifecycle. sample_rate/channels describe the PCM submit() will
 * deliver (they must match what audio_render() was init'd with);
 * buffer_frames is the buffering request: miniaudio sizes its ring from it
 * and clamps the device period to 4096 frames (deep buffering must not
 * mean huge latency or slow teardown, #134 research); SDL3 negotiates its
 * own period; dummy ignores it. 0 = backend default. Returns
 * NULL on failure (error set): a missing audio device is NOT an error for
 * the dummy kind, and an SDL3/miniaudio open failure keeps the app running
 * silent (CI has no device) with submit() accepting and discarding PCM. */
ame_audio_backend *ame_audio_backend_create(ame_audio_backend_kind kind,
                                             int sample_rate, int channels,
                                             int buffer_frames);
void ame_audio_backend_destroy(ame_audio_backend *backend);

/* Feed PCM from audio_render() to the device. SPSC: one producer thread,
 * one device consumer. Never allocates on the device side; may drop (and
 * report false) when a bounded internal queue is full. */
bool ame_audio_backend_submit(ame_audio_backend *backend,
                               const float *pcm, int frames);

/* The web sink's host boundary (#241): the HOST drains PCM from its audio
 * scheduler (AudioWorklet or timer - the host's choice) by calling this
 * exported function. Atomics + memcpys only, callable from an audio
 * callback; returns frames filled (short + zero tail on underrun).
 * Meaningful only while an AME_AUDIO_BACKEND_WEB handle exists. The
 * visibility attribute makes it a wasm export on wasi/Emscripten (the
 * linker flag alone works too - this keeps both honest). */
#if defined(__wasi__) || defined(__EMSCRIPTEN__)
#define AME_WEB_AUDIO_EXPORT __attribute__((visibility("default")))
#else
#define AME_WEB_AUDIO_EXPORT
#endif
AME_WEB_AUDIO_EXPORT int ame_web_audio_drain(float *out, int frames);
/* The sink's channel count (0 with no sink) - the HOST asks instead of
 * assuming, so a 2-channel AudioContext cannot drain a 6-channel mixer
 * (#266 review: the contract was a comment, not a check). */
AME_WEB_AUDIO_EXPORT int ame_web_audio_channels(void);

/* Query */
ame_audio_backend_kind ame_audio_backend_active(const ame_audio_backend *backend);
const char *ame_audio_backend_name(const ame_audio_backend *backend);
/* True when submit() reaches a running device - the query the silent-handle
 * contract needs (#134 review): false for the dummy kind (discard by
 * design) and for silent handles (a device that would not open); a miniaudio
 * null-device fallback counts as live (it consumes the ring on schedule).
 * NULL is not live. */
bool ame_audio_backend_live(const ame_audio_backend *backend);

#ifdef __cplusplus
}
#endif

#endif /* AME_AUDIO_BACKEND_H */
