/* ame-next — audio: deterministic synth + decoded samples (audio.txt).
 *
 * ONE C implementation; web gets the same C via Emscripten. The audio
 * callback only pulls samples (audio_render); it never calls game logic and
 * never allocates. The sim publishes control through a lock-free command
 * queue (single producer = logic thread, single consumer = audio thread).
 *
 * Determinism: voice phases are 32.32 fixed-point integer accumulators, so
 * a fixed sample rate + command schedule renders byte-identical buffers per
 * binary (golden tests). Envelope/pan math is float but ordered identically
 * per binary (FP flags pinned in the build).
 */
#ifndef AME_AUDIO_H
#define AME_AUDIO_H

#include <ame/ame.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AME_AUDIO_VOICES 32
/* THE COMMAND RING LENGTH IS THE APP'S (caps ruling).
 *
 * AME_AUDIO_CMD_CAP is the DEFAULT and nothing else: 128 commands x 56 bytes is
 * 7 KB (measured), a comfortable margin at 60 Hz and a hard wall for an app
 * that queues a burst of SFX in one frame. The old answer was "recompile the
 * engine".
 *
 *   audio_init(rate, ch)         the default 128, unchanged behaviour
 *   audio_init_cap(rate, ch, n)  n commands; 0 means the default
 *
 * The ring is SPSC and the audio device callback reads it while the logic
 * thread writes, so TWO RULES decide the shape:
 *
 *   1. THE LENGTH IS FIXED WHILE THE RING IS LIVE. It is chosen once, in init,
 *      before any thread consumes. There is deliberately no mid-session
 *      resize: the producer indexes with `tail % cap` and the consumer with
 *      `head % cap`, so changing cap under them sends a producer and consumer
 *      to different slots for the same index - silent, driver-timing-dependent
 *      audio corruption. Growing a live ring is not worth that.
 *   2. THE STORAGE IS NEVER RELEASED WHILE A CALLBACK COULD HOLD IT. The
 *      default ring is inline in the engine's state, so it has no lifetime of
 *      its own; a grown ring is allocated in init and freed only in
 *      audio_shutdown(), after the device is detached. That is why init and
 *      shutdown are the only two functions that touch it.
 *
 * A SHRINKING init (or audio_shutdown + init with a smaller n) drops whatever
 * was still queued - commands are per-frame and the ring is drained every
 * callback, so that is the same thing a frame boundary does. */
#define AME_AUDIO_CMD_CAP 128      /* the DEFAULT command ring length */

typedef enum {
    AME_WAVE_SINE = 0,
    AME_WAVE_SQUARE,
    AME_WAVE_SAW,
    AME_WAVE_TRIANGLE,
    AME_WAVE_NOISE,
    AME_WAVE_PCM /* decoded-sample voice: reads a PCM buffer (setup
                   layer: the buffer is loaded ONCE and owned by the
                   caller; the mixer only reads it - audio.txt) */
} ame_wave;

/* synth patch — fixed struct, no allocation (two-layer rule: setup data) */
typedef struct {
    ame_wave wave;
    float    freq;      /* Hz */
    float    gain;      /* 0..1 */
    float    pan;       /* -1..1 (constant-power) */
    float    attack;    /* seconds to full */
    float    hold;      /* seconds at full (then release); loop ignores */
    float    release;   /* seconds to zero */
    bool     loop;      /* hold attack level indefinitely */
} ame_synth_cfg;

enum {
    AME_AUCMD_PLAY = 0, /* -> id */
    AME_AUCMD_STOP,     /* -> id */
    AME_AUCMD_SET_FREQ, /* -> id, f1 (legacy; SET_CFG carries everything) */
    AME_AUCMD_SET_GAIN, /* -> id, f1 (legacy) */
    AME_AUCMD_SET_PAN,  /* -> id, f1 (legacy) */
    AME_AUCMD_QUIT_VOICE,
    AME_AUCMD_NEW,      /* -> id, cfg: full voice reset (create via queue) */
    AME_AUCMD_SET_CFG,  /* -> id, cfg: full param patch via queue */
    AME_AUCMD_SET_PCM,  /* -> id, pcm, pcm_frames */
    AME_AUCMD_MASTER,   /* -> f1 */
};

typedef struct {
    uint8_t      cmd;   /* AME_AUCMD_* */
    uint8_t      id;
    float        f1;    /* scalar param (freq/gain/pan/master) */
    ame_synth_cfg cfg;  /* NEW / SET_CFG payload */
    const float *pcm;   /* SET_PCM payload (caller-owned; must outlive use) */
    int32_t      pcm_frames;
} ame_aucmd;

/* --- lifecycle ------------------------------------------------------------ */
/* Init the mixer for headless/testing. rate in Hz (48000 typical), channels
 * 1 or 2. Deterministic for a fixed rate+schedule. */
void audio_init(int sample_rate, int channels);
/* init with an explicit command-ring length. n = 0 means the default.
 * Returns false (previous state intact, error set) for a negative or absurd n;
 * the app keeps running on the default ring rather than failing to start. */
bool audio_init_cap(int sample_rate, int channels, int n);
/* the command ring length in force */
int audio_cmd_capacity(void);
void audio_shutdown(void);

/* Output backend vtable (Phase 1 platform decoupling: SDL3, miniaudio,
 * WebAudio shim, or dummy).
 *
 * Lifecycle contract:
 *  - `attach` starts pulling mixed stereo/mono float samples via
 *    `pull(out, frames, user)` and returns true when a live output device
 *    opened, or false on silent/headless fallback (not a fatal error).
 *  - An `attach` returning false MUST leave no callbacks active and no device
 *    resources open; `detach` will NOT be called after a failed `attach`.
 *  - `detach` MUST stop and synchronously join/quiesce every outstanding
 *    `pull` invocation before returning (`audio_init_cap` and `audio_shutdown`
 *    free or replace the command ring immediately after `detach` returns). */
typedef struct {
    const char *name;
    bool (*attach)(int sample_rate, int channels,
                   void (*pull)(float *out, int frames, void *user),
                   void *user);
    void (*detach)(void);
} ame_audio_backend;

/* Install an output backend (or NULL to restore the built-in default).
 * Refused with AME_ERR_INVALID_ARGUMENT while an audio device is attached
 * (keeps the active backend). A non-NULL backend must provide both attach and
 * detach callbacks. `backend->name` is copied into engine storage (up to 31
 * chars; NULL or empty defaults to "custom"). */
bool audio_set_backend(const ame_audio_backend *backend);
const char *audio_backend_name(void);

/* Attach/detach the active output backend.
 * Safe no-op when audio can't open (CI) — mixing state still usable.
 * Requires audio_init() FIRST: without a rate/channels the device request is
 * meaningless, so the call is refused with AME_ERR_NOT_INITIALIZED instead of
 * failing silently in the platform layer (state-audit.txt #5). */
bool audio_attach(void);
void audio_detach(void);

/* Legacy compatibility wrappers: forward to audio_attach()/audio_detach(). */
void audio_attach_sdl(void);
void audio_detach_sdl(void);

/* --- voices (logic thread; published via command queue) -------------------- */
/* create a voice slot (setup: cfg is copied); returns id or -1 when full */
int  audio_new_synth(const ame_synth_cfg *cfg);
/* decoded sample voice: stereo interleaved float PCM, loaded once by
 * the caller (see audio_load_wav). Returns a voice id, -1 if full. */
int  audio_new_decoded(const float *pcm_stereo, int frames, bool loop);
/* read a 16-bit PCM wav (mono or stereo) into NEWLY-ALLOCATED stereo
 * interleaved float samples (setup layer: call once, free() when the
 * voice is gone). Returns NULL on any format mismatch. */
float *audio_load_wav(const char *path, int *frames_out);
/* Decode an Ogg Opus FILE / MEMORY blob to the same caller-owned
 * stereo-float contract as audio_load_wav (audio.txt: "one C API for
 * both"). Opus is 48 kHz by spec; when the mixer runs at another rate
 * the decode is linearly resampled (deterministic). Requires the
 * engine built with opusfile (pkg-config opusfile); otherwise these
 * return NULL and audio_opus_available() reports false. */
float *audio_load_opus(const char *path, int *frames_out);
float *audio_load_opus_mem(const uint8_t *data, size_t len, int *frames_out);
bool  audio_opus_available(void);
void audio_set(int id, const ame_synth_cfg *cfg); /* republish patch */
void audio_play(int id);
void audio_stop(int id);
void audio_master(float gain);        /* 0..1 */
bool audio_voice_active(int id);      /* true while audible (atomic env) */

/* beat/energy helper for gameplay visuals: 0..1 envelope of a voice,
 * published by the render/mix side (one writer: audio thread) */
float audio_beat_amplitude(int id);

/* --- mixing (audio thread OR tests; the ONLY place samples are written) --- */
/* render interleaved samples into out (frames * channels floats). Pulls
 * pending commands first. No allocation, no logic calls, no file I/O. */
void audio_render(float *out, int frames);

/* diagnostics */
uint32_t audio_dropped_cmds(void);

#ifdef __cplusplus
}
#endif

#endif /* AME_AUDIO_H */
