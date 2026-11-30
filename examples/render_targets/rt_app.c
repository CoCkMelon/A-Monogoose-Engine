/* render_targets — a render target is a texture you drew into.
 *
 * One thing, done completely: a 128x128 COLOUR target holds four tinted bars,
 * a pass draws them INTO it, and a second pass SAMPLES it onto the window.
 * That is the "render to X, then use X as a texture" loop - a mini-map, a
 * mirror, a captured surface, a portrait - and until this example nothing in
 * the tree used rp_render_target at all.
 *
 * THE ONE RULE THAT SURPRISES PEOPLE: a pass with .target draws into that
 * target and NOTHING of it reaches the window. A frame built entirely out of
 * targeted passes shows only the window-clear colour. Draw the window with a
 * pass that has no .target (g_pass_show below), or present from a target with
 * rp_present_target().
 *
 * A target does not follow the window either. It is a fixed-size texture: if
 * you make one frame-sized, a resize means (1) re-create it, (2) rp_pass_target
 * to re-point the pass that draws into it, (3) rp_pass_sampler to re-point
 * anything that reads it. A pass whose target vanished falls back to the
 * window - a deliberate degrade, and invisible unless you look at which buffer
 * the frame landed in. Both targets here are fixed-size, so a resize is a
 * no-op for them.
 *
 * The depth-target half lives in tests/test_render.c (DEPTH_ONLY, a caster
 * pass, a receiver sampling the map) rather than here: sampling a depth
 * texture needs your own fragment shader, and this example is about the loop
 * every app hits first.
 */
#include <ame/app.h>
#include <ame/camera.h>
#include <ame/render.h>

#define VW 800
#define VH 600
#define PANEL 128            /* the colour target */

static ame_camera CAM;
static ame_cam_desc CAM_desc;

static int g_panel;          /* colour target */
static int g_pass_panel;     /* draws the bars INTO g_panel */
static int g_pass_show;      /* samples the PANEL into the window */

ame_loop_desc app_loop(void) { return ame_loop_defaults(); }

static float g_rot;

int app_init(void) {
    CAM_desc = (ame_cam_desc){
        .kind = AME_CAM_ORTHO2D,
        .vw = VW, .vh = VH,
        .pos = { VW / 2.0f, VH / 2.0f, 0.0f },
        .zn = -1000.0f, .zf = 1000.0f,
        .zoom = 1, .snap = 1,
    };
    CAM = camera_make(&CAM_desc);
    if (rp_init(&(ame_rp_desc){
            .width = VW, .height = VH, .max_quads = 4096,
            .clear = { 0.05f, 0.06f, 0.09f, 1.0f },
            .cam = CAM, .depth_test = true, .blend = true,
            .max_passes = 8 }) != 0)
        return 1;

    g_panel = rp_render_target(&(ame_rp_target_desc){
        .width = PANEL, .height = PANEL, .nearest = true });
    if (g_panel <= 0)
        return 1;

    /* the panel: a TEXTURED pass with its own px-space view, drawing into
     * g_panel. No camera: this pass owns its pixels. */
    g_pass_panel = rp_pass_create(&(ame_rp_pass_desc){
        .kind = AME_RP_PASS_TEXTURED, .order = 10, .target = g_panel,
        .view = ame_m4_ortho_px_y_up(PANEL, PANEL, 0, 1000).m,
        .clear = AME_RP_CLEAR_COLOR, .clear_color = { 0.10f, 0.10f, 0.20f, 1 },
        .depth = AME_RP_DEPTH_OFF, .blend = AME_RP_BLEND_NONE });
    /* the show pass: no .target, so it draws the WINDOW, and it samples both
     * targets. Units 2..7 are the app's; 0 and 1 belong to the engine and
     * rp_pass_sampler refuses them rather than stealing them. */
    g_pass_show = rp_pass_create(&(ame_rp_pass_desc){
        .kind = AME_RP_PASS_TEXTURED, .order = 30,
        .view = ame_m4_ortho_px_y_up(VW, VH, 0, 1000).m,
        .clear = AME_RP_CLEAR_ALL, .clear_color = { 0.05f, 0.06f, 0.09f, 1 },
        .clear_depth = 1.0f,
        .depth = AME_RP_DEPTH_OFF, .blend = AME_RP_BLEND_NONE });
    if (g_pass_panel < 0)
        return 1;
    if (g_pass_show < 0)
        return 1;
    rp_pass_sampler(g_pass_show, 2, g_panel);   /* unit 2 = the app's own */
    return 0;
}

int app_fixed(float dt) { g_rot += dt; (void)g_rot; return 0; }

int app_render(void) {
    static const float BARS[4][3] = {
        { 0.90f, 0.25f, 0.25f }, { 0.25f, 0.80f, 0.35f },
        { 0.25f, 0.45f, 0.95f }, { 0.95f, 0.80f, 0.20f } };

    rp_begin_frame();

    /* 1. the bars, INTO g_panel (y-up px: row 0 is the BOTTOM of the target) */
    rp_pass_begin(&(ame_rp_pass_frame){ .pass = g_pass_panel });
    for (int i = 0; i < 4; i++)
        rp_push_sprite(&(ame_rp_sprite){
            .tex = rp_white_texture(),
            .x = 0, .y = (float)(i * 32), .w = PANEL, .h = 32,
            .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
            .tint = { BARS[i][0], BARS[i][1], BARS[i][2], 1 }, .layer = 0 });

    /* 2. show it ON THE WINDOW. y is y-up world px and the window is VH
     * tall, so a 256-tall sprite at y=300 spans 300..556: fully on the
     * window. (At y=380 it spans 380..636 and its top third falls outside
     * the frame - which is how this example first "lost" its own output.) */
    rp_pass_begin(&(ame_rp_pass_frame){ .pass = g_pass_show });
    rp_push_sprite(&(ame_rp_sprite){
        .tex = g_panel, .x = 40, .y = 300, .w = PANEL * 2, .h = PANEL * 2,
        .u0 = 0, .v0 = 0, .u1 = 1, .v1 = 1,
        .tint = { 1, 1, 1, 1 }, .layer = 0 });
    rp_end_frame();
    return 0;
}

void app_resize(int w, int h) {
    CAM_desc.vw = w;
    CAM_desc.vh = h;
    CAM = camera_make(&CAM_desc);
    rp_viewport(w, h);
    rp_set_camera(&CAM);
    /* THE TARGETS DO NOT FOLLOW THE WINDOW, AND THEY DO NOT HAVE TO: both are
     * fixed-size by design here, so a resize changes nothing about them. The
     * moment a target IS frame-sized, the three steps in the header comment
     * apply (re-create, rp_pass_target, rp_pass_sampler). */
}
