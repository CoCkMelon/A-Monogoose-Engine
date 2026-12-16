/* ame-next — audio implementation (audio.txt). One .c owns the mixer.
 *
 * Threading (principles THREADING):
 *   - logic thread: audio_new_synth/audio_set/play/stop -> push cmds to SPSC ring
 *   - audio thread (or test): audio_render pulls cmds, advances voices, mixes
 *   - one writer per field: params flow logic->audio via ring; envelopes flow
 *     audio->logic via per-voice atomic snapshot (audio_beat_amplitude).
 */
#include <ame/audio.h>
#include <ame/audio_backend.h>
#include "ame/fs.h"
#include "internal/audio_backend_impl.h"
#include "internal/audio_wav.h"

#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- fixed-point phase: 32.32; wraps exactly; per-binary deterministic --- */
#define AU_PHASE_ONE (1LL << 32)

typedef struct {
    /* params (audio thread owns after cmd apply) */
    ame_synth_cfg cfg;
    /* render state */
    int64_t  phase;      /* 0..AU_PHASE_ONE * freq cycles */
    uint64_t t_start;    /* sample index since play */
    bool     playing;
    bool     used;
    float    env;        /* current envelope 0..1 */
    uint32_t noise;      /* xorshift state for noise */
    /* decoded PCM voice (AME_WAVE_PCM) - buffer owned by caller */
    const float *pcm;    /* stereo interleaved */
    int      pcm_frames;
    int64_t  pcm_pos;
    _Atomic uint32_t env_pub; /* env * 1024, published for gameplay */
} au_voice;

typedef struct {
    int       rate;
    int       channels;
    au_voice  v[AME_AUDIO_VOICES];
    float     master;
    /* SPSC command ring: producer = logic, consumer = audio.
     * Inline default + an optional grown ring, exactly like the event queue -
     * but the length is fixed for the LIFETIME of the ring (see audio.h): the
     * callback indexes with `head % cap` while the logic thread indexes with
     * `tail % cap`, so a length that changed under them would send the two
     * ends to different slots for the same index. init picks it; shutdown
     * frees it; nothing else touches it. */
    ame_aucmd ring[AME_AUDIO_CMD_CAP];
    ame_aucmd *ring_heap;   /* non-NULL only after audio_init_cap grew it */
    uint32_t   cmd_cap;     /* length in force; 0 == the inline ring */
    uint32_t   ring_tag;    /* AU_RING_TAG when ring_heap is live */
    _Atomic uint32_t head; /* consumer increments */
    _Atomic uint32_t tail; /* producer increments */
    uint32_t dropped;
    /* logic-thread mirror of slot usage: voice CREATE must not read the
     * audio-owned used/playing fields (TSan race, found post-review);
     * selection uses this mirror + the atomic env publication only. */
    uint8_t used_logic[AME_AUDIO_VOICES];
    uint8_t steal_rr;
    /* device backend (#134): the SDL3 device path lives in
     * audio_backend_sdl3.c; this is the engine-side handle */
    ame_audio_backend *be;
    bool attached;
} au_state;

static au_state S;

/* Written by audio_init_cap and nowhere else. */
#define AU_RING_TAG 0x41555251u   /* "AURQ" */
/* 4M commands is 224 MB of ame_aucmd (56 B each, measured): refused rather
 * than attempted. A command
 * ring is a FRAME of intent, not a soundtrack - if it is deeper than the frames
 * between two callbacks can carry, the burst is unbounded and the failure has
 * already happened. */
#define AU_RING_MAX 4194304

/* the ring in force. EVERY index below goes through these two, so "inline or
 * heap" is answered in exactly one place. */
static ame_aucmd *au_ring(void) {
    return S.ring_tag == AU_RING_TAG && S.ring_heap ? S.ring_heap : S.ring;
}
static uint32_t au_cap(void) {
    return S.ring_tag == AU_RING_TAG && S.ring_heap && S.cmd_cap
               ? S.cmd_cap : (uint32_t)AME_AUDIO_CMD_CAP;
}

/* deterministic noise */
static inline uint32_t au_noise(uint32_t *st) {
    uint32_t x = *st ? *st : 0x1234567u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *st = x;
    return x;
}

int audio_cmd_capacity(void) { return (int)au_cap(); }

/* the mixer's configured format (0/0 before audio_init): the device side
 * opens against these, never against literals (#134 review - an app that
 * re-inits the mixer at 44100 must not get a 48000 device) */
int audio_sample_rate(void) { return S.rate; }
int audio_channel_count(void) { return S.channels; }

void audio_init(int sample_rate, int channels) {
    (void)audio_init_cap(sample_rate, channels, 0);
}

bool audio_init_cap(int sample_rate, int channels, int n) {
    if (n < 0) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "audio_init_cap: %d commands is negative", n);
        return false;
    }
    uint32_t want = n == 0 ? (uint32_t)AME_AUDIO_CMD_CAP : (uint32_t)n;
    if (want > AU_RING_MAX) {
        ame_set_errorf(AME_ERR_INVALID_ARGUMENT,
                       "audio_init_cap: %u commands is %zu bytes, past the %d "
                       "limit", want, (size_t)want * sizeof(ame_aucmd),
                       AU_RING_MAX);
        return false;
    }
    /* THE DEVICE MUST BE OFF BEFORE THE RING CHANGES OR IS FREED: an attached
     * callback may be inside au_pop(), holding the old ring. Detaching first is
     * the only ordering that cannot free memory a live callback is reading. */
    bool was_attached = S.attached;
    audio_detach_sdl();
    /* THE DEVICE MUST BE OFF BEFORE THE RING CHANGES (the ruling below):
     * the wrapper's own backend is already detached above - anything still
     * pulling is the APP's (#134 edge), and its callback may be inside
     * au_pop() holding this very ring. Refuse and restore rather than
     * free memory a live callback is reading. */
    if (ame_audio_backend_puller_live()) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "audio_init_cap: an app-created sdl3 audio backend is "
                      "still attached - destroy it before resizing the "
                      "command ring (audio.h ruling)");
        if (was_attached)
            audio_attach_sdl();
        return false;
    }

    ame_aucmd *fresh = NULL;
    if (want > AME_AUDIO_CMD_CAP) {
        fresh = malloc((size_t)want * sizeof *fresh);
        if (!fresh) {
            ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                           "audio_init_cap: no memory for %u commands", want);
            if (was_attached)
                audio_attach_sdl();
            return false;
        }
    }
    if (S.ring_tag == AU_RING_TAG)
        free(S.ring_heap);   /* safe: detached above */

    memset(&S, 0, sizeof S);
    S.rate = sample_rate > 0 ? sample_rate : AME_AUDIO_DEFAULT_RATE;
    S.channels = channels == 2 ? 2 : 1;
    S.master = 1.0f;
    S.ring_heap = fresh;
    S.cmd_cap = fresh ? want : 0;
    S.ring_tag = fresh ? AU_RING_TAG : 0;
    atomic_init(&S.head, 0);
    atomic_init(&S.tail, 0);
    if (was_attached)
        audio_attach_sdl();
    return true;
}

void audio_shutdown(void) {
    audio_detach_sdl();       /* no callback may be reading the ring ... */
    if (S.ring_tag == AU_RING_TAG)
        free(S.ring_heap);    /* ... before it goes away */
    memset(&S, 0, sizeof S);
}

/* --- SDL device attach (thin wrapper over the backend, #134) ---------------
 *
 * The wrapper keeps the attach-before-init diagnostic (it reads the mixer's
 * rate/channels, which live here) and then hands the device to the backend.
 * The four SDL3 calls and the legacy pull callback are all in
 * audio_backend_sdl3.c; nothing else in this file knows SDL exists. */

static void au_pump_reset(void); /* the push-device pump below */

void audio_attach_sdl(void) {
    if (S.attached)
        return;
    if (S.rate <= 0 || S.channels <= 0) {
        /* before audio_init the mixer has no rate/channels, so the stream
         * request below is 0 Hz and SDL refuses it - the app would run
         * silent with no diagnostic (state-audit.txt #5). Say which call is
         * missing instead of failing quietly in the platform layer. */
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "audio_attach_sdl before audio_init: the mixer has no "
                      "rate or channel count yet");
        return;
    }
    /* The wrapper means ATTACH THE DEVICE, whatever this build ships:
     * sdl3 first (the legacy path, byte-identical), then miniaudio, then
     * dummy. On wasm the WEB sink leads (#241: no Emscripten, no
     * miniaudio) - it is pure C and compiled everywhere, so the chain
     * order is what puts it first there, and miniaudio is not in the
     * wasm chain at all (it has no wasm backend; the wasm target's
     * device is the web sink). The fallback only fires when a kind's TU
     * is absent (AME_ERR_UNSUPPORTED), so a default sdl3 build behaves
     * exactly as before. */
#if defined(__wasi__)
    /* the wasm target: the web sink leads - its host drains via
     * ame_web_audio_drain (no Emscripten, no miniaudio, #241).
     * NO miniaudio in this chain: miniaudio's webaudio backend is the
     * Emscripten API and miniaudio has no wasm32-wasi backend at all,
     * so on this target it could only ever be the null device - a
     * silent one, which is worse than the explicit dummy fallback.
     * The chain is also the last line of defence: the miniaudio TU
     * refuses to compile for a web target (audio_backend_miniaudio.c),
     * so naming the kind here could never attach it - but the chain
     * must not advertise a device the web cannot open.
     * MEASURED WITH: the wasm TU set (web + dummy sinks; no sdl3, no
     * miniaudio TU). tools/web_audio_guard_check.sh pins the shape. */
    const ame_audio_backend_kind chain[2] = {
        AME_AUDIO_BACKEND_WEB, AME_AUDIO_BACKEND_DUMMY,
    };
#elif defined(__EMSCRIPTEN__)
    /* the LEGACY web bundles: sdl3 leads (the SDL port's audio is
     * what drains today), then dummy. NO web sink here, for the same
     * measured reason as the desktop chain below: nothing on this
     * target calls ame_web_audio_drain() (the page loader only calls
     * _ame_audio_resume), so the web sink would attach, report live=1
     * and SILENTLY SWALLOW the mixer's samples - worse than the dummy,
     * which discards them and reports live=0. It used to sit before the
     * dummy as a placeholder for the drain host; the drain host is the
     * wasm32-wasi loader, not this build, so the placeholder is gone
     * with the variant it belonged to.
     * MEASURED WITH: the bundle TU set (sdl3 TU present - it always is,
     * the variant that dropped it is deleted; if sdl3's create() fails
     * at RUNTIME the chain lands on dummy, not on a silent sink).
     * tools/web_audio_guard_check.sh pins the shape. */
    const ame_audio_backend_kind chain[2] = {
        AME_AUDIO_BACKEND_SDL3, AME_AUDIO_BACKEND_DUMMY,
    };
#else
    /* the desktop: sdl3, then miniaudio, then dummy. NO web sink here,
     * and that is a measured rule (#271), not an omission: a native host
     * never calls ame_web_audio_drain(), so the web sink would attach,
     * report live=1 and silently SWALLOW the mixer's samples - worse
     * than the dummy, which discards them and reports live=0. A native
     * host that wants the web sink asks for it directly
     * (ame_audio_backend_create(AME_AUDIO_BACKEND_WEB, ...)), which is
     * exactly how the test suite drives it.
     * MEASURED WITH: sdl3 present -> sdl3 (the default build);
     * no sdl3 TU + miniaudio TU -> miniaudio (AME_WITH_AUDIO_BACKEND=
     * miniaudio, and the sdlop platform backend's pairing);
     * neither -> dummy (the CI "audio backends dummy" job's build).
     * tools/web_audio_guard_check.sh pins the shape. */
    const ame_audio_backend_kind chain[3] = {
        AME_AUDIO_BACKEND_SDL3, AME_AUDIO_BACKEND_MINIAUDIO,
        AME_AUDIO_BACKEND_DUMMY,
    };
#endif
    /* the bound derives from the array: a hardcoded count desyncs the
     * moment a chain's length changes (a 3-entry bound with two 2-entry
     * chains is an out-of-bounds read no compiler flags here) -
     * tools/web_audio_guard_check.sh pins this form alongside the shapes */
    for (int i = 0; i < (int)(sizeof chain / sizeof chain[0]) && !S.be; i++)
        S.be = ame_audio_backend_create(chain[i], S.rate, S.channels, 0);
    S.attached = S.be != NULL;
    if (S.attached) {
        au_pump_reset(); /* a fresh device re-syncs the pump clock */
        ame_log(AME_LOG_INFO, "audio_attach_sdl: device path %s",
                ame_audio_backend_name(S.be));
    }
}

void audio_detach_sdl(void) {
    ame_audio_backend_destroy(S.be); /* NULL-safe */
    S.be = NULL;
    S.attached = false;
    au_pump_reset();
}

/* --- the push-device pump (#134): a PULL device mixes from its own
 * callback (audio_backend_sdl3.c calls audio_render), but a PUSH device
 * (the wasm web sink's ring, miniaudio's) must be FED: whoever owns the
 * frame loop calls audio_pump_device() once per frame with the wall
 * clock in seconds, and the mixer advances + submits exactly the frames
 * the clock owes. The web bootstrap had NO such pump - nothing ever
 * called audio_render on wasm, the web sink's ring stayed empty, and
 * ame_web_audio_drain() zero-filled forever: every Pages build was
 * silent (measured: the PulseAudio monitor captured 0 frames of game
 * audio while the same rig recorded a browser oscillator at full
 * level). MEASURED WITH: the PA-null-sink recording of Biscuit's sfx +
 * tools/web_audio_pump_check.sh. */
static double g_pump_next_t = -1.0; /* wall seconds the next frame is due */
static float  g_pump_buf[1024 * 8]; /* <= 8 channels in 1024-frame chunks */

static void au_pump_reset(void) {
    g_pump_next_t = -1.0;
}

void audio_pump_device(double now_seconds) {
    if (!S.attached || !S.be || S.rate <= 0)
        return; /* no device yet (web: before web_engine_init) */
    if (ame_audio_backend_active(S.be) == AME_AUDIO_BACKEND_SDL3)
        return; /* pull device: its callback already drives audio_render */
    if (S.channels > 8)
        return; /* static chunk buffer bound; the engine runs 2 */
    if (g_pump_next_t < 0.0) {
        g_pump_next_t = now_seconds; /* arm the clock; no frames due yet */
        return;
    }
    double due = (now_seconds - g_pump_next_t) * (double)S.rate;
    if (due < 1.0)
        return;
    int want;
    if (due > 8192.0) {
        want = 8192;             /* a stalled tab loses TIME, never tries */
        g_pump_next_t = now_seconds - (double)want / (double)S.rate;
    } else {
        want = (int)due;
        g_pump_next_t += (double)want / (double)S.rate;
    }
    for (int left = want; left > 0;) {
        int n = left > 1024 ? 1024 : left;
        audio_render(g_pump_buf, n);
        (void)ame_audio_backend_submit(S.be, g_pump_buf, n);
        left -= n;
    }
}

/* --- command queue (SPSC) -------------------------------------------------- */

static bool au_push(ame_aucmd c) {
    uint32_t t = atomic_load_explicit(&S.tail, memory_order_relaxed);
    uint32_t h = atomic_load_explicit(&S.head, memory_order_acquire);
    uint32_t cap = au_cap();
    if (t - h >= cap) {
        S.dropped++;
        return false;
    }
    au_ring()[t % cap] = c;
    atomic_store_explicit(&S.tail, t + 1, memory_order_release);
    return true;
}

static bool au_pop(ame_aucmd *c) {
    uint32_t h = atomic_load_explicit(&S.head, memory_order_relaxed);
    uint32_t t = atomic_load_explicit(&S.tail, memory_order_acquire);
    if (h == t)
        return false;
    *c = au_ring()[h % au_cap()];
    atomic_store_explicit(&S.head, h + 1, memory_order_release);
    return true;
}

/* --- voice management (logic thread) --------------------------------------- */

static int au_new_voice(const ame_synth_cfg *cfg, const float *pcm,
                        int32_t pcm_frames) {
    /* Slot selection reads ONLY logic-owned state (used_logic mirror)
     * plus the atomic env publication - never the audio-owned fields.
     * The voice itself is (re)created by the audio thread when it
     * applies AME_AUCMD_NEW: no cross-thread plain writes anywhere. */
    if (!cfg)
        return -1;
    int id = -1;
    for (int i = 0; i < AME_AUDIO_VOICES; i++) {
        if (!S.used_logic[i]) { id = i; break; }
    }
    if (id < 0) {
        /* all slots previously used: prefer a currently-silent voice
         * (env publication reads are atomic, race-free), else steal
         * round-robin - deterministic given the render schedule */
        int silent = -1;
        for (int i = 0; i < AME_AUDIO_VOICES; i++) {
            int j = (S.steal_rr + i) % AME_AUDIO_VOICES;
            uint32_t e = atomic_load_explicit(&S.v[j].env_pub,
                                              memory_order_relaxed);
            if (e == 0) { silent = j; break; }
        }
        id = silent >= 0 ? silent
                         : (S.steal_rr = (S.steal_rr + 1) % AME_AUDIO_VOICES);
    }
    if (!au_push((ame_aucmd){ .cmd = AME_AUCMD_NEW, .id = (uint8_t)id,
                              .cfg = *cfg, .pcm = pcm,
                              .pcm_frames = pcm_frames }))
        return -1; /* ring full: voice NOT created - fail loudly */
    S.used_logic[id] = 1;
    return id;
}

int audio_new_decoded(const float *pcm_stereo, int frames, bool loop) {
    if (!pcm_stereo || frames <= 0)
        return -1;
    ame_synth_cfg cfg = { 0 };
    cfg.wave = AME_WAVE_PCM;
    cfg.gain = 1.0f;
    cfg.pan = 0.0f;
    cfg.loop = loop;
    return au_new_voice(&cfg, pcm_stereo, (int32_t)frames);
}

int audio_new_synth(const ame_synth_cfg *cfg) {
    return au_new_voice(cfg, NULL, 0);
}

void audio_set(int id, const ame_synth_cfg *cfg) {
    if (!cfg) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT, "audio_set: NULL cfg");
        return;
    }
    if (id < 0 || id >= AME_AUDIO_VOICES)
        return;
    /* the FULL patch travels as one command (wave/attack/hold/release/
     * loop included - the old trio only carried freq/gain/pan and a
     * racy setup-side struct copy); the audio thread owns cfg after */
    (void)au_push((ame_aucmd){ .cmd = AME_AUCMD_SET_CFG, .id = (uint8_t)id,
                               .cfg = *cfg });
}

void audio_play(int id) {
    if (id < 0 || id >= AME_AUDIO_VOICES)
        return;
    (void)au_push((ame_aucmd){ .cmd = AME_AUCMD_PLAY, .id = (uint8_t)id });
}

void audio_stop(int id) {
    if (id < 0 || id >= AME_AUDIO_VOICES)
        return;
    (void)au_push((ame_aucmd){ .cmd = AME_AUCMD_STOP, .id = (uint8_t)id });
}

void audio_master(float gain) {
    /* master is read every mix block by the audio thread: travel as a
     * command (the old direct write raced the mixer) */
    (void)au_push((ame_aucmd){ .cmd = AME_AUCMD_MASTER,
                               .f1 = ame_clampf(gain, 0.0f, 1.0f) });
}

bool audio_voice_active(int id) {
    if (id < 0 || id >= AME_AUDIO_VOICES)
        return false;
    /* audible = envelope active; reading the audio-owned playing flag
     * from here would be a cross-thread plain read (env is atomic) */
    return atomic_load_explicit(&S.v[id].env_pub, memory_order_acquire)
           > 0;
}

float audio_beat_amplitude(int id) {
    if (id < 0 || id >= AME_AUDIO_VOICES)
        return 0.0f;
    uint32_t e = atomic_load_explicit(&S.v[id].env_pub, memory_order_acquire);
    return (float)e / 1024.0f;
}

uint32_t audio_dropped_cmds(void) { return S.dropped; }

/* --- synthesis -------------------------------------------------------------- */

static inline float au_wave_sample(au_voice *v) {
    /* phase 0..AU_PHASE_ONE corresponds to one cycle */
    int64_t ph = v->phase & (AU_PHASE_ONE - 1);
    float frac = (float)((double)ph / (double)AU_PHASE_ONE);
    switch (v->cfg.wave) {
    case AME_WAVE_SINE:
        /* integer-friendly: sinf of 2pi*frac (float, per-binary determinism) */
        return sinf(frac * 6.283185307179586f) * 0.9f;
    case AME_WAVE_SQUARE:
        return frac < 0.5f ? 0.7f : -0.7f;
    case AME_WAVE_SAW:
        return (frac * 2.0f - 1.0f) * 0.8f;
    case AME_WAVE_TRIANGLE:
        return (frac < 0.5f ? frac * 4.0f - 1.0f : 3.0f - frac * 4.0f) * 0.9f;
    case AME_WAVE_NOISE:
        return ((float)(int32_t)au_noise(&v->noise) / 2147483648.0f) * 0.5f;
    case AME_WAVE_PCM:
        return 0.0f; /* handled inline in the mixer loop (stereo read) */
    }
    return 0.0f;
}

static void au_apply_cmd(ame_aucmd c) {
    if (c.id >= AME_AUDIO_VOICES)
        return;
    au_voice *v = &S.v[c.id];
    switch (c.cmd) {
    case AME_AUCMD_PLAY:
        v->playing = true;
        v->t_start = 0;
        v->env = 0.0f;
        v->pcm_pos = 0;
        break;
    case AME_AUCMD_STOP:
        v->playing = false;
        v->env = 0.0f;
        atomic_store_explicit(&v->env_pub, 0u, memory_order_release);
        break;
    case AME_AUCMD_SET_FREQ: v->cfg.freq = c.f1; break;
    case AME_AUCMD_SET_GAIN: v->cfg.gain = c.f1; break;
    case AME_AUCMD_SET_PAN:  v->cfg.pan = c.f1; break;
    case AME_AUCMD_QUIT_VOICE:
        v->playing = false;
        v->used = false;
        v->env = 0.0f;
        atomic_store_explicit(&v->env_pub, 0u, memory_order_release);
        break;
    case AME_AUCMD_NEW: /* (re)create: the ONLY writer of voice state */
        v->used = true;
        v->playing = false;
        v->cfg = c.cfg;
        v->phase = 0;
        v->t_start = 0;
        v->env = 0.0f;
        v->noise = 0x9e3779b9u ^ (uint32_t)(c.id * 2654435761u);
        v->pcm = c.pcm;
        v->pcm_frames = c.pcm_frames;
        v->pcm_pos = 0;
        atomic_store_explicit(&v->env_pub, 0u, memory_order_release);
        break;
    case AME_AUCMD_SET_CFG:
        v->cfg = c.cfg;
        break;
    case AME_AUCMD_SET_PCM:
        v->pcm = c.pcm;
        v->pcm_frames = c.pcm_frames;
        v->pcm_pos = 0;
        break;
    case AME_AUCMD_MASTER:
        S.master = c.f1;
        break;
    default: break;
    }
}

void audio_render(float *out, int frames) {
    if (!out || frames <= 0 || S.rate <= 0 || S.channels <= 0)
        return;
    /* pull all pending commands first (ordered) */
    ame_aucmd c;
    while (au_pop(&c))
        au_apply_cmd(c);

    const float dt = 1.0f / (float)S.rate;

    /* per-voice pan gains are CONSTANT across the block (commands apply
     * only at the block head), so compute the cosf/sinf pair ONCE per
     * voice here instead of per voice per sample. Same inputs, same
     * call order as before -> BIT-IDENTICAL output, ~2 fewer
     * transcendentals per voice-sample. */
    float pan_l[AME_AUDIO_VOICES], pan_r[AME_AUDIO_VOICES];
    for (int i = 0; i < AME_AUDIO_VOICES; i++) {
        float pan = ame_clampf(S.v[i].cfg.pan, -1.0f, 1.0f)
                  * 0.7853981634f; /* pi/4 scale: constant-power */
        pan_l[i] = cosf(pan) - sinf(pan);
        pan_r[i] = cosf(pan) + sinf(pan);
    }

    for (int f = 0; f < frames; f++) {
        float mix_l = 0.0f, mix_r = 0.0f;
        for (int i = 0; i < AME_AUDIO_VOICES; i++) {
            au_voice *v = &S.v[i];
            if (!v->used || !v->playing)
                continue;
            if (v->cfg.wave == AME_WAVE_PCM) {
                /* decoded sample: stereo passthrough (envelope-free;
                 * natural end or loop - audio.txt DECODED source) */
                if (!v->pcm || v->pcm_frames <= 0) {
                    v->playing = false;
                    atomic_store_explicit(&v->env_pub, 0u,
                                          memory_order_release);
                    continue;
                }
                if (v->pcm_pos >= v->pcm_frames) {
                    if (!v->cfg.loop) {
                        v->playing = false;
                        atomic_store_explicit(&v->env_pub, 0u,
                                              memory_order_release);
                        continue;
                    }
                    v->pcm_pos = 0;
                }
                float sl = v->pcm[(size_t)v->pcm_pos * 2] * v->cfg.gain;
                float sr = v->pcm[(size_t)v->pcm_pos * 2 + 1] * v->cfg.gain;
                v->pcm_pos++;
                mix_l += sl * pan_l[i];
                mix_r += sr * pan_r[i];
                atomic_store_explicit(&v->env_pub, 1024u,
                                      memory_order_relaxed);
                continue;
            }
            /* envelope: attack -> hold -> release (or loop) */
            float t = (float)v->t_start * dt;
            float atk = v->cfg.attack > 1e-6f ? v->cfg.attack : 1e-6f;
            float env;
            if (t < atk) {
                env = t / atk;
            } else if (v->cfg.loop) {
                env = 1.0f;
            } else {
                float held = t - atk;
                if (held < v->cfg.hold) {
                    env = 1.0f;
                } else {
                    float rel = v->cfg.release > 1e-6f ? v->cfg.release : 1e-6f;
                    env = 1.0f - (held - v->cfg.hold) / rel;
                    if (env <= 0.0f) {
                        env = 0.0f;
                        v->playing = false;
                    }
                }
            }
            v->env = env;
            atomic_store_explicit(&v->env_pub, (uint32_t)(env * 1024.0f),
                                  memory_order_relaxed);
            float s = au_wave_sample(v) * env * v->cfg.gain;
            mix_l += s * pan_l[i];
            mix_r += s * pan_r[i];
            /* advance phase: freq cycles/sec * dt sec per sample */
            double step = (double)v->cfg.freq * dt;
            v->phase += (int64_t)(step * (double)AU_PHASE_ONE);
            v->t_start++;
        }
        /* soft limiter */
        mix_l *= S.master;
        mix_r *= S.master;
        if (mix_l > 0.95f) mix_l = 0.95f;
        if (mix_l < -0.95f) mix_l = -0.95f;
        if (mix_r > 0.95f) mix_r = 0.95f;
        if (mix_r < -0.95f) mix_r = -0.95f;
        if (S.channels == 2) {
            out[f * 2] = mix_l;
            out[f * 2 + 1] = mix_r;
        } else {
            out[f] = (mix_l + mix_r) * 0.5f;
        }
    }
}

/* --- decoded samples: dependency-free 16-bit PCM wav reader ---------------- */

float *audio_load_wav(const char *path, int *frames_out) {
    if (!path || !frames_out)
        return NULL;
    *frames_out = 0;
    FILE *f = ame_fs_fopen(path, "rb");
    if (!f)
        return NULL;
    /* audit fix: WALK the RIFF chunks instead of trusting a canonical
     * 44-byte layout - files with a LIST/INFO chunk between fmt and
     * data parsed garbage before (wrong length, wrong samples).
     *
     * The walk itself lives in src/internal/audio_wav.h, because its
     * contract is about where it STOPS: a chunk size the loader refuses
     * ends the walk with the file position exactly at that chunk's
     * header, never past EOF and never rewound. See the header for why
     * that has to be observable from a test. */
    ame_wav_info w;
    if (!ame_wav_scan(f, &w)) {
        fclose(f);
        return NULL;
    }
    if (w.fmt != 1 /* PCM */ || (w.channels != 1 && w.channels != 2)
        || w.bits != 16 || w.rate == 0 || w.data_bytes == 0
        || w.data_bytes > (64u << 20)) {
        fclose(f);
        return NULL; /* only plain 16-bit PCM mono/stereo, like v0 needs */
    }
    uint32_t data_bytes = w.data_bytes;
    long data_at = w.data_at;
    uint16_t channels = w.channels;
    uint32_t rate = w.rate;
    if (fseek(f, data_at, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    size_t samples = data_bytes / 2; /* total 16-bit samples */
    int frames = (int)(samples / channels);
    if (frames <= 0) {
        fclose(f);
        return NULL;
    }
    int16_t *raw = malloc(data_bytes);
    if (!raw) {
        fclose(f);
        return NULL;
    }
    if (fread(raw, 1, data_bytes, f) != data_bytes) {
        free(raw);
        fclose(f);
        return NULL;
    }
    fclose(f);
    float *out = malloc((size_t)frames * 2 * sizeof(float));
    if (!out) {
        free(raw);
        return NULL;
    }
    for (int i = 0; i < frames; i++) {
        float l = (float)raw[i * channels] / 32768.0f;
        float r = channels == 2 ? (float)raw[i * channels + 1] / 32768.0f : l;
        out[i * 2] = l;
        out[i * 2 + 1] = r;
    }
    free(raw);
    (void)rate; /* the mixer runs at its own rate; resampling is a
                 * later-stage codec concern (Stage 3) */
    *frames_out = frames;
    return out;
}

/* --- Stage 3 arrived early: Ogg Opus decode ------------------------------ */
#if defined(AME_HAVE_OPUSFILE)
#include <opus/opusfile.h>

static float *au_opus_decode(OggOpusFile *of, int *frames_out) {
    /* op_read_float_stereo: always stereo float at 48 kHz (Opus spec) */
    size_t cap = 48000 * 2;
    float *buf = (float *)malloc(cap * sizeof(float));
    if (!buf) {
        op_free(of);
        return NULL;
    }
    size_t got = 0; /* interleaved floats */
    for (;;) {
        if (got + 2 * 120 > cap) { /* grow in 10 s-ish chunks */
            cap *= 2;
            float *nb = (float *)realloc(buf, cap * sizeof(float));
            if (!nb) {
                free(buf);
                op_free(of);
                return NULL;
            }
            buf = nb;
        }
        int n = op_read_float_stereo(of, buf + got, (int)(cap - got));
        if (n == 0)
            break; /* EOF */
        if (n < 0) { /* corrupt stream: fail the whole load */
            free(buf);
            op_free(of);
            return NULL;
        }
        got += (size_t)n * 2;
    }
    op_free(of);
    if (got == 0) {
        free(buf);
        return NULL;
    }
    /* mixer-rate resample (48k native -> S.rate), linear + deterministic */
    size_t in_frames = got / 2;
    float *out = buf;
    size_t out_frames = in_frames;
    if (S.rate > 0 && S.rate != 48000) {
        out_frames = in_frames * (size_t)S.rate / 48000u;
        if (out_frames == 0) {
            free(buf);
            return NULL;
        }
        out = (float *)malloc(out_frames * 2 * sizeof(float));
        if (!out) {
            free(buf);
            return NULL;
        }
        for (size_t i = 0; i < out_frames; i++) {
            /* fixed-point position: exact, no accumulating drift */
            size_t p = i * 48000u / (size_t)S.rate;
            size_t q = p + 1 < in_frames ? p + 1 : p;
            float t = (float)((uint64_t)i * 48000u % (uint64_t)S.rate)
                      / (float)S.rate;
            for (int ch = 0; ch < 2; ch++) {
                out[i * 2 + ch] =
                    buf[p * 2 + ch] + (buf[q * 2 + ch] - buf[p * 2 + ch]) * t;
            }
        }
        free(buf);
    }
    *frames_out = (int)out_frames;
    return out;
}

float *audio_load_opus(const char *path, int *frames_out) {
    if (!path || !frames_out)
        return NULL;
    *frames_out = 0;
    char resolved[1024];
    const char *p = ame_fs_read_path(path, resolved, sizeof resolved);
    if (!p)
        return NULL;
    int err = 0;
    OggOpusFile *of = op_open_file(p, &err);
    if (!of)
        return NULL;
    return au_opus_decode(of, frames_out);
}

float *audio_load_opus_mem(const uint8_t *data, size_t len, int *frames_out) {
    if (!data || len == 0 || !frames_out)
        return NULL;
    *frames_out = 0;
    int err = 0;
    OggOpusFile *of = op_open_memory(data, len, &err);
    if (!of)
        return NULL;
    return au_opus_decode(of, frames_out);
}

bool audio_opus_available(void) { return true; }

#else /* !AME_HAVE_OPUSFILE: honest stubs, engine still builds */

float *audio_load_opus(const char *path, int *frames_out) {
    (void)path;
    if (frames_out)
        *frames_out = 0;
    return NULL;
}

float *audio_load_opus_mem(const uint8_t *data, size_t len, int *frames_out) {
    (void)data;
    (void)len;
    if (frames_out)
        *frames_out = 0;
    return NULL;
}

bool audio_opus_available(void) { return false; }

#endif /* AME_HAVE_OPUSFILE */
