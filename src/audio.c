/* ame-next — audio implementation (audio.txt). One .c owns the mixer.
 *
 * Threading (principles THREADING):
 *   - logic thread: audio_new_synth/audio_set/play/stop -> push cmds to SPSC ring
 *   - audio thread (or test): audio_render pulls cmds, advances voices, mixes
 *   - one writer per field: params flow logic->audio via ring; envelopes flow
 *     audio->logic via per-voice atomic snapshot (audio_beat_amplitude).
 */
#include <ame/audio.h>
#include "ame/fs.h"

#if !defined(AME_AUDIO_NO_SDL)
#include <SDL3/SDL.h>
#endif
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
    /* Active device attachment state */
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
    audio_detach();

    ame_aucmd *fresh = NULL;
    if (want > AME_AUDIO_CMD_CAP) {
        fresh = malloc((size_t)want * sizeof *fresh);
        if (!fresh) {
            ame_set_errorf(AME_ERR_OUT_OF_MEMORY,
                           "audio_init_cap: no memory for %u commands", want);
            if (was_attached)
                (void)audio_attach();
            return false;
        }
    }
    if (S.ring_tag == AU_RING_TAG)
        free(S.ring_heap);   /* safe: detached above */

    memset(&S, 0, sizeof S);
    S.rate = sample_rate > 0 ? sample_rate : 48000;
    S.channels = channels == 2 ? 2 : 1;
    S.master = 1.0f;
    S.ring_heap = fresh;
    S.cmd_cap = fresh ? want : 0;
    S.ring_tag = fresh ? AU_RING_TAG : 0;
    atomic_init(&S.head, 0);
    atomic_init(&S.tail, 0);
    if (was_attached)
        (void)audio_attach();
    return true;
}

void audio_shutdown(void) {
    audio_detach();           /* no callback may be reading the ring ... */
    if (S.ring_tag == AU_RING_TAG)
        free(S.ring_heap);    /* ... before it goes away */
    memset(&S, 0, sizeof S);
}

/* --- Output backend attach (SDL3 / custom / dummy) ------------------------ */

static void au_pull_bridge(float *out, int frames, void *user) {
    (void)user;
    audio_render(out, frames);
}

#if !defined(AME_AUDIO_NO_SDL)
static SDL_AudioStream *g_sdl_stream;
static void (*g_sdl_pull)(float *out, int frames, void *user);
static void *g_sdl_user;
static int g_sdl_channels;

static void au_sdl_callback(void *userdata, SDL_AudioStream *stream,
                            int additional_amount, int total_amount) {
    (void)userdata; (void)total_amount;
    if (additional_amount <= 0 || !g_sdl_pull || g_sdl_channels <= 0)
        return;
    int frames = additional_amount / (int)(sizeof(float) * (size_t)g_sdl_channels);
    if (frames <= 0)
        return;
    static float buf[4096]; /* mix in chunks; callback never allocates */
    while (frames > 0) {
        int n = frames > 1024 ? 1024 : frames;
        g_sdl_pull(buf, n, g_sdl_user);
        SDL_PutAudioStreamData(stream, buf,
                               (int)(sizeof(float) * (size_t)n * (size_t)g_sdl_channels));
        frames -= n;
    }
}

static bool au_sdl_attach(int sample_rate, int channels,
                          void (*pull)(float *out, int frames, void *user),
                          void *user) {
    g_sdl_pull = pull;
    g_sdl_user = user;
    g_sdl_channels = channels;
    SDL_AudioSpec spec = { .format = SDL_AUDIO_F32, .channels = channels,
                           .freq = sample_rate };
    g_sdl_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                             &spec, au_sdl_callback, NULL);
    if (!g_sdl_stream) {
        g_sdl_pull = NULL;
        g_sdl_user = NULL;
        g_sdl_channels = 0;
        return false; /* keep running silent (CI dummy audio) */
    }
    if (!SDL_ResumeAudioStreamDevice(g_sdl_stream)) {
        SDL_DestroyAudioStream(g_sdl_stream);
        g_sdl_stream = NULL;
        g_sdl_pull = NULL;
        g_sdl_user = NULL;
        g_sdl_channels = 0;
        return false;
    }
    return true;
}

static void au_sdl_detach(void) {
    if (g_sdl_stream) {
        SDL_DestroyAudioStream(g_sdl_stream);
        g_sdl_stream = NULL;
    }
    g_sdl_pull = NULL;
    g_sdl_user = NULL;
    g_sdl_channels = 0;
}

static const ame_audio_backend g_default_backend = {
    .name = "sdl3",
    .attach = au_sdl_attach,
    .detach = au_sdl_detach,
};
#else
static bool au_dummy_attach(int sample_rate, int channels,
                            void (*pull)(float *out, int frames, void *user),
                            void *user) {
    (void)sample_rate; (void)channels; (void)pull; (void)user;
    return false;
}

static void au_dummy_detach(void) {}

static const ame_audio_backend g_default_backend = {
    .name = "dummy",
    .attach = au_dummy_attach,
    .detach = au_dummy_detach,
};
#endif

static ame_audio_backend g_custom_backend;
static char g_custom_name[32];
static bool g_has_custom_backend;

static const ame_audio_backend *au_active_backend(void) {
    return g_has_custom_backend ? &g_custom_backend : &g_default_backend;
}

bool audio_set_backend(const ame_audio_backend *backend) {
    if (S.attached) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "audio_set_backend while attached: call audio_detach() "
                      "before replacing the audio backend");
        return false;
    }
    if (!backend) {
        memset(&g_custom_backend, 0, sizeof g_custom_backend);
        g_has_custom_backend = false;
        return true;
    }
    if (!backend->attach || !backend->detach) {
        ame_set_error(AME_ERR_INVALID_ARGUMENT,
                      "audio_set_backend: backend requires non-NULL attach and "
                      "detach callbacks");
        return false;
    }
    g_custom_backend = *backend;
    const char *src_name = (backend->name && backend->name[0]) ? backend->name : "custom";
    snprintf(g_custom_name, sizeof g_custom_name, "%s", src_name);
    g_custom_backend.name = g_custom_name;
    g_has_custom_backend = true;
    return true;
}

const char *audio_backend_name(void) {
    return au_active_backend()->name;
}

bool audio_attach(void) {
    if (S.attached)
        return true;
    if (S.rate <= 0 || S.channels <= 0) {
        /* before audio_init the mixer has no rate/channels, so the stream
         * request below is 0 Hz and the backend refuses it - the app would run
         * silent with no diagnostic (state-audit.txt #5). Say which call is
         * missing instead of failing quietly in the platform layer. */
        ame_set_error(AME_ERR_NOT_INITIALIZED,
                      "audio_attach before audio_init: the mixer has no "
                      "rate or channel count yet");
        return false;
    }
    const ame_audio_backend *b = au_active_backend();
    if (!b->attach(S.rate, S.channels, au_pull_bridge, NULL))
        return false;
    S.attached = true;
    return true;
}

void audio_detach(void) {
    const ame_audio_backend *b = au_active_backend();
    if (S.attached) {
        b->detach();
        S.attached = false;
    }
}

void audio_attach_sdl(void) {
    (void)audio_attach();
}

void audio_detach_sdl(void) {
    audio_detach();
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
    uint8_t rhdr[12];
    if (fread(rhdr, 1, sizeof rhdr, f) != sizeof rhdr
        || memcmp(rhdr, "RIFF", 4) != 0 || memcmp(rhdr + 8, "WAVE", 4) != 0) {
        fclose(f);
        return NULL;
    }
    /* audit fix: WALK the RIFF chunks instead of trusting a canonical
     * 44-byte layout - files with a LIST/INFO chunk between fmt and
     * data parsed garbage before (wrong length, wrong samples) */
    uint16_t fmt = 0, channels = 0, bits = 0;
    uint32_t rate = 0, data_bytes = 0;
    long data_at = -1;
    for (;;) {
        uint8_t ch[8];
        size_t got = fread(ch, 1, sizeof ch, f);
        if (got != sizeof ch)
            break;
        uint32_t sz = (uint32_t)(ch[4] | (ch[5] << 8) | (ch[6] << 16)
                                 | ((uint32_t)ch[7] << 24));
        if (!memcmp(ch, "fmt ", 4) && sz >= 16 && sz <= 64) {
            uint8_t fmtb[64] = { 0 };
            if (fread(fmtb, 1, sz, f) != sz) {
                fclose(f);
                return NULL;
            }
            fmt = (uint16_t)(fmtb[0] | (fmtb[1] << 8));
            channels = (uint16_t)(fmtb[2] | (fmtb[3] << 8));
            rate = (uint32_t)(fmtb[4] | (fmtb[5] << 8) | (fmtb[6] << 16)
                              | ((uint32_t)fmtb[7] << 24));
            bits = (uint16_t)(fmtb[14] | (fmtb[15] << 8));
            if (sz & 1) {
                int pad = fgetc(f); /* chunks are word-aligned */
                (void)pad; /* clang -Wunused-result: consume explicitly */
            }
            continue;
        }
        if (!memcmp(ch, "data", 4)) {
            data_bytes = sz;
            data_at = ftell(f);
            break;
        }
        /* skip unknown chunk (word-aligned) */
        if (fseek(f, (long)sz + (sz & 1), SEEK_CUR) != 0)
            break;
    }
    if (fmt != 1 /* PCM */ || (channels != 1 && channels != 2)
        || bits != 16 || rate == 0 || data_at < 0 || data_bytes == 0
        || data_bytes > (64u << 20)) {
        fclose(f);
        return NULL; /* only plain 16-bit PCM mono/stereo, like v0 needs */
    }
    if (fseek(f, data_at, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    size_t samples = data_bytes / 2; /* total 16-bit samples */
    int frames = (int)(samples / channels);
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
