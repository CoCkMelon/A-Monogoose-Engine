/* ame-next — miniaudio audio backend (#134 Phase 1).
 *
 * Threading (principles THREADING, same shape as the audio command ring):
 *   - producer: the thread calling ame_audio_backend_submit() (app pump /
 *     tests). Writes samples, then release-stores tail.
 *   - consumer: miniaudio's device data callback thread. Acquire-loads tail,
 *     reads samples, release-stores head. NO MUTEX, NO ALLOCATION, NO CALLS
 *     into the engine - criterion 7, and the reason the ring exists at all
 *     instead of the callback mixing directly (audio.txt: the callback only
 *     pulls samples).
 *
 * The ring is SPSC and its length is FIXED for its lifetime (the audio.h
 * command-ring ruling applies verbatim: the two ends index with `counter &
 * (cap-1)`, so a length that changed under them would send them to different
 * slots). Capacity is chosen in create(); only create/destroy allocate.
 *
 * Underrun (callback finds the ring empty): the missing tail of the period is
 * zeroed - silence, never a stall. Overflow (submit finds the ring full):
 * drop-NEWEST, the whole chunk, counted by returning false (audio.txt overflow
 * policy: a late command is worth nothing, so dropping it is the honest answer).
 */
#include <ame/audio.h>
#include <ame/error.h>

#include "internal/audio_backend_impl.h"

#include <miniaudio.h>

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    ame_audio_backend base;  /* MUST be first: ops cast back through it */
    ma_device device;
    bool device_live;        /* ma_device_init succeeded (else silent handle) */
    int channels;
    /* SPSC sample ring. Counters are in SAMPLES (frames * channels) and run
     * free; the uint32 subtraction below is the distance, wrap-safe. */
    float *ring;
    uint32_t cap_samples;    /* power of two */
    _Atomic uint32_t head;   /* consumer advances */
    _Atomic uint32_t tail;   /* producer advances */
} miniaudio_backend;

static uint32_t ma_pow2_at_least(uint32_t v) {
    /* saturate at 2^31: shifting past it yields 0 and the loop below would
     * spin forever (#134 audit). The create() bound on buffer_frames makes
     * saturation unreachable in practice - this is the second lock on the
     * same door, because a helper that can hang is a landmine. */
    uint32_t p = 1;
    while (p < v && p < 0x80000000u)
        p <<= 1;
    return p;
}

static void miniaudio_data_callback(ma_device *device, void *output,
                                    const void *input, ma_uint32 frame_count) {
    (void)input;
    miniaudio_backend *be = device->pUserData;
    float *out = output;
    const uint32_t want = (uint32_t)frame_count * (uint32_t)be->channels;
    uint32_t head = atomic_load_explicit(&be->head, memory_order_relaxed);
    const uint32_t tail = atomic_load_explicit(&be->tail, memory_order_acquire);
    uint32_t take = tail - head;
    if (take > want)
        take = want;
    /* wrap-aware copy: at most two segments (cap is a power of two) */
    const uint32_t mask = be->cap_samples - 1;
    uint32_t pos = head & mask;
    uint32_t first = take < be->cap_samples - pos ? take : be->cap_samples - pos;
    memcpy(out, be->ring + pos, (size_t)first * sizeof(float));
    if (take > first)
        memcpy(out + first, be->ring, (size_t)(take - first) * sizeof(float));
    if (take < want)
        memset(out + take, 0, (size_t)(want - take) * sizeof(float));
    atomic_store_explicit(&be->head, head + take, memory_order_release);
}

static bool miniaudio_submit(ame_audio_backend *base, const float *pcm,
                             int frames) {
    miniaudio_backend *be = (miniaudio_backend *)base;
    if (!be->device_live)
        return true; /* no device: accept and discard (CI silent path) */
    if (frames <= 0)
        return true;
    if ((uint32_t)frames >= be->cap_samples)
        return false; /* can never fit: refuse before the multiply below,
                       * which a wrapped count could sneak past (#134) */
    const uint32_t n = (uint32_t)frames * (uint32_t)be->channels;
    const uint32_t head = atomic_load_explicit(&be->head, memory_order_acquire);
    const uint32_t tail = atomic_load_explicit(&be->tail, memory_order_relaxed);
    if (n > be->cap_samples - (tail - head))
        return false; /* drop-NEWEST, whole chunk, caller counts the drop */
    const uint32_t mask = be->cap_samples - 1;
    uint32_t pos = tail & mask;
    uint32_t first = n < be->cap_samples - pos ? n : be->cap_samples - pos;
    memcpy(be->ring + pos, pcm, (size_t)first * sizeof(float));
    if (n > first)
        memcpy(be->ring, pcm + first, (size_t)(n - first) * sizeof(float));
    atomic_store_explicit(&be->tail, tail + n, memory_order_release);
    return true;
}

static void miniaudio_destroy(ame_audio_backend *base) {
    miniaudio_backend *be = (miniaudio_backend *)base;
    if (be->device_live)
        ma_device_uninit(&be->device); /* stops the device thread first */
    free(be->ring);
    free(be);
}

static const ame_audio_backend_ops MINIAUDIO_OPS = {
    .submit = miniaudio_submit,
    .destroy = miniaudio_destroy,
};

ame_audio_backend *ame_audio_backend_miniaudio_create(int sample_rate,
                                                       int channels,
                                                       int buffer_frames) {
    miniaudio_backend *be = calloc(1, sizeof *be);
    if (!be) {
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "audio backend (miniaudio): no memory for the handle");
        return NULL;
    }
    be->base.ops = &MINIAUDIO_OPS;
    be->base.kind = AME_AUDIO_BACKEND_MINIAUDIO;
    be->base.name = "miniaudio";
    be->channels = channels;

    /* ring: >= 4 periods of slack so a jittery producer pump cannot starve
     * the device, floored at 4096 frames (~85 ms at 48 kHz) */
    uint32_t period = buffer_frames > 0 ? (uint32_t)buffer_frames : 1024u;
    uint32_t cap_frames = ma_pow2_at_least(period * 4u);
    if (cap_frames < 4096u)
        cap_frames = 4096u;
    be->cap_samples = cap_frames * (uint32_t)channels;
    be->ring = malloc((size_t)be->cap_samples * sizeof(float));
    if (!be->ring) {
        ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                       "audio backend (miniaudio): no memory for the %u-frame "
                       "ring", cap_frames);
        free(be);
        return NULL;
    }

    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_f32; /* match SDL3's format exactly */
    cfg.playback.channels = (ma_uint32)channels;
    /* the mixer renders at sample_rate; ask miniaudio for exactly that and
     * let its converter handle a device that runs elsewhere ("proper sample
     * rate negotiation" - the ring carries mixer-rate PCM regardless) */
    cfg.sampleRate = (ma_uint32)sample_rate;
    if (buffer_frames > 0)
        cfg.periodSizeInFrames = (ma_uint32)buffer_frames; /* a hint */
    cfg.dataCallback = miniaudio_data_callback;
    cfg.pUserData = be;

    const ma_backend null_only[] = { ma_backend_null };
    const char *force_null = getenv("AME_AUDIO_MINIAUDIO_NULL");
    if (force_null && force_null[0] && force_null[0] != '0') {
        if (ma_device_init_ex(null_only, 1, NULL, &cfg, &be->device)
            != MA_SUCCESS)
            return &be->base; /* keep running silent (CI dummy audio) */
    } else if (ma_device_init(NULL, &cfg, &be->device) != MA_SUCCESS) {
        /* CI has no audio hardware: fall back to miniaudio's null device so
         * the ring path still RUNS (and gets ASan coverage), then to a silent
         * handle if even that is unavailable.
         * NOTE the fallback inits into the SAME be->device storage the failed
         * call left behind: that is only safe because miniaudio's init cleans
         * up after itself on failure - the vendor's failure cleanup is part
         * of its API for our purposes. Re-verify on a version bump. */
        if (ma_device_init_ex(null_only, 1, NULL, &cfg, &be->device)
            != MA_SUCCESS)
            return &be->base; /* keep running silent (CI dummy audio) */
    }
    if (ma_device_start(&be->device) != MA_SUCCESS) {
        ma_device_uninit(&be->device);
        return &be->base; /* silent handle, same contract as a failed open */
    }
    be->device_live = true;
    return &be->base;
}
