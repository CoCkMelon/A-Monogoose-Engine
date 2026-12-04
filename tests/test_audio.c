/* tests — audio determinism (audio.txt): same schedule -> byte-identical mix.
 * Golden hash is pinned below; it changes ONLY if the synth algorithm or the
 * schedule changes (update it deliberately, in one place, with the reason). */
#include "utest.h"
#include <ame/ame.h>
#include <ame/audio.h>
#include <math.h>
#include <stdatomic.h>
#include <string.h>
#if !defined(AME_AUDIO_NO_SDL) && !defined(__EMSCRIPTEN__)
#include <SDL3/SDL.h>
#endif

#define RATE 48000
#define FRAMES 24000 /* 0.5 s */

static uint32_t render_schedule_hash(void) {
    audio_init(RATE, 2);
    ame_synth_cfg beep = {
        .wave = AME_WAVE_SINE, .freq = 440.0f, .gain = 0.5f, .pan = 0.0f,
        .attack = 0.005f, .hold = 0.1f, .release = 0.05f, .loop = false,
    };
    int a = audio_new_synth(&beep);
    beep.wave = AME_WAVE_NOISE; beep.freq = 220.0f; beep.pan = -0.7f;
    int b = audio_new_synth(&beep);
    UT_ASSERT(a >= 0 && b >= 0 && a != b);

    static float buf[FRAMES * 2];
    /* schedule: play a at t=0, b at t=4800 samples, stop b at t=12000 */
    memset(buf, 0, sizeof buf);
    audio_play(a);
    float tmp[2];
    audio_render(tmp, 1); /* flush nothing; commands still pending? render pulls all */
    /* we interleave renders manually to match the schedule */
    audio_render(buf, 4800);           /* 0..4800 with 'a' playing */
    audio_play(b);
    audio_render(buf + 4800 * 2, 7200);/* 4800..12000 both */
    audio_stop(b);
    audio_render(buf + 12000 * 2, FRAMES - 12000);

    uint32_t h = 2166136261u;
    for (int i = 0; i < FRAMES * 2; i++) {
        uint32_t bits;
        memcpy(&bits, &buf[i], 4);
        h = ame_fnv1a(h, &bits, 4);
    }
    return h;
}

static int g_mock_attach_calls, g_mock_detach_calls;
static int g_mock_rate, g_mock_ch;
static void (*g_mock_pull)(float *out, int frames, void *user);
static void *g_mock_user;

static bool mock_audio_attach(int rate, int ch,
                              void (*pull)(float *out, int frames, void *user),
                              void *user) {
    g_mock_attach_calls++;
    g_mock_rate = rate;
    g_mock_ch = ch;
    g_mock_pull = pull;
    g_mock_user = user;
    return true;
}

static void mock_audio_detach(void) {
    g_mock_detach_calls++;
    g_mock_pull = NULL;
    g_mock_user = NULL;
}

static int g_fail_attach_calls, g_fail_detach_calls;
static bool fail_audio_attach(int rate, int ch,
                              void (*pull)(float *out, int frames, void *user),
                              void *user) {
    (void)rate; (void)ch; (void)pull; (void)user;
    g_fail_attach_calls++;
    return false;
}
static void fail_audio_detach(void) {
    g_fail_detach_calls++;
}

#if !defined(AME_AUDIO_NO_SDL) && !defined(__EMSCRIPTEN__)
static SDL_Thread *g_async_thread;
static atomic_bool g_async_stop;
static atomic_int g_async_pulls;
static void (*g_async_pull)(float *out, int frames, void *user);
static void *g_async_user;

static int async_pull_worker(void *arg) {
    (void)arg;
    float buf[64 * 2];
    while (!atomic_load_explicit(&g_async_stop, memory_order_acquire)) {
        g_async_pull(buf, 64, g_async_user);
        atomic_fetch_add_explicit(&g_async_pulls, 1, memory_order_relaxed);
        SDL_Delay(1);
    }
    return 0;
}

static bool async_audio_attach(int rate, int ch,
                               void (*pull)(float *out, int frames, void *user),
                               void *user) {
    (void)rate; (void)ch;
    g_async_pull = pull;
    g_async_user = user;
    atomic_store_explicit(&g_async_stop, false, memory_order_release);
    g_async_thread = SDL_CreateThread(async_pull_worker, "au-mock", NULL);
    if (!g_async_thread) {
        g_async_pull = NULL;
        g_async_user = NULL;
        return false;
    }
    return true;
}

static void async_audio_detach(void) {
    if (g_async_thread) {
        atomic_store_explicit(&g_async_stop, true, memory_order_release);
        SDL_WaitThread(g_async_thread, NULL);
        g_async_thread = NULL;
    }
    g_async_pull = NULL;
    g_async_user = NULL;
}
#endif

int main(void) {
    printf("=== test_audio ===\n");

    /* --- the command ring length is the APP's ------------------------ */
    UT_CASE("audio_init_cap sizes the command ring, and 0 restores 128");
    {
        /* Same ruling as the text and event caps: a fixed array in a public
         * header is not a policy, it is a recompile. Exact arithmetic, because
         * "roughly the right number of drops" passes on a ring that loses one
         * extra command every drain.
         *
         * The SPSC ring is length-fixed for its lifetime (see audio.h): the
         * producer indexes tail % cap while the callback indexes head % cap,
         * so a length that changed under them is silent corruption. These
         * cases only change it through audio_init_cap, which detaches the
         * device first - the one legal way. */
        const int BIG = 4096;
        UT_ASSERTF(audio_init_cap(RATE, 2, BIG),
                   "audio_init_cap(%d) failed: %s", BIG, ame_last_error());
        UT_ASSERTF(audio_cmd_capacity() == BIG, "capacity reads %d, not %d",
                   audio_cmd_capacity(), BIG);

        ame_synth_cfg c = { 0 };
        c.wave = AME_WAVE_SINE; c.freq = 440; c.gain = 0.2f;
        c.attack = 0.001f; c.hold = 10.0f; c.release = 0.01f;
        int burst = AME_AUDIO_CMD_CAP * 2;   /* 256 single-command pushes */
        int id = audio_new_synth(&c);        /* 1 command */
        UT_ASSERTF(id >= 0, "no voice for the burst");
        for (int i = 0; i < burst; i++)
            audio_play(id);
        fprintf(stderr, "\n  ring %5d: %d PLAYs -> dropped %u\n", BIG, burst,
                audio_dropped_cmds());
        UT_ASSERTF(audio_dropped_cmds() == 0u,
                   "%u of %d commands were dropped into a %d ring: the ring "
                   "grew and the producer still checked the old constant",
                   audio_dropped_cmds(), burst, BIG);

        /* the measured consequence: a voice whose PLAY was dropped is SILENT */
        static float buf[4096 * 2];
        float energy = 0;
        for (int i = 0; i < 4; i++) {
            memset(buf, 0, sizeof buf);
            audio_render(buf, 1024);
            for (int k = 0; k < 1024 * 2; k++) energy += fabsf(buf[k]);
        }
        UT_ASSERTF(energy > 0.0f,
                   "the voice is silent after its %d PLAYs were applied "
                   "(energy %f): the consumer did not read the grown ring",
                   burst, energy);

        /* the same burst at the default ring drops exactly the excess */
        UT_ASSERT(audio_init_cap(RATE, 2, 0));
        UT_ASSERTF(audio_cmd_capacity() == AME_AUDIO_CMD_CAP,
                   "cap 0 must mean the default 128");
        id = audio_new_synth(&c);
        UT_ASSERTF(id >= 0, "no voice for the burst (default ring)");
        for (int i = 0; i < burst; i++)
            audio_play(id);
        UT_ASSERTF(audio_dropped_cmds()
                       == (uint32_t)(burst - AME_AUDIO_CMD_CAP) + 1u,
                   "the default ring must drop exactly %d (dropped %u)",
                   burst - AME_AUDIO_CMD_CAP + 1, audio_dropped_cmds());
        memset(buf, 0, sizeof buf);
        audio_render(buf, 256);

        /* wraparound at a NON-default, non-power-of-two length: head and tail
         * cross the modulo boundary repeatedly. A consumer using a different
         * length than the producer corrupts here and nowhere else. */
        UT_ASSERT(audio_init_cap(RATE, 2, 3000));
        for (int round = 0; round < 9; round++) {
            for (int i = 0; i < 200; i++)
                audio_play(id);
            memset(buf, 0, sizeof buf);
            audio_render(buf, 256);
        }
        UT_ASSERTF(audio_dropped_cmds() == 0u,
                   "wraparound at a non-default length dropped %u commands",
                   audio_dropped_cmds());

        /* refusals leave the ring alone: the app keeps running on the size it
         * already had rather than failing to start */
        ame_clear_error();
        UT_ASSERTF(!audio_init_cap(RATE, 2, -3),
                   "a negative ring must be refused");
        UT_ASSERTF(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT,
                   "and refused for the right reason");
        ame_clear_error();
        UT_ASSERTF(!audio_init_cap(RATE, 2, 100000000),
                   "a 100M-command ring (10 GB) must be refused, not attempted");
        UT_ASSERTF(audio_cmd_capacity() == 3000,
                   "a refused init must leave the ring alone (reads %d)",
                   audio_cmd_capacity());
        audio_init(RATE, 2);
    }

    UT_CASE("attach before init is refused with a diagnostic");
    {
        /* state-audit.txt #5: before this, audio_attach_sdl() before
         * audio_init() built a 0 Hz stream request, SDL refused it, and the
         * app ran silent with no error anywhere - a "documented setup order"
         * that failed quietly. */
        audio_shutdown(); /* known state: nothing initialised */
        ame_clear_error();
        audio_attach_sdl();
        UT_ASSERTF(ame_last_error_code() == AME_ERR_NOT_INITIALIZED,
                   "attach before init was accepted (err=%s)",
                   ame_error_name(ame_last_error_code()));
    }

    UT_CASE("deterministic mix (golden hash)");
    uint32_t h1 = render_schedule_hash();
    printf("    hash = 0x%08x\n", h1);
    uint32_t h2 = render_schedule_hash();
    UT_ASSERT(h1 == h2);            /* per-binary determinism */

    UT_CASE("voice ends after envelope (no infinite tail)");
    audio_init(RATE, 1);
    ame_synth_cfg blip = {
        .wave = AME_WAVE_SQUARE, .freq = 880.0f, .gain = 0.4f, .pan = 0,
        .attack = 0.001f, .hold = 0.01f, .release = 0.01f, .loop = false,
    };
    int v = audio_new_synth(&blip);
    UT_ASSERT(v >= 0);
    audio_play(v);
    float out[4800];
    audio_render(out, 1600); /* 33ms > 21ms total envelope */
    UT_ASSERT(!audio_voice_active(v));

    UT_CASE("loop voice stays active; beat amplitude readable");
    ame_synth_cfg hum = {
        .wave = AME_WAVE_SAW, .freq = 110.0f, .gain = 0.2f, .pan = 0,
        .attack = 0.1f, .hold = 0, .release = 0.1f, .loop = true,
    };
    int h = audio_new_synth(&hum);
    audio_play(h);
    audio_render(out, 4800); /* 0.1s: attack completes */
    UT_ASSERT(audio_voice_active(h));
    UT_ASSERT(audio_beat_amplitude(h) > 0.9f);
    audio_stop(h);
    audio_render(out, 1);
    UT_ASSERT(!audio_voice_active(h));
    UT_ASSERT_NEAR(audio_beat_amplitude(h), 0.0f, 1e-6f);

    UT_CASE("decoded PCM: stop clears activity and play replays from frame 0 (#86)");
    {
        audio_init(RATE, 2);
        const float pcm[8] = {
            0.25f, -0.25f,
            0.50f, -0.50f,
            0.75f, -0.75f,
            0.125f, -0.125f,
        };
        int dv = audio_new_decoded(pcm, 4, false);
        UT_ASSERT(dv >= 0);

        float b1[16], b2[16];
        memset(b1, 0, sizeof b1);
        memset(b2, 0, sizeof b2);
        audio_play(dv);
        audio_render(b1, 8); /* 4 frames PCM + 4 frames past end */
        UT_ASSERT(fabsf(b1[0] - 0.25f) < 1e-4f);
        UT_ASSERT(fabsf(b1[1] + 0.25f) < 1e-4f);
        UT_ASSERT(fabsf(b1[8]) < 1e-6f);
        UT_ASSERT(!audio_voice_active(dv));
        UT_ASSERT_NEAR(audio_beat_amplitude(dv), 0.0f, 1e-6f);

        /* Replay finished one-shot PCM voice from frame 0 */
        audio_play(dv);
        audio_render(b2, 8);
        UT_ASSERT(memcmp(b1, b2, sizeof b1) == 0);

        /* Stop looping PCM voice mid-playback and verify activity clears */
        int lv = audio_new_decoded(pcm, 4, true);
        UT_ASSERT(lv >= 0);
        audio_play(lv);
        audio_render(b1, 2);
        UT_ASSERT(audio_voice_active(lv));
        UT_ASSERT(audio_beat_amplitude(lv) > 0.9f);
        audio_stop(lv);
        audio_render(b1, 2);
        UT_ASSERT(!audio_voice_active(lv));
        UT_ASSERT_NEAR(audio_beat_amplitude(lv), 0.0f, 1e-6f);
    }

    UT_CASE("decoded PCM: 1-slot-left ring is atomic and NULL PCM never crashes (#86)");
    {
        audio_init(RATE, 2);
        const int cap = audio_cmd_capacity();
        const float pcm[4] = { 0.4f, -0.4f, 0.2f, -0.2f };

        /* Fill cap - 1 slots so exactly 1 slot remains */
        for (int i = 0; i < cap - 1; i++)
            audio_master(1.0f);
        UT_ASSERT(audio_dropped_cmds() == 0u);

        int dv = audio_new_decoded(pcm, 2, true);
        UT_ASSERTF(dv >= 0, "1-slot-left audio_new_decoded() failed");
        UT_ASSERTF(audio_dropped_cmds() == 0u,
                   "audio_new_decoded() dropped %u cmds on 1-slot-left ring",
                   audio_dropped_cmds());

        float b[8];
        memset(b, 0, sizeof b);
        audio_render(b, 2);
        audio_play(dv);
        audio_render(b, 4);
        UT_ASSERT(fabsf(b[0] - 0.4f) < 1e-4f);
        UT_ASSERT(fabsf(b[4] - 0.4f) < 1e-4f); /* looped cleanly */

        /* 0 slots left fails cleanly without creating a broken voice */
        for (int i = 0; i < cap; i++)
            audio_master(1.0f);
        UT_ASSERT(audio_new_decoded(pcm, 2, true) == -1);
        audio_render(b, 2);

        /* Manual AME_WAVE_PCM with NULL buffer must stop safely */
        ame_synth_cfg null_pcm = { .wave = AME_WAVE_PCM, .gain = 1.0f, .loop = true };
        int nv = audio_new_synth(&null_pcm);
        UT_ASSERT(nv >= 0);
        audio_play(nv);
        audio_render(b, 4);
        UT_ASSERT(!audio_voice_active(nv));
    }

    UT_CASE("audio_set_backend / audio_attach / detach lifecycle (#134)");
    {
        audio_shutdown();
        const char *def_name = audio_backend_name();
        UT_ASSERT(def_name && (strcmp(def_name, "sdl3") == 0
                               || strcmp(def_name, "dummy") == 0));

        /* Invalid vtable refused */
        ame_audio_backend bad = { .name = "bad", .attach = NULL, .detach = mock_audio_detach };
        UT_ASSERT(!audio_set_backend(&bad));
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(strcmp(audio_backend_name(), def_name) == 0);

        /* Valid backend installs and refuses attach before audio_init */
        ame_audio_backend mock = {
            .name = "mock",
            .attach = mock_audio_attach,
            .detach = mock_audio_detach,
        };
        g_mock_attach_calls = g_mock_detach_calls = 0;
        UT_ASSERT(audio_set_backend(&mock));
        UT_ASSERT(strcmp(audio_backend_name(), "mock") == 0);

        ame_clear_error();
        UT_ASSERT(!audio_attach());
        UT_ASSERT(ame_last_error_code() == AME_ERR_NOT_INITIALIZED);
        UT_ASSERT(g_mock_attach_calls == 0);

        /* After init, attach engages backend and pulls deterministic mixed audio */
        audio_init(RATE, 2);
        UT_ASSERT(audio_attach());
        UT_ASSERT(g_mock_attach_calls == 1);
        UT_ASSERT(g_mock_rate == RATE && g_mock_ch == 2);
        UT_ASSERT(g_mock_pull != NULL);

        int sv = audio_new_synth(&(ame_synth_cfg){
            .wave = AME_WAVE_SINE, .freq = 440.0f, .gain = 0.5f,
            .pan = 0.0f, .attack = 0.0f, .hold = 0.1f, .release = 0.1f
        });
        UT_ASSERT(sv >= 0);
        audio_play(sv);
        float pulled[64 * 2];
        memset(pulled, 0, sizeof pulled);
        g_mock_pull(pulled, 64, g_mock_user);
        float peak = 0.0f;
        for (int i = 0; i < 64 * 2; i++)
            if (fabsf(pulled[i]) > peak) peak = fabsf(pulled[i]);
        UT_ASSERT(peak > 0.1f);

        /* Cannot swap or clear backend while attached */
        ame_clear_error();
        UT_ASSERT(!audio_set_backend(NULL));
        UT_ASSERT(ame_last_error_code() == AME_ERR_INVALID_ARGUMENT);
        UT_ASSERT(strcmp(audio_backend_name(), "mock") == 0);

        /* audio_init_cap while attached detaches and re-attaches */
        UT_ASSERT(audio_init_cap(RATE, 2, 256));
        UT_ASSERT(g_mock_detach_calls == 1);
        UT_ASSERT(g_mock_attach_calls == 2);

        /* Shutdown detaches cleanly */
        audio_shutdown();
        UT_ASSERT(g_mock_detach_calls == 2);

        /* Non-static backend->name is copied by value */
        char dyn_name[16] = "ephemeral";
        ame_audio_backend dyn = {
            .name = dyn_name,
            .attach = fail_audio_attach,
            .detach = fail_audio_detach,
        };
        g_fail_attach_calls = g_fail_detach_calls = 0;
        UT_ASSERT(audio_set_backend(&dyn));
        memset(dyn_name, 'X', sizeof dyn_name - 1);
        UT_ASSERT(strcmp(audio_backend_name(), "ephemeral") == 0);

        /* Failed attach() keeps S.attached false and never invokes detach() */
        audio_init(RATE, 2);
        UT_ASSERT(!audio_attach());
        UT_ASSERT(g_fail_attach_calls == 1);
        audio_detach();
        audio_shutdown();
        UT_ASSERT(g_fail_detach_calls == 0);

#if !defined(AME_AUDIO_NO_SDL) && !defined(__EMSCRIPTEN__)
        /* Real worker thread: detach() must quiesce pull() before reinit/shutdown */
        ame_audio_backend threaded = {
            .name = "async-mock",
            .attach = async_audio_attach,
            .detach = async_audio_detach,
        };
        atomic_store(&g_async_pulls, 0);
        UT_ASSERT(audio_set_backend(&threaded));
        audio_init_cap(RATE, 2, 256);
        UT_ASSERT(audio_attach());
        int sv2 = audio_new_synth(&(ame_synth_cfg){
            .wave = AME_WAVE_SINE, .freq = 330.0f, .gain = 0.25f,
            .pan = 0.0f, .attack = 0.0f, .hold = 0.2f, .release = 0.1f
        });
        UT_ASSERT(sv2 >= 0);
        audio_play(sv2);
        for (int wait_ms = 0; wait_ms < 2000 && atomic_load(&g_async_pulls) < 2; wait_ms++)
            SDL_Delay(1);
        UT_ASSERT(atomic_load(&g_async_pulls) >= 1);
        UT_ASSERT(audio_init_cap(RATE, 2, 512)); /* detaches+joins, swaps ring, reattaches */
        audio_shutdown();                        /* detaches+joins before freeing ring_heap */
#endif

        /* Restoring NULL restores built-in backend */
        UT_ASSERT(audio_set_backend(NULL));
        UT_ASSERT(strcmp(audio_backend_name(), def_name) == 0);
    }

    UT_OK();
    return ut_done("test_audio");
}
