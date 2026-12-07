/* tools/web_audio_demo_main.c — P3 of the web-audio plan (#266).
 *
 * The demo the Pages page runs: the mixer, the web sink, and a looping
 * tone. Built as a wasi REACTOR (-mexec-model=reactor): no main(), no
 * exit - the host calls ame_web_demo_init() on its user gesture, then
 * pumps the mixer into the sink (ame_web_demo_pump - in a real app this
 * is app_runtime's frame body) and drains through the exported
 * ame_web_audio_drain() (the shared sink, linked in).
 *
 * The same module runs under node WASI in the check, where the drained
 * PCM's ENERGY proves the tone exists without a speaker - the "plays a
 * tone" acceptance check, automated. */
#include <ame/audio.h>
#include <ame/audio_backend.h>

static ame_audio_backend *g_be;
static int g_voice = -1;
static float g_buf[1024 * 2];

int ame_web_demo_init(void) {
    if (g_be)
        return 0; /* idempotent: the gesture handler may fire twice */
    audio_init(48000, 2);
    /* the demo owns its sink directly (a real app attaches through
     * audio_attach_sdl's compiled-aware chain; the demo IS the host) */
    g_be = ame_audio_backend_create(AME_AUDIO_BACKEND_WEB, 48000, 2, 0);
    if (!g_be)
        return 1;
    ame_synth_cfg tone = {
        .wave = AME_WAVE_SINE, .freq = 440.0f, .gain = 0.30f,
        .pan = 0.0f, .attack = 0.01f, .hold = 1.0f, .release = 0.01f,
        .loop = true,
    };
    g_voice = audio_new_synth(&tone);
    if (g_voice < 0)
        return 1;
    audio_play(g_voice);
    return 0;
}

/* the pump: render mixer output into the sink. app_runtime's frame body
 * does this in a real app; the demo host (page glue or the check) calls
 * it before draining, exactly the push model the sink expects. */
void ame_web_demo_pump(int frames) {
    if (!g_be)
        return;
    while (frames > 0) {
        int n = frames > 1024 ? 1024 : frames;
        audio_render(g_buf, n);
        (void)ame_audio_backend_submit(g_be, g_buf, n);
        frames -= n;
    }
}
