/* internal — the backend implementation contract (not installed).
 *
 * A backend TU allocates its own wrapper struct whose FIRST member is
 * `ame_audio_backend base`, fills base.ops/kind/name, and returns &base.
 * The dispatcher (src/audio_backend.c) forwards through ops; it never sees
 * backend-private state. A backend TU that is not compiled into the build
 * is simply absent: the dispatcher reports AME_ERR_UNSUPPORTED for its
 * kind rather than linking a stub that lies (AME_WITH_* absence rule). */
#ifndef AME_AUDIO_BACKEND_IMPL_H
#define AME_AUDIO_BACKEND_IMPL_H

#include <ame/audio_backend.h>

#include <stdatomic.h>

typedef struct {
    bool (*submit)(ame_audio_backend *b, const float *pcm, int frames);
    void (*destroy)(ame_audio_backend *b); /* frees the wrapper too */
} ame_audio_backend_ops;

struct ame_audio_backend {
    const ame_audio_backend_ops *ops; /* static, one per backend kind */
    ame_audio_backend_kind kind;
    const char *name;                 /* static string */
    bool live;                        /* submit() reaches a running device */
    /* TEST-ONLY gate (contract item 2, #134): when set, the device data
     * callback invokes it once per period so a test can hold the callback
     * inside itself and prove destroy()'s join BY BEHAVIOR. NULL in every
     * production run - one not-taken branch per callback, no API surface.
     *
     * ATOMIC because the writer is the test thread and the reader is the
     * DEVICE thread, which is already running when create() returns. As
     * plain pointers, installing the gate after create() is a data race on
     * the device thread - TSan caught it in the strict-quiescence case
     * (audio_backend_miniaudio.c:139/141). The gate must also be installable
     * BEFORE the device starts, for the cases that need to hold the very
     * first callback rather than race to catch a later one. */
    _Atomic(void (*)(void *)) test_gate;
    _Atomic(void *) test_gate_user;
};

/* Puller registry (audio.c needs it; the dispatcher owns it so every build
 * variant resolves the symbol): a LIVE sdl3 backend's stream callback pulls
 * audio_render() - it may be inside au_pop() holding the command ring. The
 * engine's audio_init_cap must not swap the ring under one (#134 edge). */
void ame_audio_backend_puller_enter(void); /* sdl3 create, live stream */
void ame_audio_backend_puller_leave(void); /* sdl3 destroy, was live */
bool ame_audio_backend_puller_live(void);

/* test-only: install the gate described on the base struct (tests link the
 * dispatcher always, so the setter lives here, not in a backend TU) */
void ame_audio_backend_set_test_gate(ame_audio_backend *be,
                                      void (*gate)(void *user), void *user);

/* one constructor per backend TU. buffer_frames: 0 = backend default. */
ame_audio_backend *ame_audio_backend_sdl3_create(int sample_rate, int channels,
                                                  int buffer_frames);
ame_audio_backend *ame_audio_backend_miniaudio_create(int sample_rate,
                                                       int channels,
                                                       int buffer_frames);
ame_audio_backend *ame_audio_backend_dummy_create(int sample_rate, int channels,
                                                   int buffer_frames);
ame_audio_backend *ame_audio_backend_web_create(int sample_rate, int channels,
                                                 int buffer_frames);

#endif /* AME_AUDIO_BACKEND_IMPL_H */
