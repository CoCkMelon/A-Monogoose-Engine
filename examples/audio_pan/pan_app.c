/* audio_pan — port of A-Monogoose audio_pan_example onto ame-next.
 * A 440 Hz sigmoid synth follows the mouse; horizontal position pans
 * (constant-power), the bar shows live level (audio_beat_amplitude).
 * Plain C over the engine app hooks - no ECS (spec rejects it). */
#include <ame/app.h>
#include <ame/audio.h>
#include <ame/camera.h>
#include <ame/input.h>
#include <ame/render.h>
#include <math.h>
#include <stdio.h>

static ame_camera CAM;
static ame_cam_desc CAM_desc;
static int g_voice = -1;
static ame_synth_cfg g_cfg;

/* loop declaration (app.h, loop.txt): this app is stepped at a fixed rate,
 * so dt is exactly 1/hz every call and replays stay frame-rate independent.
 * ame_loop_defaults() = FIXED 1000 Hz, 4-step gate: copy and change hz. */
ame_loop_desc app_loop(void) {
    return ame_loop_defaults();
}

int app_init(void) {
    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_ORTHO2D,
        .vw = 800, .vh = 400,
        .pos = { (float)800 * 0.5f, (float)400 * 0.5f, 0 },
        .zn = -1000.0f, .zf = 1000.0f,
        .zoom = 1,
        .snap = 1,
    };
    CAM = camera_make(&CAM_desc);
    /* world (0,0) = window TOP-LEFT: pos = view center. Without
     * this the view centers on world origin and every sprite
     * pushed in window-px coordinates lands half a window off. */
ame_rp_desc d = {
        .width = 800, .height = 400,
        .max_quads = 16384,
        .clear = { 0.08f, 0.09f, 0.12f, 1.0f },
        .cam = CAM,
        .depth_test = true,
        .blend = true,
    };
    if (rp_init(&d))
        return 1;
    audio_init(48000, 2);
    g_cfg = (ame_synth_cfg){ .wave = AME_WAVE_SINE, .freq = 440.0f,
                             .gain = 0.25f, .pan = 0.0f,
                             .attack = 0.02f, .hold = 3600.0f,
                             .release = 0.2f, .loop = true };
    g_voice = audio_new_synth(&g_cfg);
    if (g_voice >= 0)
        audio_play(g_voice);
    return 0;
}

int app_fixed(float dt) {
    (void)dt;
    float mx = 0, my = 0;
    in_mouse_pos(&mx, &my);
    if (g_voice >= 0 && mx >= 0) {
        g_cfg.pan = (mx / 800.0f) * 2.0f - 1.0f;
        audio_set(g_voice, &g_cfg);
    }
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
    float mx = 400, my = 200;
    in_mouse_pos(&mx, &my);
    /* pan track: center line + source puck + pan rails */
    float rails[4] = { 0, 190, 800, 190 };
    rp_push_sprite_screen(&(ame_rp_sprite){ .tex = rp_white_texture(),
        .x = rails[0], .y = rails[1], .w = rails[2], .h = 10,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.25f, 0.28f, 0.35f, 1 }, .layer = 0 });
    float lvl = g_voice >= 0 ? audio_beat_amplitude(g_voice) : 0;
    rp_push_sprite_screen(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = mx - 14,
        .y = my - 14, .w = 28, .h = 28, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.3f + lvl * 0.7f, 0.5f, 0.9f, 1 }, .layer = 5 });
    rp_push_sprite_screen(&(ame_rp_sprite){ .tex = rp_white_texture(), .x = mx - 2,
        .y = 40, .w = 4, .h = 320, .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 0.9f, 0.7f, 0.2f, 0.6f }, .layer = 3 });
    rp_end_frame();
    return 0;
}

void app_quit(void) {
    if (g_voice >= 0)
        audio_stop(g_voice);
}
