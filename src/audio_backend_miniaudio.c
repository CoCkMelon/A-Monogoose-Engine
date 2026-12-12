/* ame-next — miniaudio audio backend (#134 Phase 1).
 *
 * Threading (principles THREADING, same shape as the audio command ring):
 * producer = whoever calls submit() (release-stores tail); consumer =
 * miniaudio's device data callback (acquire-loads tail, release-stores
 * head). NO MUTEX, NO ALLOCATION, NO CALLS into the engine - criterion 7,
 * and the reason the ring exists instead of the callback mixing directly.
 *
 * The ring's length is FIXED for its lifetime (the audio.h ruling verbatim).
 * Underrun: the missing tail of the period is zeroed (silence, never a
 * stall). Overflow: drop-NEWEST, whole chunk, submit() returns false (the
 * audio.txt overflow policy). Only create/destroy allocate.
 */
/* THIS TU IS NOT A WEB BACKEND. miniaudio's WebAudio backend IS the
 * Emscripten API (external/miniaudio's ma_device_backend_webaudio), and
 * miniaudio has NO wasm32-wasi backend at all - the vendored header knows
 * neither MA_BACKEND_WASI nor __wasi__, so on the zig/wasi target miniaudio
 * has no device to open and could only ever be the null device. Either way
 * it is the wrong device on the web: the Emscripten bundle's device is the
 * SDL3 audio port (the Emscripten SDL3 port's WebAudio), and the zig/wasi
 * target's device is the pure-C web sink the page drains
 * (src/audio_backend_web.c, #266 P2/P3). miniaudio is the NATIVE device
 * path only (docs/audio.txt, AME-PLAN-NEXT.txt).
 *
 * The web builds also EXCLUDE this file by name (web/build.sh,
 * tests/web/build_drop_scale_test.sh, tests/web/build_biscuit_full.sh),
 * but that was convention, not enforcement: this TU compiled cleanly for
 * wasm32-wasi, so dropping the name from one EXCLUDE list would have
 * shipped miniaudio into a browser bundle with nothing complaining. This
 * #error makes the rule structural - a web build that pulls this TU in
 * fails loudly here, at the source, instead of quietly linking a device
 * the web cannot open.
 *
 * The guard tests __wasm__, not __EMSCRIPTEN__ || __wasi__. clang defines
 * __wasm__ for EVERY wasm32 target - the old JS-hosted one, wasi and a bare
 * wasm32-freestanding alike - and defines it on no native target, so it
 * is the one macro that says "this is the web" without a list to keep in
 * sync. Naming the two concrete toolchains instead left bare wasm32
 * unguarded: a freestanding wasm build would have compiled this TU and
 * linked a device with no wasm backend at all.
 */
#if defined(__wasm__)
#error "the miniaudio audio backend is not a web backend: its webaudio \
backend is Emscripten API and it has no wasm32-wasi backend at all. Web \
audio is the SDL3 port (Emscripten bundles) and the pure-C web sink \
(wasm32-wasi, #266 P2/P3); miniaudio is the native device path only. See \
docs/audio.txt."
#endif

/* setenv() is POSIX, and this file is compiled with strict C23 where the
 * declaration is hidden unless the feature macro is set. Must precede all
 * includes. */
#if defined(__linux__)
#define _DEFAULT_SOURCE 1
#endif

#include <ame/audio.h>
#include <ame/error.h>

#include "internal/audio_backend_impl.h"

#include <miniaudio.h>

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__)
#include <dlfcn.h>
#endif

#if defined(__linux__)
static void au_alsa_quiet(const char *file, int line, const char *function,
                          int err, const char *fmt, ...) {
    (void)file; (void)line; (void)function; (void)err; (void)fmt;
}

static void au_jack_quiet(const char *msg) { (void)msg; }

/* miniaudio's OWN log (0.12: ma_context_get_log + ma_log_register_callback).
 * The first-class way to silence the vendor, and the only one that covers
 * backends that do not expose a process-global error hook.
 *
 * WHY THIS EXISTS: the file already silenced libasound and libjack, but the
 * 0.12 vendor swap exists to add native PIPEWIRE - and PipeWire reports
 * through miniaudio's log, not through those libraries. Measured on a
 * device-less host after the swap: 114 PipeWire lines per test run
 * ("can't load config client.conf"), i.e. exactly the class of noise the
 * probe-chatter commit set out to remove, reintroduced by the backend the
 * commit was for. Engine errors go through ame_set_error*; vendor chatter is
 * noise. */
/* PipeWire's OWN logger, not miniaudio's.
 *
 * Measured on a device-less host: the 0.12 vendor swap exists to add native
 * PipeWire, and PipeWire then writes its config diagnostics straight to
 * stderr - 114 lines per test run ("can't load config client.conf").
 * miniaudio's documented log API does NOT help: it carries miniaudio's
 * messages, not libpipewire's, and registering a quiet callback left all 114
 * lines in place. The library's own switch does work - PIPEWIRE_DEBUG=0
 * drops them to zero - and this is the same "silence the vendor's probe
 * chatter" job the libasound/libjack handlers below do for their libraries.
 *
 * setenv+setdefault, not overwrite: an operator debugging PipeWire sets
 * PIPEWIRE_DEBUG themselves and must keep it. Only the default is ours. */
static void au_silence_pipewire_chatter(void) {
    /* Once, at FIRST create, and only when the operator has not set the
     * variable (env.txt: an existing value is theirs). setenv mutates
     * environ and is not thread-safe against concurrent getenv - the
     * once-gate keeps it before any device thread of ours exists
     * (#208 §16: the fix for "every create" was the gate, not a safer
     * setenv - there is no safe setenv). */
    static _Atomic int done;
    if (atomic_exchange_explicit(&done, 1, memory_order_relaxed))
        return;
    if (!getenv("PIPEWIRE_DEBUG"))
        setenv("PIPEWIRE_DEBUG", "0", 0);
}

static void au_silence_probe_chatter(void) {
    /* Vendor probe chatter, measured on a device-less host: 2201 stderr
     * lines in one test run - 1925 libasound "cannot find card" + 275
     * libjack "server is not running" - from miniaudio probing backends
     * at create(). Both libraries offer quiet handlers; install them
     * once and leave them (the engine reports its own errors through
     * ame_set_error*, vendor chatter is noise on every headless run).
     * dlopen, so no link-time dependency appears - miniaudio itself
     * dlopens these libraries too. Handles are kept: dlclose could
     * unmap under a live user. */
    static _Atomic int done;
    if (atomic_exchange_explicit(&done, 1, memory_order_relaxed))
        return;
    void *asound = dlopen("libasound.so.2", RTLD_NOW | RTLD_GLOBAL);
    if (asound) {
        void *sym = dlsym(asound, "snd_lib_error_set_handler");
        void (*set_handler)(void (*)(const char *, int, const char *, int,
                                     const char *, ...));
        memcpy(&set_handler, &sym, sizeof set_handler); /* dlsym -> fn
                                                           ptr idiom */
        if (set_handler)
            set_handler(au_alsa_quiet);
    }
    void *jack = dlopen("libjack.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (jack) {
        void (*set_err)(void (*)(const char *));
        void (*set_info)(void (*)(const char *));
        void *e = dlsym(jack, "jack_set_error_function");
        void *i = dlsym(jack, "jack_set_info_function");
        memcpy(&set_err, &e, sizeof set_err);
        memcpy(&set_info, &i, sizeof set_info);
        if (set_err)
            set_err(au_jack_quiet);
        if (set_info)
            set_info(au_jack_quiet);
    }
}
#endif

typedef struct {
    ame_audio_backend base;  /* MUST be first: ops cast back through it */
    /* TWO device structs: the null-device retry NEVER reuses storage a
     * failed init touched (#247 - a partially-cleaned failure on the
     * Windows path is the leading crash suspect under init churn) */
    ma_device device_primary;
    ma_device device_fallback;
    ma_device *device;       /* whichever init succeeded */
    bool device_live;        /* a device started (else silent handle) */
    int channels;
    /* SPSC sample ring. Counters are in SAMPLES (frames * channels) and run
     * free; the uint32 subtraction below is the distance, wrap-safe. */
    float *ring;
    uint32_t cap_samples;    /* power of two */
    _Atomic uint32_t head;   /* consumer advances */
    _Atomic uint32_t tail;   /* producer advances */
} miniaudio_backend;

static uint32_t ma_pow2_at_least(uint32_t v) {
    /* saturate at 2^31: past it p <<= 1 wraps to 0 and this loop would spin
     * forever (#134 audit). The loop bound makes the check local, so every
     * caller is safe - not just create(), which also bounds its request. */
    uint32_t p = 1;
    while (p < v && p < 0x80000000u)
        p <<= 1;
    return p;
}

static void miniaudio_data_callback(ma_device *device, void *output,
                                    const void *input, ma_uint32 frame_count) {
    (void)input;
    miniaudio_backend *be = device->pUserData;
    /* TEST-ONLY hook (impl.h): never set in production - one not-taken
     * branch per period. Acquire pairs with the setter's release, so a gate
     * installed after the device started is visible here with its user
     * pointer already published. */
    void (*gate)(void *) =
        atomic_load_explicit(&be->base.test_gate, memory_order_acquire);
    if (gate)
        gate(atomic_load_explicit(&be->base.test_gate_user,
                                  memory_order_relaxed));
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
        ma_device_uninit(be->device); /* stops the device thread first */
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

    /* Ring depth is decoupled from the device period (#134 research: a
     * 65536-frame request used to mean a 65536-frame PERIOD - 1.36 s of
     * latency - and destroy() waited that join out). buffer_frames now
     * sizes the BUFFERING: ring >= 4x the request, floor 4096 frames; the
     * period is clamped to 4096 frames. Deep buffering must not mean huge
     * periods or slow teardown. */
    uint32_t request = buffer_frames > 0 ? (uint32_t)buffer_frames : 1024u;
    if (request > 65536u)
        request = 65536u; /* #202: bounds the period below and the 4x ring
                           * request before either can overflow uint32 */
    uint32_t period = request > 4096u ? 4096u : request;
    uint32_t cap_frames = ma_pow2_at_least(request * 4u);
    if (cap_frames < 4096u)
        cap_frames = 4096u;
    /* round in SAMPLES, not frames (#266 review): pow2-frames * channels
     * is not a power of two for 3+ channels, breaking the mask arithmetic */
    be->cap_samples = ma_pow2_at_least(cap_frames * (uint32_t)channels);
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
        cfg.periodSizeInFrames = period; /* a hint; clamped, see above */
    cfg.dataCallback = miniaudio_data_callback;
    cfg.pUserData = be;

    /* 0.12: backend selection rides the device config's contextConfig -
     * a backend is identified by its vtable. null-only = the CI path. */
    const ma_device_backend_config null_only[] = {
        { ma_device_backend_null, NULL },
    };
#if defined(__linux__)
    au_silence_pipewire_chatter();
    au_silence_probe_chatter();
#endif
    const char *force_null = getenv("AME_AUDIO_MINIAUDIO_NULL");
    be->device = &be->device_primary;
    if (force_null && force_null[0] && force_null[0] != '0') {
        cfg.contextConfig.pBackends = null_only;
        cfg.contextConfig.backendCount = 1;
        if (ma_device_init(&cfg, be->device) != MA_SUCCESS)
            return &be->base; /* keep running silent (CI dummy audio) */
    } else if (ma_device_init(&cfg, be->device) != MA_SUCCESS) {
        /* CI has no audio hardware: fall back to miniaudio's null device so
         * the ring path still RUNS (and gets ASan coverage), then to a
         * silent handle if even that is unavailable. The retry gets a FRESH
         * ma_device (#247): a second init never reuses storage a failed one
         * touched, so the vendor's failure-cleanup contract is not
         * load-bearing - the earlier "re-verify on a version bump" note
         * resolved by removing the dependency. */
        be->device = &be->device_fallback;
        cfg.contextConfig.pBackends = null_only;
        cfg.contextConfig.backendCount = 1;
        if (ma_device_init(&cfg, be->device) != MA_SUCCESS)
            return &be->base; /* keep running silent (CI dummy audio) */
    }
    if (ma_device_start(be->device) != MA_SUCCESS) {
        ma_device_uninit(be->device);
        return &be->base; /* silent handle, same contract as a failed open */
    }
    be->device_live = true;
    be->base.live = true; /* device started (or the null fallback: it
                          * consumes the ring on schedule - counts as live) */
    return &be->base;
}
