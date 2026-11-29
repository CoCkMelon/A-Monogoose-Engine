/* audio_opus — port of A-Monogoose audio_opus_example onto ame-next.
 * Usage: audio_opus <file.opus> [--no-loop]
 * Decodes via audio_load_opus (the same "decoded PCM" voice path as
 * wav - audio.txt "one C API for both"), pans by mouse x, shows a
 * live level meter. Requires the engine built with opusfile. */
#include <ame/app.h>
#include <ame/audio.h>
#include <ame/camera.h>
#include <ame/input.h>
#include <ame/render.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdlib.h>

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static int g_voice = -1;
static float g_pan = 0.0f;

/* loop declaration (app.h, loop.txt): this app is stepped at a fixed rate,
 * so dt is exactly 1/hz every call and replays stay frame-rate independent.
 * ame_loop_defaults() = FIXED 1000 Hz, 4-step gate: copy and change hz. */
ame_loop_desc app_loop(void) {
    return ame_loop_defaults();
}

int app_init(void) {
    const char *path = getenv("AME_OPUS");
    bool loop = true;
    /* env-driven (headless CI friendly); argv also works via wrap? keep env */
    if (!path)
        path = "sample.opus";
    if (getenv("AME_NO_LOOP"))
        loop = false;

    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_ORTHO2D,
        .vw = 800, .vh = 240,
        .pos = { (float)800 * 0.5f, (float)240 * 0.5f, 0 },
        .zn = -1000.0f, .zf = 1000.0f,
        .zoom = 1,
        .snap = 1,
    };
    CAM = camera_make(&CAM_desc);
    /* world (0,0) = window TOP-LEFT: pos = view center. Without
     * this the view centers on world origin and every sprite
     * pushed in window-px coordinates lands half a window off. */
ame_rp_desc d = {
        .width = 800, .height = 240,
        .max_quads = 16384,
        .clear = { 0.08f, 0.09f, 0.12f, 1.0f },
        .cam = CAM,
        .depth_test = true,
        .blend = true,
    };
    if (rp_init(&d))
        return 1;
    audio_init(48000, 2);
    if (!audio_opus_available()) {
        printf("audio_opus: engine built without opusfile - install "
               "libopusfile-dev and rebuild\n");
        return 1;
    }
    int frames = 0;
    float *pcm = audio_load_opus(path, &frames);
    if (!pcm) {
        printf("audio_opus: cannot decode %s (set AME_OPUS=path)\n", path);
        return 1;
    }
    printf("audio_opus: %s -> %d frames (%.2f s)\n", path, frames,
           frames / 48000.0f);
    g_voice = audio_new_decoded(pcm, frames, loop);
    if (g_voice >= 0)
        audio_play(g_voice);
    return 0;
}

int app_fixed(float dt) {
    (void)dt;
    float mx = 0, my = 0;
    in_mouse_pos(&mx, &my);
    if (g_voice >= 0 && mx >= 0)
        g_pan = (mx / 800.0f) * 2.0f - 1.0f;
    return 0;
}
void app_resize(int w, int h) {
    CAM_desc.vw = w;
    CAM_desc.vh = h;
    CAM_desc.pos = ame_v3_(w * 0.5f, h * 0.5f, 0.0f);
    CAM = camera_make(&CAM_desc);
    rp_viewport(w, h);
    rp_set_camera(&CAM);
}

int app_render(void) {
    rp_begin_frame();
    float lvl = g_voice >= 0 ? audio_beat_amplitude(g_voice) : 0;
    /* level meter + pan indicator */
    rp_push_sprite_screen(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 40,
        .y = 190, .w = 720, .h = 12, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.2f, 0.22f, 0.3f, 1 }, .layer = 0 });
    rp_push_sprite_screen(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = 40,
        .y = 190, .w = 720 * lvl, .h = 12, .u0 = 0, .v0 = 0, .u1 = 1,
        .v1 = 1, .tint = { 0.35f, 0.85f, 0.4f, 1 }, .layer = 2 });
    float px = (g_pan * 0.5f + 0.5f) * 800.0f;
    rp_push_sprite_screen(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = px - 6,
        .y = 170, .w = 12, .h = 52, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.9f, 0.7f, 0.2f, 1 }, .layer = 3 });
    rp_end_frame();
    return 0;
}

void app_quit(void) {
    if (g_voice >= 0)
        audio_stop(g_voice);
}
