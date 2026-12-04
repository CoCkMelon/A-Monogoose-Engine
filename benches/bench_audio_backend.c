/* benches — the #134 audio-backend pipeline: submit paths, the SPSC ring,
 * and the mixer's per-chunk cost. Prints a paste-into-BENCH_REPORT table
 * and always "passes". Backends this build does not compile are skipped
 * (the test_audio_backend absence rule).
 *
 * Fast BY DESIGN (< ~1 s): this rides `ctest -R bench`, so no section may
 * dominate the suite. A 1024-frame chunk is 21.3 ms of real time - every
 * ns/chunk number is a fraction of that budget. */
#include <ame/audio.h>
#include <ame/audio_backend.h>
#include <stdio.h>
#include <time.h>

static double now_s(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC); /* ISO C: benches stay strict-C2x clean */
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static float chunk[1024 * 2];
static float out[4096 * 2];

int main(void) {
    printf("=== bench_audio_backend ===\n");
    printf("(chunk = 1024 frames = 21.3 ms real time at 48 kHz)\n");
    for (int i = 0; i < 1024 * 2; i++)
        chunk[i] = 0.1f;

    /* accepted path: a 65536-frame request sizes a DEEP ring while the
     * device period stays clamped (#134 decoupling) */
    ame_audio_backend *be =
        ame_audio_backend_create(AME_AUDIO_BACKEND_MINIAUDIO, 48000, 2, 65536);
    if (!be) {
        printf("miniaudio: not in this build - submit paths skipped\n");
    } else {
        long accepted = 0;
        double t0 = now_s();
        for (int i = 0; i < 200; i++)
            accepted += ame_audio_backend_submit(be, chunk, 1024) ? 1 : 0;
        double t1 = now_s();
        printf("submit accepted (deep ring): %7.1f ns/chunk  (%ld/200)\n",
               (t1 - t0) * 1e9 / 200.0, accepted);
        t0 = now_s();
        ame_audio_backend_destroy(be);
        t1 = now_s();
        printf("deep teardown (clamped period): %5.1f ms\n",
               (t1 - t0) * 1e3);

        /* drop path: a full ring early-outs before the copy */
        be = ame_audio_backend_create(AME_AUDIO_BACKEND_MINIAUDIO, 48000, 2, 0);
        if (be) {
            for (int i = 0; i < 8; i++)
                (void)ame_audio_backend_submit(be, chunk, 1024);
            t0 = now_s();
            for (int i = 0; i < 50000; i++)
                (void)ame_audio_backend_submit(be, chunk, 1024);
            t1 = now_s();
            printf("submit dropped (ring full): %7.1f ns/chunk\n",
                   (t1 - t0) * 1e9 / 50000.0);
            ame_audio_backend_destroy(be);
        }
    }

    /* dummy: dispatcher + vtable only - the abstraction's floor */
    ame_audio_backend *d =
        ame_audio_backend_create(AME_AUDIO_BACKEND_DUMMY, 48000, 2, 0);
    if (d) {
        double t0 = now_s();
        for (int i = 0; i < 100000; i++)
            (void)ame_audio_backend_submit(d, chunk, 1024);
        double t1 = now_s();
        printf("submit dummy (dispatch only): %7.1f ns/chunk\n",
               (t1 - t0) * 1e9 / 100000.0);
        ame_audio_backend_destroy(d);
    }

    /* mixer: the pump's per-chunk budget, and the granularity finding */
    audio_init(48000, 2);
    double t0 = now_s();
    for (int i = 0; i < 2000; i++)
        audio_render(out, 1024);
    double t1 = now_s();
    printf("audio_render idle: %8.2f us/chunk (%.3f%% of budget)\n",
           (t1 - t0) * 1e6 / 2000.0, (t1 - t0) / 2000.0 / 0.0213 * 100.0);

    ame_synth_cfg c = { .wave = AME_WAVE_SINE, .freq = 440.0f, .gain = 0.5f,
                        .attack = 0.005f, .hold = 100.0f, .release = 0.01f,
                        .loop = true };
    for (int v = 0; v < 32; v++) {
        int id = audio_new_synth(&c);
        audio_play(id);
    }
    t0 = now_s();
    for (int i = 0; i < 1000; i++)
        audio_render(out, 1024);
    t1 = now_s();
    printf("audio_render 32v: %9.2f us/chunk (%.3f%% of budget)\n",
           (t1 - t0) * 1e6 / 1000.0, (t1 - t0) / 1000.0 / 0.0213 * 100.0);

    const int grains[] = { 64, 256, 1024 };
    for (int g = 0; g < 3; g++) {
        t0 = now_s();
        for (int i = 0; i < 300; i++)
            audio_render(out, grains[g]);
        t1 = now_s();
        printf("32v grain %4d: %10.1f ns/frame\n", grains[g],
               (t1 - t0) * 1e9 / (300.0 * (double)grains[g]));
    }
    audio_shutdown();
    return 0;
}
