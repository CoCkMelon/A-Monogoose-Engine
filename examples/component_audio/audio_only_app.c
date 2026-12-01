/* component_audio — the proof that a component is genuinely optional.
 *
 * This app links ame_comp_audio_2d and the substrate it needs, and NOTHING
 * else: no ame_2d/ame_3d umbrella, no renderer, no geometry, no text. If the
 * split ever regresses - audio.c starts calling the renderer, or the umbrella
 * becomes required - THIS TARGET STOPS LINKING, which is the whole point.
 *
 * It is a console tool, not a window: a headless audio/asset pipeline is
 * exactly what the monolithic archive made impossible.
 */
#include <ame/ame.h>
#include <ame/audio.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    ame_clear_error();
    if (!audio_init_cap(48000, 2, 0)) {
        printf("component_audio: init failed: %s\n", ame_last_error_detail());
        return 1;
    }
    printf("component_audio: init ok, command ring capacity=%d\n",
           audio_cmd_capacity());

    /* the component's real surface: publish a patch, play it, render a block
     * offline. This is the headless path a build tool would use - no device. */
    ame_synth_cfg cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.wave = AME_WAVE_SINE;
    cfg.freq = 440.0f;
    cfg.gain = 0.5f;
    cfg.attack = 0.01f;
    cfg.hold = 1.0f;
    cfg.release = 0.2f;
    /* audio_new_synth is the ONLY thing that allocates a voice
     * (AME_AUCMD_NEW "is the only writer of voice state"). audio_set only
     * PATCHES an existing voice, so a set-then-play on a fresh engine is
     * silent - which is exactly how this example first failed. */
    int id = audio_new_synth(&cfg);
    if (id < 0) {
        printf("component_audio: no free voice\n");
        return 1;
    }
    audio_set(id, &cfg);
    audio_play(id);

    /* Two renders on purpose. Commands are applied at the HEAD of a render
     * block, so the play command is only picked up when the FIRST call starts -
     * and its envelope then begins at sample 0 of the NEXT call. A single
     * render legitimately produces silence, which is how this example first
     * "failed": the check below was right, the program was wrong. */
    static float warm[256 * 2];
    audio_render(warm, 256);

    static float block[256 * 2];
    audio_render(block, 256);

    /* a rendered block must be finite and bounded, not silence-by-accident */
    int nonzero = 0;
    for (int i = 0; i < 256 * 2; i++) {
        if (!(block[i] == block[i]) || block[i] > 1.5f || block[i] < -1.5f)
            return 1;                      /* NaN or a blow-up */
        if (block[i] != 0.0f)
            nonzero++;
    }
    printf("component_audio: voice %d rendered, %d/%d samples non-zero\n",
           id, nonzero, 256 * 2);

    audio_master(0.5f);
    audio_shutdown();
    if (nonzero == 0) {
        printf("component_audio: FAILED - silence\n");
        return 1;
    }
    printf("component_audio: ok (no renderer, no geometry, no text linked)\n");
    return 0;
}
