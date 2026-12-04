/* ame-next — dummy audio backend (#134 Phase 1): accept and discard.
 *
 * Headless CI runs the mixer with no device: audio_render() still executes
 * (determinism tests, golden hashes) and submit() swallows its output. No
 * threads, no allocation after create, no platform dependency - this TU is
 * compiled into EVERY build so the CI fallback can never be absent. */
#include <ame/error.h>

#include "internal/audio_backend_impl.h"

#include <stdlib.h>

typedef struct {
    ame_audio_backend base; /* MUST be first: destroy casts back through it */
} dummy_backend;

static bool dummy_submit(ame_audio_backend *base, const float *pcm, int frames) {
    (void)base; (void)pcm; (void)frames;
    return true; /* accepted, discarded: not an error (CI dummy audio) */
}

static void dummy_destroy(ame_audio_backend *base) {
    free(base);
}

static const ame_audio_backend_ops DUMMY_OPS = {
    .submit = dummy_submit,
    .destroy = dummy_destroy,
};

ame_audio_backend *ame_audio_backend_dummy_create(int sample_rate, int channels,
                                                   int buffer_frames) {
    (void)sample_rate; (void)channels; (void)buffer_frames;
    dummy_backend *be = calloc(1, sizeof *be);
    if (!be) {
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "audio backend (dummy): no memory for the handle");
        return NULL;
    }
    be->base.ops = &DUMMY_OPS;
    be->base.kind = AME_AUDIO_BACKEND_DUMMY;
    be->base.name = "dummy";
    be->base.live = false; /* discard by design: nothing reaches a device */
    return &be->base;
}
